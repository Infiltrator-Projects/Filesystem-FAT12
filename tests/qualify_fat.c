/* SPDX-License-Identifier: GPL-3.0-or-later
 * Independent Common V2 FAT qualification: an external model and raw BPB,
 * packed FAT and short-directory decoder; no provider-private headers.
 */
#define _POSIX_C_SOURCE 200809L
#include <infiltratr/filesystem_module_v2.h>
#include <infiltratr/filesystem_deleted_v2.h>
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FILES 6u
#define LIMIT 6144u
#define OK(x) do {int rc_;unsigned retry_=0;do{rc_=(x);if(rc_==IFS_FS_BUSY)sched_yield();}while(rc_==IFS_FS_BUSY&&++retry_<1000000u);if(rc_!=IFS_FS_OK){fprintf(stderr,"%s:%d: %s returned %d\n",__FILE__,__LINE__,#x,rc_);abort();}}while(0)
typedef struct {max_align_t alignment;size_t n;} Mem;
typedef struct {uint8_t *bytes;size_t size,live,peak;unsigned sector,reads,writes,allocs,flushes;} Disk;
static unsigned width;
static int historical_metrics;
static const IfsFsCoreOpsV2 *core;
static const IfsFsVolumeOpsV2 *vol;
static const IfsFsAllocationOpsV2 *allocation;
static const IfsFsHandlesV2 *handles;
static const IfsFsMetadataOpsV2 *meta;
static const IfsFsDefragOpsV2 *defrag;
static const IfsFsDeletedRecoveryOpsV2 *deleted;
static void *allocate(void *ctx,size_t n){
    Disk *d=ctx;Mem *p=malloc(sizeof *p+n);if(!p)return NULL;
    p->n=n;d->live+=n;d->allocs++;if(d->live>d->peak)d->peak=d->live;return p+1;
}
static void release(void *ctx,void *data){
    Disk *d=ctx;assert(data&&d->allocs);Mem *p=(Mem*)data-1;assert(d->live>=p->n);
    d->live-=p->n;d->allocs--;free(p);
}
static int rd(void *ctx,uint64_t at,void *out,uint32_t n){
    Disk *d=ctx;assert(n&&n<=65536&&at%d->sector==0&&n%d->sector==0&&at<=d->size&&n<=d->size-at);
    d->reads++;memcpy(out,d->bytes+at,n);return 0;
}
static int wr(void *ctx,uint64_t at,const void *in,uint32_t n){
    Disk *d=ctx;assert(n&&n<=65536&&at%d->sector==0&&n%d->sector==0&&at<=d->size&&n<=d->size-at);
    d->writes++;memcpy(d->bytes+at,in,n);return 0;
}
static int flush(void *ctx){++((Disk *)ctx)->flushes;return 0;}
static Disk disk(unsigned sector,size_t bytes){
    if(!bytes)bytes=width==12?(sector==512?1474560u:8388608u):(sector==512?16777216u:67108864u);
    Disk d={.bytes=calloc(1,bytes),.size=bytes,.sector=sector};assert(d.bytes);return d;
}
static IfsFsHostRuntimeV2 host(Disk *d,int ro){
    IfsFsHostRuntimeV2 h={.abi_version=2,.structure_bytes=sizeof h,.capabilities=ro?IFS_FS_HOST_READ_ONLY:IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=d->size,.logical_sector_bytes=d->sector,.physical_sector_bytes=d->sector,.maximum_transfer_bytes=65536,.context=d,
        .read_at=rd,.write_at=ro?NULL:wr,.flush=ro?NULL:flush,.allocate=allocate,.release=release};
    assert(ifs_fs_host_v2_valid(&h));return h;
}
static void vfat_profile(IfsFsHostRuntimeV2 *h){
    static const uint32_t options[4]={3u,0u,0u,1u};
    h->options_format_id=width==12?"fat12":"fat16";
    h->options_data=options;h->options_bytes=sizeof options;
}
static void *mount(IfsFsHostRuntimeV2 *h){
    void *v=NULL;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};OK(core->mount(h,&v,&info));assert(v);return v;
}
static void unmount(Disk *d,void *v){OK(core->unmount(v));assert(!d->allocs&&!d->live);}
static void clean(void *v){uint64_t errors=~UINT64_C(0);OK(vol->check(v,0,&errors));assert(!errors);}
static uint64_t length(void *v,const char *path){
    char name[800];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};OK(core->stat(v,path,&e));return e.size_bytes;
}
static void payload(void *v,const char *p,const uint8_t *b,unsigned n){
    assert(length(v,p)==n);uint8_t *q=malloc(n?n:1);assert(q);
    OK(core->read(v,p,0,q,n));assert(!memcmp(q,b,n));free(q);
}
static uint32_t random32(uint32_t *s){*s=*s*1664525u+1013904223u;return *s^(*s>>16);}
static void pattern(uint8_t *b,unsigned n,uint32_t s){for(unsigned i=0;i<n;i++)b[i]=(uint8_t)(random32(&s)>>13);}
static uint32_t le16(const uint8_t *p){return p[0]|(uint32_t)p[1]<<8;}
static uint32_t le32(const uint8_t *p){return le16(p)|le16(p+2)<<16;}
typedef struct {uint32_t b,unit,clusters,roots,copies,fat_bytes;uint64_t fat,root,data,end;} Layout;
static Layout geometry(const Disk *d){
    const uint8_t *p=d->bytes;unsigned b=le16(p+11),spc=p[13],reserved=le16(p+14),copies=p[16],roots=le16(p+17),f=le16(p+22),total=le16(p+19);
    if(!total)total=le32(p+32);
    assert(p[510]==0x55&&p[511]==0xaa&&b==d->sector&&spc&&!(spc&(spc-1u))&&reserved==1u&&copies&&roots&&f);
    assert(memcmp(p+3,"IFSJFAT",7u)!=0);
    uint64_t fat=(uint64_t)reserved*b,root=fat+(uint64_t)copies*f*b,data=root+(uint64_t)((roots*32u+b-1u)/b)*b,end=(uint64_t)total*b;
    assert(data<end&&end<=d->size);
    unsigned clusters=(unsigned)((end-data)/(b*spc));
    assert(width==12?clusters<4085u:clusters>=4085u&&clusters<65525u);
    assert((uint64_t)(clusters+2)*width<=(uint64_t)f*b*8u);
    return (Layout){b,b*spc,clusters,roots,copies,f*b,fat,root,data,end};
}
static unsigned entry(const Disk *d,const Layout *g,unsigned c,unsigned mirror){
    assert(c<g->clusters+2u&&mirror<g->copies);
    const uint8_t *t=d->bytes+g->fat+(uint64_t)mirror*g->fat_bytes;
    if(width==16)return le16(t+c*2u);
    unsigned x=le16(t+c+c/2u);return c%2?x>>4:x&0xfffu;
}
static uint64_t free_count(const Disk *d,const Layout *g){
    uint64_t bytes=0;
    for(unsigned c=2;c<g->clusters+2;c++){
        unsigned a=entry(d,g,c,0);
        for(unsigned i=1;i<g->copies;i++)assert(entry(d,g,c,i)==a);
        if(!a)bytes+=g->unit;
    }
    return bytes;
}
static void check_allocation(Disk *d,void *v){
    Layout g=geometry(d);IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};OK(vol->query(v,&info));assert(info.free_bytes==free_count(d,&g));
    uint64_t at=0;
    while(at<d->size){
        IfsFsAllocationRangeV2 page[11];uint32_t n=0;OK(allocation->map(v,at,page,11,&n));assert(n);
        for(unsigned j=0;j<n;j++){
            assert(page[j].physical_offset==at&&page[j].length&&page[j].length<=d->size-at);
            uint64_t end=at+page[j].length;
            while(at<end){
                unsigned state=IFS_FS_SPACE_RESERVED;uint64_t next=g.data;
                if(at>=g.data&&at<g.data+(uint64_t)g.clusters*g.unit){
                    unsigned c=2u+(unsigned)((at-g.data)/g.unit),a=entry(d,&g,c,0);
                    state=a?IFS_FS_SPACE_ALLOCATED:IFS_FS_SPACE_FREE;
                    next=g.data+(uint64_t)(c-1u)*g.unit;
                }else if(at>=g.data)next=d->size;
                assert(page[j].state==state);at=next<end?next:end;
            }
        }
    }
}
typedef struct {unsigned exists,n;uint8_t bytes[LIMIT];} Expected;
static void file_name(char p[16],unsigned i){snprintf(p,16,"/Q%02u.BIN",i);}
static void raw_payload(Disk *d,unsigned id,const Expected *f){
    Layout g=geometry(d);char shortname[12];snprintf(shortname,sizeof shortname,"Q%02u     BIN",id);
    const uint8_t *record=NULL;
    for(unsigned i=0;i<g.roots;i++){
        const uint8_t *e=d->bytes+g.root+i*32u;
        if(!e[0])break;
        if(e[0]!=0xe5&&e[11]!=0x0f&&!memcmp(e,shortname,11)){assert(!record);record=e;}
    }
    assert(!!record==!!f->exists);if(!record)return;
    assert(le32(record+28)==f->n);unsigned c=le16(record+26),done=0;
    if(!f->n){assert(!c);return;}
    while(done<f->n){
        assert(c>=2&&c<g.clusters+2u);unsigned take=f->n-done;if(take>g.unit)take=g.unit;
        assert(!memcmp(d->bytes+g.data+(uint64_t)(c-2u)*g.unit,f->bytes+done,take));
        done+=take;c=entry(d,&g,c,0);
    }
    assert(c>=(width==12?0xff8u:0xfff8u));
}
static void model(Disk *d,unsigned operations,uint32_t seed){
    IfsFsHostRuntimeV2 h=host(d,0);void *v=mount(&h);Expected f[FILES]={0};
    for(unsigned step=0;step<operations;step++){
        unsigned i=random32(&seed)%FILES,op=random32(&seed)%5;Expected *e=&f[i];char p[16];file_name(p,i);
        if(!e->exists){OK(core->create(v,p,IFS_FS_ENTRY_FILE));e->exists=1;}
        else if(op==0){OK(core->remove(v,p));memset(e,0,sizeof *e);}
        else if(op==1){unsigned n=random32(&seed)%LIMIT;OK(core->truncate(v,p,n));if(n>e->n)memset(e->bytes+e->n,0,n-e->n);e->n=n;}
        else{
            unsigned off=random32(&seed)%(e->n+1u),n=1+random32(&seed)%317u;
            if(n>LIMIT-off)n=LIMIT-off;
            uint8_t b[317];pattern(b,n,random32(&seed));
            if(n){OK(core->write(v,p,off,b,n));memcpy(e->bytes+off,b,n);if(off+n>e->n)e->n=off+n;}
        }
        if(step%61==0){
            for(unsigned j=0;j<FILES;j++){if(f[j].exists){file_name(p,j);payload(v,p,f[j].bytes,f[j].n);}raw_payload(d,j,&f[j]);}
        }
        if(step%521==0){check_allocation(d,v);clean(v);unmount(d,v);v=mount(&h);}
    }
    for(unsigned j=0;j<FILES;j++){char p[16];file_name(p,j);if(f[j].exists)payload(v,p,f[j].bytes,f[j].n);raw_payload(d,j,&f[j]);}
    check_allocation(d,v);clean(v);unmount(d,v);free(d->bytes);
    printf("PASS: FAT%u %u model operations, %u-byte sectors, raw FAT and directory oracle\n",width,operations,d->sector);
}
/* Many real directory children exercise each queue growth boundary.
 * Record namespace validation resource use independently of build flags. */
static void metrics(void){
    Disk d=disk(512,0);IfsFsHostRuntimeV2 h=host(&d,0);OK(vol->format(&h,width,"METRIC",0));if(!historical_metrics)vfat_profile(&h);void *v=mount(&h);
    OK(core->create(v,"/TREE",IFS_FS_ENTRY_DIRECTORY));
    for(unsigned i=0;i<70;i++){
        char p[96];snprintf(p,sizeof p,"/TREE/branch %03u",i);OK(core->create(v,p,IFS_FS_ENTRY_DIRECTORY));
        size_t n=strlen(p);memcpy(p+n,"/payload.txt",13);
        OK(core->create(v,p,IFS_FS_ENTRY_FILE));OK(core->write(v,p,0,"TREE",4));
    }
    d.peak=d.live;size_t live=d.live;d.reads=d.writes=0;clean(v);
    unsigned reads=d.reads;size_t extra=d.peak-live;assert(!d.writes);
    for(unsigned i=0;i<70;i++){char p[96];snprintf(p,sizeof p,"/TREE/branch %03u/payload.txt",i);payload(v,p,(const uint8_t*)"TREE",4);}
    check_allocation(&d,v);unmount(&d,v);free(d.bytes);
    printf("METRIC: FAT%u 71-directory integrity check %u reads, %zu peak additional host bytes\n",width,reads,extra);
}
typedef struct {Disk d;uint32_t seed;unsigned ops;} Worker;
static void *worker(void *arg){Worker *w=arg;model(&w->d,w->ops,w->seed);return NULL;}
static uint8_t *load(const char *p,size_t *n){
    FILE *f=fopen(p,"rb");assert(f&&!fseek(f,0,SEEK_END));long z=ftell(f);assert(z>=0);rewind(f);*n=(size_t)z;
    uint8_t *b=malloc(*n?*n:1);assert(b&&fread(b,1,*n,f)==*n&&!fclose(f));return b;
}
static void save(const char *p,const uint8_t *b,size_t n){FILE *f=fopen(p,"wb");assert(f&&fwrite(b,1,n,f)==n&&!fclose(f));}
static void exchange(const char *mode,const char *image,const char *data){
    size_t n;uint8_t *b=load(data,&n);assert(n<UINT32_MAX);
    Disk d=disk(512,0);IfsFsHostRuntimeV2 h=host(&d,0);
    if(!strcmp(mode,"produce"))OK(vol->format(&h,width,"EXCHANGE",0));
    else{size_t bytes;uint8_t *foreign=load(image,&bytes);assert(bytes==d.size);memcpy(d.bytes,foreign,bytes);free(foreign);}
    vfat_profile(&h);void *v=mount(&h);
    if(!strcmp(mode,"consume"))payload(v,"/Foreign long name.bin",b,(unsigned)n);
    OK(core->create(v,"/Native long name.bin",IFS_FS_ENTRY_FILE));OK(core->write(v,"/Native long name.bin",0,b,(uint32_t)n));
    payload(v,"/Native long name.bin",b,(unsigned)n);clean(v);unmount(&d,v);save(image,d.bytes,d.size);free(d.bytes);free(b);
}

static int discard_disk(void *ctx,uint64_t at,uint64_t n){
    Disk *d=ctx;assert(at%d->sector==0&&n%d->sector==0&&at<=d->size&&n<=d->size-at);
    memset(d->bytes+at,0,(size_t)n);return 0;
}
static void operations(void){
    Disk d=disk(512,0);IfsFsHostRuntimeV2 h=host(&d,0);h.capabilities|=IFS_FS_HOST_DISCARD;h.discard=discard_disk;
    OK(vol->format(&h,width,"NATIVE",0));vfat_profile(&h);void *v=mount(&h);
    Layout g=geometry(&d);unsigned n=3*g.unit;uint8_t *a=malloc(n),*b=malloc(g.unit);assert(a&&b);
    pattern(a,n,1793);pattern(b,g.unit,385);
    OK(core->create(v,"/Target long file.bin",IFS_FS_ENTRY_FILE));
    OK(core->write(v,"/Target long file.bin",0,a,g.unit));
    OK(core->create(v,"/BARRIER.BIN",IFS_FS_ENTRY_FILE));OK(core->write(v,"/BARRIER.BIN",0,b,g.unit));
    OK(core->write(v,"/Target long file.bin",g.unit,a+g.unit,n-g.unit));
    void *plan=NULL;OK(defrag->plan(v,"/",0,&plan));assert(plan);
    uint64_t moved=0;OK(defrag->execute(v,plan,&moved));OK(defrag->verify(v,plan));defrag->release_plan(v,plan);
    payload(v,"/Target long file.bin",a,n);payload(v,"/BARRIER.BIN",b,g.unit);
    void *file=NULL;uint32_t done=0;OK(handles->open(v,"/Target long file.bin",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE,&file));
    uint8_t proof[31];OK(handles->pread(v,file,17,proof,sizeof proof,&done));assert(done==sizeof proof&&!memcmp(proof,a+17,sizeof proof));
    memset(proof,0x49,sizeof proof);OK(handles->pwrite(v,file,29,proof,sizeof proof,&done));assert(done==sizeof proof);
    memcpy(a+29,proof,sizeof proof);OK(handles->sync(v,file,0));OK(handles->close(v,file));
    OK(core->rename(v,"/Target long file.bin","/Renamed native file.bin"));
    payload(v,"/Renamed native file.bin",a,n);
    IfsFsMetadataV2 m={.structure_bytes=sizeof m,.mask=IFS_FS_METADATA_MODIFIED,.modified_ns=INT64_C(1704067200000000000)};
    OK(meta->set(v,"/Renamed native file.bin",&m));m=(IfsFsMetadataV2){.structure_bytes=sizeof m};
    OK(meta->get(v,"/Renamed native file.bin",&m));assert(m.modified_ns==INT64_C(1704067200000000000));
    OK(core->create(v,"/ERASE.BIN",IFS_FS_ENTRY_FILE));OK(core->write(v,"/ERASE.BIN",0,b,37));OK(core->remove(v,"/ERASE.BIN"));
    IfsFsDeletedEntryV2 e={.structure_bytes=sizeof e};OK(deleted->next(v,"/",0,&e));
    /* A previous VFAT rename can leave a deleted alias. Find the
     * uniquely sized deleted payload rather than assuming entry order. */
    for(unsigned i=1;e.size_bytes!=37&&i<64;i++){e=(IfsFsDeletedEntryV2){.structure_bytes=sizeof e};OK(deleted->next(v,"/",i,&e));}
    assert(e.size_bytes==37);uint64_t restored=0;
    OK(deleted->restore(v,"/",e.cookie,e.fingerprint,"RESCUE.BIN",IFS_FS_DELETED_ASSUME_CONTIGUOUS,&restored));
    assert(restored==37);payload(v,"/RESCUE.BIN",b,37);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};OK(vol->query(v,&info));
    uint64_t before=info.free_bytes;
    assert(core->truncate(v,"/RESCUE.BIN",before+2*g.unit)!=IFS_FS_OK);
    payload(v,"/RESCUE.BIN",b,37);OK(vol->query(v,&info));assert(info.free_bytes==before);
    clean(v);unmount(&d,v);v=mount(&h);payload(v,"/Renamed native file.bin",a,n);payload(v,"/RESCUE.BIN",b,37);clean(v);
    check_allocation(&d,v);unmount(&d,v);free(a);free(b);free(d.bytes);
    puts("PASS: fragmented file relocation, handle I/O, metadata, rename, undelete, exhaustion and remount");
}
static void repair_image(const char *mode,const char *path){
    size_t bytes;uint8_t *data=load(path,&bytes);Disk d=disk(512,bytes);memcpy(d.bytes,data,bytes);free(data);
    IfsFsHostRuntimeV2 h=host(&d,0);void *v=mount(&h);uint64_t errors=0,repairs=0;
    unsigned before=d.writes;OK(vol->check(v,0,&errors));assert(d.writes==before);
    int damaged=!strcmp(mode,"repair");assert(damaged?errors>0:errors==0);
    OK(vol->repair(v,0,&repairs));assert(damaged?repairs>0:repairs==0);
    clean(v);unmount(&d,v);v=mount(&h);clean(v);unmount(&d,v);save(path,d.bytes,d.size);free(d.bytes);
}

/* Check every supported cluster size against the real on-disk BPB and
 * exercise the extended 64 KiB profile without reducing legacy coverage. */
static void native_cluster_limit(void){
    Disk d=disk(512,0);IfsFsHostRuntimeV2 h=host(&d,0);
    h.volume_bytes=UINT64_C(268435456);
    memset(d.bytes,0xa5,d.size);
    int rc=vol->format(&h,12u,"LIMIT",0);
    assert(rc==IFS_FS_UNSUPPORTED && !d.writes);
    for(size_t i=0;i<d.size;i++)assert(d.bytes[i]==0xa5);
    free(d.bytes);
    for(unsigned sector=512u;sector<=4096u;sector*=2u){
        for(unsigned unit=sector;unit<=65536u;unit*=2u){
            /* Keep well below marker-valued cluster IDs; test explicit
             * allocation units on every representable logical sector. */
            d=disk(sector,(size_t)4000u*unit+64u*1024u);
            h=host(&d,0);h.physical_sector_bytes=4096u;
            uint32_t options[7]={2u,0u,0u,0u,unit,512u,2u};
            /* The 512-byte geometry needs smaller metadata slack. */
            if(unit==512u){free(d.bytes);d=disk(sector,(size_t)4000u*unit+32u*1024u);h=host(&d,0);h.physical_sector_bytes=4096u;}
            h.options_format_id="fat12";h.options_data=options;h.options_bytes=sizeof options;
            OK(vol->format(&h,12u,"LIMIT",0));
            Layout g=geometry(&d);assert(g.unit==unit&&g.clusters<4085u);
            h.options_data=NULL;h.options_bytes=0;h.options_format_id=NULL;
            uint32_t variant=0;OK(core->probe(&h,&variant));assert(variant==12u);
            void *v=mount(&h);OK(core->create(v,"/LIMIT.BIN",IFS_FS_ENTRY_FILE));
            unsigned n=unit+513u;uint8_t *data=malloc(n);assert(data);pattern(data,n,unit);
            OK(core->write(v,"/LIMIT.BIN",0,data,n));payload(v,"/LIMIT.BIN",data,n);
            clean(v);unmount(&d,v);v=mount(&h);payload(v,"/LIMIT.BIN",data,n);unmount(&d,v);
            free(data);free(d.bytes);
        }
        d=disk(sector,255u*1024u*1024u);h=host(&d,0);h.physical_sector_bytes=4096u;
        OK(vol->format(&h,12u,"LIMIT",0));Layout g=geometry(&d);assert(g.unit==65536u);
        free(d.bytes);
    }
    puts("PASS: all FAT12 allocation units through 64 KiB, extended volume and non-destructive geometry rejection");
}

/* A 60 MiB file cannot be duplicated into this 255 MiB, 200 MiB
 * occupied volume. Interleave allocations, then verify both policies,
 * all file bytes, free space, and a fresh native mount. */
static void dense_relocation(void){
    Disk d=disk(512,255u*1024u*1024u);IfsFsHostRuntimeV2 h=host(&d,0);
    OK(vol->format(&h,12u,"DENSE",0));
    Layout g=geometry(&d);assert(g.unit==65536u);
    const unsigned chunks[]={2u,3u,5u,8u,13u,17u,22u,30u};
    const unsigned chunk=2u*1024u*1024u;
    uint8_t *data=malloc(chunk);assert(data);
    void *v=mount(&h);char name[16];
    for(unsigned i=0;i<8u;++i){snprintf(name,sizeof name,"/F%u.BIN",i);OK(core->create(v,name,IFS_FS_ENTRY_FILE));}
    for(unsigned n=0;n<30u;++n)for(unsigned i=0;i<8u;++i)if(n<chunks[i]){
        snprintf(name,sizeof name,"/F%u.BIN",i);pattern(data,chunk,31u*i+n);
        OK(core->write(v,name,(uint64_t)n*chunk,data,chunk));
    }
    clean(v);uint64_t free_before=free_count(&d,&g);assert(free_before<60u*1024u*1024u);
    for(unsigned policy=0u;policy<=10u;policy+=10u){
        void *plan=NULL;uint64_t moved=0u;OK(defrag->plan(v,"/",policy,&plan));
        const unsigned before_flush=d.flushes;
        OK(defrag->execute(v,plan,&moved));
        printf("METRIC: dense FAT12 policy %u: %llu bytes moved, %u durability flushes\n",policy,(unsigned long long)moved,d.flushes-before_flush);
        OK(defrag->verify(v,plan));
        defrag->release_plan(v,plan);clean(v);unmount(&d,v);v=mount(&h);
        assert(free_count(&d,&g)==free_before);
        for(unsigned i=0;i<8u;++i){
            snprintf(name,sizeof name,"/F%u.BIN",i);assert(length(v,name)==(uint64_t)chunks[i]*chunk);
            uint8_t *actual=malloc(chunk);assert(actual);
            for(unsigned n=0;n<chunks[i];++n){
                pattern(data,chunk,31u*i+n);OK(core->read(v,name,(uint64_t)n*chunk,actual,chunk));
                assert(!memcmp(data,actual,chunk));
            }
            free(actual);
        }
    }
    check_allocation(&d,v);unmount(&d,v);free(data);free(d.bytes);
    puts("PASS: high-occupancy FAT12 relocation and growth without file-sized scratch");
}

/* DOS mode must reject incompatible names before writes, including
 * the handle-create path, while accepting case-insensitive OEM 8.3 names. */
static void original_dos_names(void){
    Disk d=disk(512,0);IfsFsHostRuntimeV2 h=host(&d,0);
    OK(vol->format(&h,width,"DOS",0));void *v=mount(&h);
    OK(core->create(v,"/MiXeD.TxT",IFS_FS_ENTRY_FILE));
    OK(core->write(v,"/MIXED.TXT",0,"DOS",3));unsigned before=d.writes;
    assert(core->create(v,"/Long file name.txt",IFS_FS_ENTRY_FILE)==IFS_FS_INVALID);
    assert(core->create(v,"/Long directory name",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_INVALID);
    assert(core->create(v,"/CON.TXT",IFS_FS_ENTRY_FILE)==IFS_FS_INVALID);
    assert(core->rename(v,"/MIXED.TXT","/Long renamed name.txt")==IFS_FS_INVALID);
    void *file=NULL;
    assert(handles->open(v,"/Handle long name.txt",IFS_FS_OPEN_WRITE|IFS_FS_OPEN_CREATE,&file)==IFS_FS_INVALID);
    assert(!file&&d.writes==before);
    payload(v,"/mixed.txt",(const uint8_t*)"DOS",3);
    OK(core->rename(v,"/MIXED.TXT","/NeW.TxT"));
    clean(v);unmount(&d,v);
    Layout g=geometry(&d);unsigned found=0;
    for(unsigned i=0;i<g.roots;i++){
        const uint8_t *e=d.bytes+g.root+i*32u;
        if(!e[0])break;
        if(e[0]==0xe5)continue;
        assert(e[11]!=0x0fu&&e[12]==0u);
        if(!memcmp(e,"NEW     TXT",11))found++;
    }
    assert(found==1u);
    /* Explicit VFAT may publish genuine LFNs; strict mounts must read them. */
    vfat_profile(&h);v=mount(&h);
    OK(core->create(v,"/Native Windows name.txt",IFS_FS_ENTRY_FILE));
    OK(core->write(v,"/Native Windows name.txt",0,"VFAT",4));
    unmount(&d,v);h=host(&d,0);v=mount(&h);
    payload(v,"/Native Windows name.txt",(const uint8_t*)"VFAT",4);
    before=d.writes;assert(core->create(v,"/Other long name.txt",IFS_FS_ENTRY_FILE)==IFS_FS_INVALID);
    assert(d.writes==before);clean(v);unmount(&d,v);free(d.bytes);
    puts("PASS: original DOS 8.3 creation and explicit native VFAT interoperability");
}

int main(int argc,char **argv){
    assert(argc==4||argc==6||argc==5);setvbuf(stdout,NULL,_IONBF,0);width=(unsigned)strtoul(argv[2],NULL,10);assert(width==12||width==16);
    void *lib=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);if(!lib){fprintf(stderr,"%s\n",dlerror());return 1;}
    IfsFsModuleApiEntryV2 get=(IfsFsModuleApiEntryV2)dlsym(lib,IFS_FS_COMMON_EXPORT_V2);assert(get);
    const IfsFsModuleApiV2 *a=get();assert(ifs_fs_api_v2_valid(a,width==12?"fat12":"fat16"));
    core=(const void*)ifs_fs_group_v2(a,IFS_FS_GROUP_CORE);vol=(const void*)ifs_fs_group_v2(a,IFS_FS_GROUP_VOLUME);
    allocation=(const void*)ifs_fs_group_v2(a,IFS_FS_GROUP_ALLOCATION);assert(core&&vol&&allocation);
    handles=(const void*)ifs_fs_group_v2(a,IFS_FS_GROUP_HANDLES);meta=(const void*)ifs_fs_group_v2(a,IFS_FS_GROUP_METADATA);
    defrag=(const void*)ifs_fs_group_v2(a,IFS_FS_GROUP_DEFRAG);deleted=ifs_fs_deleted_recovery_v2(a);assert(handles&&meta&&defrag&&deleted);
    if(argc==5)repair_image(argv[3],argv[4]);
    else if(argc==6)exchange(argv[3],argv[4],argv[5]);
    else if(!strcmp(argv[3],"--metrics"))metrics();
    else if(!strcmp(argv[3],"--historical-metrics")){historical_metrics=1;metrics();}
    else if(!strcmp(argv[3],"--check")){
        native_cluster_limit();dense_relocation();original_dos_names();operations();metrics();for(unsigned i=0;i<2;i++){Disk d=disk(i?4096:512,0);IfsFsHostRuntimeV2 h=host(&d,0);OK(vol->format(&h,width,"MODEL",0));model(&d,1000,0x82b45u+i);}
    }else if(!strcmp(argv[3],"--stress")){
        for(unsigned i=0;i<4;i++){Disk d=disk(i%2?4096:512,0);IfsFsHostRuntimeV2 h=host(&d,0);OK(vol->format(&h,width,"MODEL",0));model(&d,50000,0x62d813u+17*i);}
        puts("PASS: 200000 independent model operations");
    }else if(!strcmp(argv[3],"--concurrent")){
        Worker w[8];pthread_t threads[8];
        for(unsigned i=0;i<8;i++){w[i]=(Worker){disk(i%2?4096:512,0),0x91af2u+19*i,2000};IfsFsHostRuntimeV2 h=host(&w[i].d,0);OK(vol->format(&h,width,"MODEL",0));}
        for(unsigned i=0;i<8;i++)assert(!pthread_create(&threads[i],NULL,worker,&w[i]));
        for(unsigned i=0;i<8;i++)assert(!pthread_join(threads[i],NULL));
        puts("PASS: eight independent concurrent volumes, 16000 operations");
    }else abort();
    assert(!dlclose(lib));return 0;
}

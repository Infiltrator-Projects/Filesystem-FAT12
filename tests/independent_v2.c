/* SPDX-License-Identifier: GPL-3.0-or-later
 * Independent FAT12/16 black-box qualification. The model and raw FAT
 * decoder never call provider internals or share their parser/allocator.
 * Every write is to a disposable memory image, never a block device.
 */
#define _POSIX_C_SOURCE 200809L
#include "infiltratr/filesystem_module_v2.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(x) do { if(!(x)){fprintf(stderr,"FAT independent line %d: %s\n",__LINE__,#x);exit(1);} } while(0)
#define OK(x) REQUIRE((x)==IFS_FS_OK)
typedef struct {unsigned char *p;size_t bytes;uint32_t sector;unsigned writes;int fail;} Image;
static int rd(void *ctx,uint64_t at,void *dst,uint32_t n)
{
    Image *i=ctx;
    if(i->fail || at>i->bytes || n>i->bytes-at || at%i->sector || n%i->sector)return -1;
    memcpy(dst,i->p+(size_t)at,n);return 0;
}
static int wr(void *ctx,uint64_t at,const void *src,uint32_t n)
{
    Image *i=ctx;
    if(at>i->bytes || n>i->bytes-at || at%i->sector || n%i->sector)return -1;
    memcpy(i->p+(size_t)at,src,n);++i->writes;return 0;
}
static int flush(void *ctx){(void)ctx;return 0;}
static void *alloc(void *ctx,size_t n){(void)ctx;return malloc(n);}
static void release(void *ctx,void *p){(void)ctx;free(p);}
static uint32_t le16(const unsigned char *p){return (uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t le32(const unsigned char *p){return le16(p)|(le16(p+2)<<16);}
static uint32_t rng=0x4f81ab29u;
static uint32_t rnd(void){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return rng;}
static IfsFsHostRuntimeV2 host(Image *i)
{
    IfsFsHostRuntimeV2 h={0};
    h.abi_version=IFS_FS_HOST_ABI_V2;h.structure_bytes=sizeof h;
    h.context=i;h.volume_bytes=i->bytes;h.logical_sector_bytes=i->sector;
    h.physical_sector_bytes=i->sector;h.maximum_transfer_bytes=65536u;
    h.capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE;
    h.read_at=rd;h.write_at=wr;h.flush=flush;h.allocate=alloc;h.release=release;
    REQUIRE(ifs_fs_host_v2_valid(&h));return h;
}
static const IfsFsCoreOpsV2 *fs;
static const IfsFsVolumeOpsV2 *vol;
static const IfsFsHandlesV2 *handles;
static const IfsFsDefragOpsV2 *defrag;
static const IfsFsAllocationOpsV2 *allocation;
typedef struct {uint32_t bps,unit,clusters,copies;size_t fat,spf,root,data;} Geometry;
/* Decode the actual BPB, not the mounted provider's reported geometry. */
static Geometry geometry(const Image *i,unsigned width)
{
    const unsigned char *b=i->p;
    Geometry g={0};g.bps=le16(b+11);
    REQUIRE(g.bps==512u || g.bps==1024u || g.bps==2048u || g.bps==4096u);
    REQUIRE(b[510]==0x55 && b[511]==0xaa && b[13] && b[16]);
    g.unit=g.bps*b[13];g.copies=b[16];g.fat=(size_t)le16(b+14)*g.bps;
    g.spf=(size_t)le16(b+22)*g.bps;g.root=g.fat+g.copies*g.spf;
    g.data=g.root+((le16(b+17)*32u+g.bps-1u)/g.bps)*g.bps;
    size_t bytes=(size_t)(le16(b+19)?le16(b+19):le32(b+32))*g.bps;
    REQUIRE(bytes<=i->bytes && g.data<bytes && g.spf);
    g.clusters=(uint32_t)((bytes-g.data)/g.unit);
    REQUIRE(width==12u?(g.clusters>0 && g.clusters<4085u):
            (g.clusters>=4085u && g.clusters<65525u));
    return g;
}
static unsigned fat(const Image *i,const Geometry *g,unsigned width,unsigned copy,unsigned c)
{
    size_t at=width==12u?c+c/2u:2u*c;
    REQUIRE(at+1u<g->spf && copy<g->copies);
    unsigned v=le16(i->p+g->fat+copy*g->spf+at);
    return width==12u?((c&1u)?v>>4:v&4095u):v;
}
static void check_allocation(Image *i,void *v,unsigned width)
{
    Geometry g=geometry(i,width);uint64_t free_bytes=0;
    for(unsigned c=2;c<g.clusters+2u;++c){
        unsigned x=fat(i,&g,width,0,c);
        for(unsigned k=1;k<g.copies;++k)REQUIRE(fat(i,&g,width,k,c)==x);
        if(!x)free_bytes+=g.unit;
    }
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->query(v,&info));REQUIRE(info.free_bytes==free_bytes);
    uint64_t at=0,reported=0;
    while(at<i->bytes){
        IfsFsAllocationRangeV2 ranges[7];uint32_t n=0;
        OK(allocation->map(v,at,ranges,7,&n));REQUIRE(n>0 && n<=7);
        for(uint32_t k=0;k<n;++k){
            const IfsFsAllocationRangeV2 *r=&ranges[k];
            REQUIRE(r->physical_offset==at && r->length && r->length<=i->bytes-at);
            REQUIRE(r->state==IFS_FS_SPACE_FREE || r->state==IFS_FS_SPACE_ALLOCATED || r->state==IFS_FS_SPACE_RESERVED);
            uint64_t end=at+r->length;
            if(r->state==IFS_FS_SPACE_FREE)reported+=r->length;
            uint64_t q=at;
            if(q<g.data){REQUIRE(r->state!=IFS_FS_SPACE_FREE);q=g.data;}
            for(;q<end && q<g.data+(uint64_t)g.clusters*g.unit;){
                unsigned c=(unsigned)((q-g.data)/g.unit)+2u;
                REQUIRE((r->state==IFS_FS_SPACE_FREE)==(fat(i,&g,width,0,c)==0));
                q=g.data+(uint64_t)(c-1u)*g.unit;
            }
            if(end>g.data+(uint64_t)g.clusters*g.unit)REQUIRE(r->state!=IFS_FS_SPACE_FREE);
            at=end;
        }
    }
    IfsFsAllocationRangeV2 last;uint32_t n=9;
    REQUIRE(allocation->map(v,at,&last,1,&n)==IFS_FS_END && n==0);
    REQUIRE(reported==free_bytes);
}
#define CAP 12288u
typedef struct {unsigned char data[CAP];uint32_t size;unsigned alias;int live;} Model;
static void path_for(char p[20],unsigned i,const Model *m){snprintf(p,20,"/%c%u.BIN",m->alias?'B':'A',i);}
static void verify_file(Image *i,void *v,unsigned width,unsigned index,const Model *m)
{
    char p[20],name[300];path_for(p,index,m);
    IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};
    if(!m->live){REQUIRE(fs->stat(v,p,&e)==IFS_FS_NOT_FOUND);return;}
    OK(fs->stat(v,p,&e));REQUIRE(e.type==IFS_FS_ENTRY_FILE && e.size_bytes==m->size);
    unsigned char actual[CAP];
    if(m->size){OK(fs->read(v,p,0,actual,m->size));REQUIRE(!memcmp(actual,m->data,m->size));}
    Geometry g=geometry(i,width);unsigned char shortname[11]={'A','0',' ',' ',' ',' ',' ',' ','B','I','N'};
    shortname[0]=m->alias?'B':'A';shortname[1]=(unsigned char)('0'+index);
    const unsigned char *entry=NULL;
    for(unsigned j=0;j<le16(i->p+17);++j){
        const unsigned char *q=i->p+g.root+32u*j;
        if(!q[0])break;
        if(q[11]!=15u && !memcmp(q,shortname,11)){entry=q;break;}
    }
    REQUIRE(entry && le32(entry+28)==m->size);
    unsigned c=le16(entry+26),remaining=m->size,pos=0;
    if(!remaining)REQUIRE(c==0);
    while(remaining){
        REQUIRE(c>=2u && c<g.clusters+2u);
        unsigned take=remaining<g.unit?remaining:g.unit;
        REQUIRE(!memcmp(i->p+g.data+(size_t)(c-2u)*g.unit,m->data+pos,take));
        pos+=take;remaining-=take;c=fat(i,&g,width,0,c);
    }
    if(m->size)REQUIRE(c>=(width==12u?0xff8u:0xfff8u));
    /* Page the provider's extents independently against the raw payload. */
    uint64_t offset=0,ordinal=0;
    for(;;){
        IfsFsExtentV2 ext[1];uint32_t n=0;
        int rc=defrag->map(v,p,ordinal,ext,1,&n);
        if(rc==IFS_FS_END){REQUIRE(n==0);break;}
        REQUIRE(rc==IFS_FS_OK && n==1 && ext[0].logical_offset==offset);
        REQUIRE(ext[0].length && ext[0].length<=m->size-offset &&
                ext[0].physical_offset<=i->bytes && ext[0].length<=i->bytes-ext[0].physical_offset);
        REQUIRE(!memcmp(i->p+ext[0].physical_offset,m->data+offset,(size_t)ext[0].length));
        offset+=ext[0].length;++ordinal;
    }
    REQUIRE(offset==m->size);
}
static void model_suite(Image *i,unsigned width)
{
    IfsFsHostRuntimeV2 h=host(i);
    uint32_t variant=99;void *v=NULL;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    REQUIRE(fs->probe(&h,&variant)==IFS_FS_NOT_FOUND);
    i->fail=1;REQUIRE(fs->probe(&h,&variant)==IFS_FS_IO_ERROR);i->fail=0;
    OK(vol->format(&h,width,NULL,0));OK(fs->probe(&h,&variant));REQUIRE(variant==width);
    OK(fs->mount(&h,&v,&info));REQUIRE(v && info.variant==width);
    Model m[4]={0};
    for(unsigned step=0;step<160;++step){
        unsigned k=rnd()%4u;Model *a=&m[k];char path[20];path_for(path,k,a);
        if(!a->live){OK(fs->create(v,path,IFS_FS_ENTRY_FILE));a->live=1;a->size=0;memset(a->data,0,CAP);}
        else switch(rnd()%5u){
            case 0:{unsigned off=rnd()%(CAP-513u),n=1u+rnd()%512u;unsigned char data[512];
                for(unsigned j=0;j<n;++j)data[j]=(unsigned char)rnd();
                OK(fs->write(v,path,off,data,n));
                if(off>a->size)memset(a->data+a->size,0,off-a->size);
                memcpy(a->data+off,data,n);if(off+n>a->size)a->size=off+n;break;}
            case 1:{unsigned size=rnd()%CAP;OK(fs->truncate(v,path,size));
                if(size>a->size)memset(a->data+a->size,0,size-a->size);
                a->size=size;break;}
            case 2:{char other[20];a->alias^=1u;path_for(other,k,a);OK(fs->rename(v,path,other));break;}
            case 3:OK(fs->remove(v,path));a->live=0;break;
            default:{void *file=NULL;uint32_t got=0;unsigned char b[17];
                OK(handles->open(v,path,IFS_FS_OPEN_READ,&file));
                OK(handles->pread(v,file,a->size,b,sizeof b,&got));REQUIRE(got==0);
                REQUIRE(fs->unmount(v)==IFS_FS_BUSY);OK(handles->close(v,file));break;}
        }
        if(step%8u==0 || step==159u){
            OK(vol->sync(v));uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(errors==0);
            for(unsigned j=0;j<4;++j)verify_file(i,v,width,j,&m[j]);
            check_allocation(i,v,width);
            OK(fs->unmount(v));OK(fs->mount(&h,&v,&info));
        }
    }
    OK(fs->unmount(v));
    h.capabilities=IFS_FS_HOST_READ_ONLY;h.write_at=NULL;h.flush=NULL;
    unsigned writes=i->writes;OK(fs->mount(&h,&v,&info));
    REQUIRE(fs->create(v,"/DENIED",IFS_FS_ENTRY_FILE)==IFS_FS_ACCESS);
    for(unsigned j=0;j<4;++j)verify_file(i,v,width,j,&m[j]);
    OK(fs->unmount(v));REQUIRE(i->writes==writes);
    puts("INDEPENDENT MODEL, RAW FAT, EXTENT AND ALLOCATION PASS");
}
static void exchange(Image *i,unsigned width,const char *mode,const char *filename)
{
    static const char incoming[]="canonical external payload\n",outgoing[]="native Common V2 payload\n";
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    if(!strcmp(mode,"foreign")){
        FILE *f=fopen(filename,"rb");REQUIRE(f);
        REQUIRE(fread(i->p,1,i->bytes,f)==i->bytes && fgetc(f)==EOF);REQUIRE(!fclose(f));
    }else OK(vol->format(&h,width,NULL,0));
    OK(fs->mount(&h,&v,&info));
    if(!strcmp(mode,"foreign")){
        char b[sizeof incoming-1];OK(fs->read(v,"/Foreign long name.txt",0,b,sizeof b));REQUIRE(!memcmp(b,incoming,sizeof b));
        OK(fs->rename(v,"/Foreign long name.txt","/Renamed foreign.txt"));
    }
    OK(fs->create(v,"/Native long name.txt",IFS_FS_ENTRY_FILE));
    OK(fs->write(v,"/Native long name.txt",0,outgoing,sizeof outgoing-1));
    uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(!errors);
    OK(fs->unmount(v));
    FILE *f=fopen(filename,"wb");REQUIRE(f);REQUIRE(fwrite(i->p,1,i->bytes,f)==i->bytes);REQUIRE(!fclose(f));
}

/* Corruption fixtures are made independently of CHECK/REPAIR. A canonical
 * checker must identify every one as damaged, without changing the media.
 * Do not invert expectations to accept a provider's current limitations.
 */
static unsigned char *root_entry(Image *i,const Geometry *g,const char *shortname)
{
    for(unsigned j=0;j<le16(i->p+17);++j){
        unsigned char *q=i->p+g->root+32u*j;
        if(!q[0])break;
        if(q[11]!=15u && !memcmp(q,shortname,11))return q;
    }
    return NULL;
}
static void save_fixture(const Image *i,const char *dir,const char *name)
{
    char path[4096];
    int n=snprintf(path,sizeof path,"%s/%s.img",dir,name);
    REQUIRE(n>0 && (size_t)n<sizeof path);
    FILE *f=fopen(path,"wb");REQUIRE(f);
    REQUIRE(fwrite(i->p,1,i->bytes,f)==i->bytes);REQUIRE(!fclose(f));
}
static int namespace_audit(Image *i,unsigned width,const char *dir)
{
    static const char *names[]={"duplicate-short-name","illegal-short-name",
        "lfn-checksum","orphan-lfn","wrong-dot","wrong-dotdot","label-conflict"};
    unsigned missed=0;
    for(unsigned test=0;test<sizeof names/sizeof names[0];++test){
        IfsFsHostRuntimeV2 h=host(i);void *v=NULL;
        IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};uint64_t errors=99;
        OK(vol->format(&h,width,NULL,0));
        OK(fs->mount(&h,&v,&info));
        OK(fs->create(v,"/FIRST.TXT",IFS_FS_ENTRY_FILE));
        OK(fs->create(v,"/SECOND.TXT",IFS_FS_ENTRY_FILE));
        OK(fs->create(v,"/Long filename for audit.txt",IFS_FS_ENTRY_FILE));
        OK(fs->create(v,"/PARENT",IFS_FS_ENTRY_DIRECTORY));
        OK(fs->create(v,"/PARENT/CHILD",IFS_FS_ENTRY_DIRECTORY));
        OK(vol->set_label(v,"AUDIT"));
        OK(vol->check(v,0,&errors));REQUIRE(!errors);
        OK(fs->unmount(v));
        Geometry g=geometry(i,width);
        unsigned char *first=root_entry(i,&g,"FIRST   TXT");
        unsigned char *second=root_entry(i,&g,"SECOND  TXT");
        unsigned char *parent=root_entry(i,&g,"PARENT     ");
        REQUIRE(first && second && parent);
        if(test==0)memcpy(second,first,11);
        else if(test==1)first[0]=' ';
        else if(test==2 || test==3){
            unsigned char *lfn=NULL;
            for(unsigned j=0;j<le16(i->p+17);++j){
                unsigned char *q=i->p+g.root+32u*j;
                if(!q[0])break;
                if(q[11]==15u){lfn=q;break;}
            }
            REQUIRE(lfn);
            if(test==2)lfn[13]^=0x5au;
            else {
                unsigned char *q=lfn;
                while(q< i->p+g.data && q[11]==15u)q+=32u;
                REQUIRE(q<i->p+g.data && q[0] && q[0]!=0xe5);
                q[0]=0xe5;
            }
        }else if(test==4 || test==5){
            unsigned p=le16(parent+26);REQUIRE(p>=2 && p<g.clusters+2);
            unsigned char *d=i->p+g.data+(size_t)(p-2u)*g.unit;
            REQUIRE(d[0]=='.' && d[32]=='.' && d[33]=='.');
            unsigned char *child=NULL;
            for(unsigned j=2;j<g.unit/32u;++j){
                unsigned char *q=d+32u*j;
                if(!memcmp(q,"CHILD      ",11)){child=q;break;}
            }
            REQUIRE(child);
            unsigned c=le16(child+26);REQUIRE(c>=2 && c<g.clusters+2);
            unsigned char *cd=i->p+g.data+(size_t)(c-2u)*g.unit;
            unsigned char *dot=cd+(test==4?0u:32u);
            REQUIRE(dot[0]=='.');
            dot[26]=dot[27]=0; /* neither child's self nor parent is root */
        }else memcpy(i->p+43,"CONFLICT   ",11);
        save_fixture(i,dir,names[test]);
        h.capabilities=IFS_FS_HOST_READ_ONLY;h.write_at=NULL;h.flush=NULL;
        unsigned writes=i->writes;v=NULL;errors=0;
        int rc=fs->mount(&h,&v,&info);
        int detected=rc==IFS_FS_CORRUPT;
        if(rc==IFS_FS_OK){
            rc=vol->check(v,0,&errors);
            detected=(rc==IFS_FS_OK && errors>0) || rc==IFS_FS_CORRUPT;
            OK(fs->unmount(v));
        }
        REQUIRE(i->writes==writes);
        printf("%s: %s (status %d, errors %llu)\n",names[test],
               detected?"DETECTED":"MISSED",rc,(unsigned long long)errors);
        if(!detected)++missed;
    }
    printf("Namespace corruption: %u/%zu missed\n",missed,sizeof names/sizeof names[0]);
    return missed?1:0;
}

int main(int argc,char **argv)
{
    REQUIRE(argc==3 || argc==5);
    unsigned width=(unsigned)strtoul(argv[2],NULL,10);REQUIRE(width==12u || width==16u);
    void *lib=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);REQUIRE(lib);
    void *sym=dlsym(lib,IFS_FS_COMMON_EXPORT_V2);IfsFsModuleApiEntryV2 entry=NULL;
    REQUIRE(sym && sizeof sym==sizeof entry);memcpy(&entry,&sym,sizeof entry);
    const IfsFsModuleApiV2 *api=entry();REQUIRE(ifs_fs_api_v2_valid(api,width==12u?"fat12":"fat16"));
    fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    handles=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_HANDLES);defrag=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    allocation=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
    REQUIRE(fs && vol && handles && defrag && allocation && fs->header.capabilities==IFS_FS_CORE_ALL);
    Image i={.bytes=width==12u?1440u*1024u:16u*1024u*1024u,.sector=512};
    i.p=calloc(1,i.bytes);REQUIRE(i.p);
    int rc=0;
    if(argc==3)model_suite(&i,width);
    else if(!strcmp(argv[3],"namespace-audit"))rc=namespace_audit(&i,width,argv[4]);
    else {REQUIRE(!strcmp(argv[3],"native") || !strcmp(argv[3],"foreign"));exchange(&i,width,argv[3],argv[4]);}
    free(i.p);REQUIRE(!dlclose(lib));return rc;
}

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Independent FAT12/16 black-box qualification. The model and raw FAT
 * decoder never call provider internals or share their parser/allocator.
 * Every write is to a disposable memory image, never a block device.
 */
#define _POSIX_C_SOURCE 200809L
#include "infiltratr/filesystem_module_v2.h"
#include "infiltratr/filesystem_media_v2.h"
#include "infiltratr/filesystem_deleted_v2.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(x) do { if(!(x)){fprintf(stderr,"FAT independent line %d: %s\n",__LINE__,#x);exit(1);} } while(0)
#define OK(x) REQUIRE((x)==IFS_FS_OK)
typedef struct {unsigned char *p;size_t bytes;uint32_t sector;unsigned writes,discards,reads,data_reads,data_writes;size_t data_start;int fail;uint64_t discard_at,discard_len;} Image;
static int rd(void *ctx,uint64_t at,void *dst,uint32_t n)
{
    Image *i=ctx;
    if(i->fail || at>i->bytes || n>i->bytes-at || at%i->sector || n%i->sector)return -1;
    ++i->reads;if(i->data_start && at>=i->data_start)++i->data_reads;
    memcpy(dst,i->p+(size_t)at,n);return 0;
}
static int wr(void *ctx,uint64_t at,const void *src,uint32_t n)
{
    Image *i=ctx;
    if(at>i->bytes || n>i->bytes-at || at%i->sector || n%i->sector)return -1;
    memcpy(i->p+(size_t)at,src,n);++i->writes;
    if(i->data_start && at>=i->data_start)++i->data_writes;
    return 0;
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
        "lfn-checksum","orphan-lfn","wrong-dot","wrong-dotdot","label-conflict",
        "directory-size","missing-root-label","lfn-reserved","lfn-start-cluster",
        "primary-fat-header","invalid-root-label"};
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
        if(test==2 || test==9 || test==10)
            OK(fs->write(v,"/Long filename for audit.txt",0,"keep",4));
        if(test==7) {
            OK(fs->create(v,"/PARENT/CHILD/DATA.TXT",IFS_FS_ENTRY_FILE));
            OK(fs->write(v,"/PARENT/CHILD/DATA.TXT",0,"keep",4));
        }
        if(test==11)OK(fs->write(v,"/FIRST.TXT",0,"keep",4));
        OK(vol->check(v,0,&errors));REQUIRE(!errors);
        OK(fs->unmount(v));
        Geometry g=geometry(i,width);
        unsigned char *first=root_entry(i,&g,"FIRST   TXT");
        unsigned char *second=root_entry(i,&g,"SECOND  TXT");
        unsigned char *parent=root_entry(i,&g,"PARENT     ");
        REQUIRE(first && second && parent);
        if(test==0)memcpy(second,first,11);
        else if(test==1)first[0]=' ';
        else if(test==2 || test==3 || test==9 || test==10){
            unsigned char *lfn=NULL;
            for(unsigned j=0;j<le16(i->p+17);++j){
                unsigned char *q=i->p+g.root+32u*j;
                if(!q[0])break;
                if(q[11]==15u){lfn=q;break;}
            }
            REQUIRE(lfn);
            if(test==2)lfn[13]^=0x5au;
            else if(test==9)lfn[12]=1u;
            else if(test==10)lfn[26]=2u;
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
        }else if(test==6)memcpy(i->p+43,"CONFLICT   ",11);
        else if(test==7)parent[28]=19u;
        else if(test==11){
            REQUIRE(g.copies>=2);
            size_t start=(size_t)le16(i->p+14)*le16(i->p+11);
            i->p[start]=0;
            i->p[start+1]=0;
        }else{
            unsigned char *label=root_entry(i,&g,"AUDIT      ");REQUIRE(label && label[11]==8u);
            if(test==8)label[0]=0xe5u;
            else if(test==12)label[0]='?';
        }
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
        else {
            /* Explicit repair requires a fresh writable durable lease.
             * Validate the resulting image with both CHECK and dosfstools. */
            h=host(i);v=NULL;uint64_t repaired=0;
            OK(fs->mount(&h,&v,&info));
            if(test==11){
                unsigned before=i->writes;
                REQUIRE(fs->write(v,"/FIRST.TXT",0,"bad!",4)!=IFS_FS_OK);
                REQUIRE(i->writes==before);
            }
            OK(vol->repair(v,0,&repaired));REQUIRE(repaired>0);
            OK(vol->check(v,0,&errors));REQUIRE(!errors);
            repaired=99;
            OK(vol->repair(v,0,&repaired));REQUIRE(!repaired);
            OK(fs->unmount(v));OK(fs->mount(&h,&v,&info));
            char payload[4];
            if(test==2 || test==9 || test==10){
                OK(fs->read(v,"/Long filename for audit.txt",0,payload,4));REQUIRE(!memcmp(payload,"keep",4));
            }
            if(test==7){OK(fs->read(v,"/PARENT/CHILD/DATA.TXT",0,payload,4));REQUIRE(!memcmp(payload,"keep",4));}
            if(test==11){OK(fs->read(v,"/FIRST.TXT",0,payload,4));REQUIRE(!memcmp(payload,"keep",4));}
            if(test==8 || test==12){
                REQUIRE(!memcmp(i->p+43,"NO NAME    ",11));
                char label[64];uint32_t bytes=99;OK(vol->label(v,label,sizeof label,&bytes));REQUIRE(!bytes);
            }
            OK(fs->unmount(v));
            char fixed[80];
            int len=snprintf(fixed,sizeof fixed,"repaired-%s",names[test]);
            REQUIRE(len>0 && (size_t)len<sizeof fixed);
            save_fixture(i,dir,fixed);
            printf("%s: REPAIRED and idempotent\n",names[test]);
        }
    }
    printf("Namespace corruption: %u/%zu missed\n",missed,sizeof names/sizeof names[0]);
    return missed?1:0;
}


/* Independent maintenance, metadata and media accounting, using on-media
 * values rather than provider-generated summaries to judge the result. */
static void set_raw_fat(Image *i,const Geometry *g,unsigned width,unsigned copy,unsigned c,unsigned value)
{
    size_t at=width==12u?c+c/2u:2u*c;
    REQUIRE(at+1u<g->spf && copy<g->copies);
    unsigned char *p=i->p+g->fat+copy*g->spf+at;
    if(width==16u){p[0]=(unsigned char)value;p[1]=(unsigned char)(value>>8);}
    else if(c&1u){p[0]=(unsigned char)((p[0]&15u)|(value<<4));p[1]=(unsigned char)(value>>4);}
    else{p[0]=(unsigned char)value;p[1]=(unsigned char)((p[1]&240u)|(value>>8));}
}
static unsigned find_free(const Image *i,const Geometry *g,unsigned width)
{
    for(unsigned c=2;c<g->clusters+2u;++c)if(!fat(i,g,width,0,c))return c;
    REQUIRE(0);return 0;
}
static int discard_record(void *ctx,uint64_t at,uint64_t bytes)
{
    Image *i=ctx;
    REQUIRE(at<=i->bytes && bytes<=i->bytes-at && at%i->sector==0 && bytes%i->sector==0);
    i->discard_at=at;i->discard_len=bytes;++i->discards;return 0;
}
/* A dirty writable lease must survive an unclean close. The flag is
 * cleared only after a checked durable clean unmount, never on read-only
 * access. An unrelated state bit and journal identity must survive. */
/* Four real historical static layouts, without a BPB or modern boot
 * signature. The boot code must survive both reads and native writes. */
static void dos1_suite(unsigned width)
{
    if(width!=12u)return;
    static const struct {unsigned sectors,roots,spc,fat,media;} layouts[]={
        {320,64,1,1,0xfe},{360,64,1,2,0xfc},{640,112,2,1,0xff},{720,112,2,2,0xfd}
    };
    for(unsigned n=0;n<4;++n){
        Image i={.bytes=layouts[n].sectors*512u,.sector=512};
        i.p=calloc(1,i.bytes);REQUIRE(i.p);
        i.p[0]=0xeb;i.p[1]=0x3c;i.p[2]=0x90;
        /* Arbitrary old bootstrap bytes at the modern state/signature
         * offsets are not an extended BPB and must never be altered. */
        i.p[37]=0xa4;i.p[38]=0x29;i.p[43]=0x7b;
        for(unsigned k=0;k<2;++k){
            unsigned char *fat=i.p+(1u+k*layouts[n].fat)*512u;
            fat[0]=(unsigned char)layouts[n].media;fat[1]=fat[2]=255;
            fat[3]=255;fat[4]=15; /* cluster 2 EOC */
        }
        unsigned root=1u+2u*layouts[n].fat,data=root+layouts[n].roots/16u;
        unsigned char *e=i.p+root*512u;
        memcpy(e,"ORIGINALTXT",11);e[11]=0x20;e[26]=2;e[28]=3;
        memcpy(i.p+data*512u,"DOS",3);
        unsigned char boot[512];memcpy(boot,i.p,512);
        IfsFsHostRuntimeV2 h=host(&i);
        uint32_t variant=0;OK(fs->probe(&h,&variant));REQUIRE(variant==12);
        IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};void *v=NULL;
        OK(fs->mount(&h,&v,&info));REQUIRE(info.block_bytes==layouts[n].spc*512u);
        char b[3];OK(fs->read(v,"/ORIGINAL.TXT",0,b,3));REQUIRE(!memcmp(b,"DOS",3));
        OK(fs->create(v,"/NEW.TXT",IFS_FS_ENTRY_FILE));OK(fs->write(v,"/NEW.TXT",0,"NEW",3));
        OK(vol->set_label(v,"DOSONE"));
        uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(!errors);
        OK(fs->unmount(v));REQUIRE(!memcmp(i.p,boot,512));
        h.capabilities=IFS_FS_HOST_READ_ONLY;h.write_at=NULL;h.flush=NULL;
        unsigned writes=i.writes;
        OK(fs->mount(&h,&v,&info));OK(fs->read(v,"/NEW.TXT",0,b,3));REQUIRE(!memcmp(b,"NEW",3));
        OK(fs->unmount(v));REQUIRE(i.writes==writes && !memcmp(i.p,boot,512));
        i.p[512]^=1;
        OK(fs->probe(&h,&variant));REQUIRE(variant==12u);
        writes=i.writes;OK(fs->mount(&h,&v,&info));
        OK(vol->check(v,0,&errors));REQUIRE(errors);
        REQUIRE(fs->read(v,"/ORIGINAL.TXT",0,b,3)!=IFS_FS_OK);
        uint64_t repaired=99;REQUIRE(vol->repair(v,0,&repaired)==IFS_FS_ACCESS);
        OK(fs->unmount(v));REQUIRE(i.writes==writes && !memcmp(i.p,boot,512));
        h=host(&i);OK(fs->mount(&h,&v,&info));
        OK(vol->repair(v,0,&repaired));REQUIRE(repaired);
        OK(vol->check(v,0,&errors));REQUIRE(!errors);
        OK(fs->unmount(v));OK(fs->mount(&h,&v,&info));
        OK(fs->read(v,"/ORIGINAL.TXT",0,b,3));REQUIRE(!memcmp(b,"DOS",3));
        OK(fs->read(v,"/NEW.TXT",0,b,3));REQUIRE(!memcmp(b,"NEW",3));
        OK(fs->unmount(v));REQUIRE(!memcmp(i.p,boot,512));
        i.p[512]^=1;i.p[(1u+layouts[n].fat)*512u]^=1;
        REQUIRE(fs->probe(&h,&variant)==IFS_FS_NOT_FOUND);
        free(i.p);
    }
    puts("ALL FOUR DOS 1.x BPB-LESS FLOPPY GEOMETRIES PASS");
}
static void boot_state_suite(Image *i,unsigned width)
{
    IfsFsHostRuntimeV2 h=host(i);
    void *v=NULL;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->format(&h,width,NULL,0));
    REQUIRE(i->p[38]==0x29u && !(i->p[37]&1u));
    OK(fs->mount(&h,&v,&info));REQUIRE(i->p[37]&1u);
    OK(fs->create(v,"/STATE.TXT",IFS_FS_ENTRY_FILE));
    OK(fs->write(v,"/STATE.TXT",0,"state",5));
    OK(fs->unmount(v));REQUIRE(!(i->p[37]&1u));
    /* Simulate a previously dirty image; the flag is intentionally
     * outside the stable native journal identity. */
    i->p[37]|=1u;
    IfsFsHostRuntimeV2 ro=h;ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
    unsigned writes=i->writes;OK(fs->mount(&ro,&v,&info));
    char data[5];OK(fs->read(v,"/STATE.TXT",0,data,5));REQUIRE(!memcmp(data,"state",5));
    OK(fs->unmount(v));REQUIRE((i->p[37]&1u) && i->writes==writes);
    OK(fs->mount(&h,&v,&info));REQUIRE(i->p[37]&1u);
    OK(fs->unmount(v));REQUIRE(!(i->p[37]&1u));
    puts("CLASSIC FAT BOOT DIRTY STATE PASS");
}
/* Independent classic BPB width classification at the exact cutover.
 * The string label is deliberately incorrect; the count is authoritative.
 * Also prove that an otherwise matching invalid media byte is rejected. */
static void boundary_suite(unsigned width)
{
    for(unsigned clusters=4084u;clusters<=4087u;++clusters){
        unsigned bits=clusters<4085u?12u:16u,spf=bits==12u?12u:17u;
        unsigned sectors=1u+2u*spf+32u+clusters;
        Image i={.bytes=sectors*512u,.sector=512};
        i.p=calloc(1,i.bytes);REQUIRE(i.p);
        unsigned char *b=i.p;b[0]=0xeb;b[1]=0x3c;b[2]=0x90;
        memcpy(b+3,"MSDOS5.0",8);b[12]=2;b[13]=1;b[14]=1;b[16]=2;
        b[18]=2;b[19]=(unsigned char)sectors;b[20]=(unsigned char)(sectors>>8);
        b[21]=0xf8;b[22]=(unsigned char)spf;b[24]=32;b[26]=64;
        b[38]=0x29;memcpy(b+43,"NO NAME    ",11);
        memcpy(b+54,bits==12u?"FAT16   ":"FAT12   ",8);
        b[510]=0x55;b[511]=0xaa;
        for(unsigned k=0;k<2;++k){
            unsigned char *f=b+(1u+k*spf)*512u;
            f[0]=0xf8;f[1]=f[2]=f[3]=255;
            if(bits==12u)f[3]=0; /* FAT12 entries 0 and 1 occupy 3 bytes */
        }
        IfsFsHostRuntimeV2 h=host(&i);
        h.capabilities=IFS_FS_HOST_READ_ONLY;h.write_at=NULL;h.flush=NULL;
        uint32_t variant=0;
        int rc=fs->probe(&h,&variant);
        if(bits==width){
            OK(rc);REQUIRE(variant==width);
            void *v=NULL;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
            OK(fs->mount(&h,&v,&info));uint64_t errors=99;
            OK(vol->check(v,0,&errors));REQUIRE(!errors);
            OK(fs->unmount(v));REQUIRE(!i.writes);
            b[21]=0x12;
            for(unsigned k=0;k<2;++k)b[(1u+k*spf)*512u]=0x12;
            REQUIRE(fs->probe(&h,&variant)==IFS_FS_NOT_FOUND);
        }else REQUIRE(rc==IFS_FS_NOT_FOUND);
        free(i.p);
    }
    if(width==16u){
        unsigned accepted=0,rejected=0;
        /* The native formatter has a 64-sector reserved journal and
         * 512-entry fixed root. Exercise candidate sizes around the
         * compatibility boundary rather than trusting a producer label. */
        for(unsigned sectors=4200u;sectors<=4236u;++sectors){
            Image i={.bytes=sectors*512u,.sector=512};
            i.p=calloc(1,i.bytes);REQUIRE(i.p);
            IfsFsHostRuntimeV2 h=host(&i);
            int rc=vol->format(&h,16u,NULL,0);
            if(rc==IFS_FS_OK){
                Geometry g=geometry(&i,16u);
                REQUIRE(g.clusters>=4087u);++accepted;
            }else{REQUIRE(!i.writes);++rejected;}
            free(i.p);
        }
        REQUIRE(accepted && rejected);
    }
    puts("CLASSIC FAT WIDTH BOUNDARIES AND MEDIA DESCRIPTOR PASS");
}
static uint64_t timezone_clock(void *ctx){(void)ctx;return UINT64_C(946683000000000000);}
static void options_suite(Image *i,unsigned width,const IfsFsModuleApiV2 *api)
{
    const IfsFsMetadataOpsV2 *meta=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_METADATA);
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    uint32_t options[4]={1,60,0,0};
    h.options_format_id=width==12u?"fat12":"fat16";h.options_data=options;h.options_bytes=sizeof options;
    h.capabilities|=IFS_FS_HOST_CLOCK;h.monotonic_ns=timezone_clock;h.realtime_ns=timezone_clock;
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/ZONE.TXT",IFS_FS_ENTRY_FILE));OK(fs->write(v,"/ZONE.TXT",0,"z",1));
    IfsFsMetadataV2 got={.structure_bytes=sizeof got};
    OK(meta->get(v,"/ZONE.TXT",&got));REQUIRE(got.modified_ns==(int64_t)timezone_clock(NULL));
    Geometry g=geometry(i,width);
    unsigned char *e=root_entry(i,&g,"ZONE    TXT");
    REQUIRE(e && le16(e+24)==0x2821u && le16(e+22)==(30u<<5));
    IfsFsMetadataV2 set={.structure_bytes=sizeof set,.mask=IFS_FS_METADATA_CREATED|IFS_FS_METADATA_MODIFIED,
        .created_ns=INT64_C(946683002340000000),.modified_ns=INT64_C(946683002000000000)};
    OK(meta->set(v,"/ZONE.TXT",&set));OK(meta->get(v,"/ZONE.TXT",&got));
    REQUIRE(got.created_ns==set.created_ns && got.modified_ns==set.modified_ns);
    OK(fs->unmount(v));
    IfsFsHostRuntimeV2 utc=host(i);utc.capabilities=IFS_FS_HOST_READ_ONLY;utc.write_at=NULL;utc.flush=NULL;
    OK(fs->mount(&utc,&v,&info));OK(meta->get(v,"/ZONE.TXT",&got));
    REQUIRE(got.created_ns==set.created_ns+INT64_C(3600000000000) &&
        got.modified_ns==set.modified_ns+INT64_C(3600000000000));
    OK(fs->unmount(v));
    /* A malformed option must be refused before changing the volume. */
    options[1]=1441;unsigned writes=i->writes;
    REQUIRE(fs->mount(&h,&v,&info)==IFS_FS_INVALID && i->writes==writes);
    options[1]=0;h=host(i);
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/CHOICE.BIN",IFS_FS_ENTRY_FILE));
    unsigned unit=info.block_bytes;REQUIRE(unit<=CAP/2u);
    unsigned char payload[CAP];memset(payload,0x41,unit);memset(payload+unit,0x42,unit);
    OK(fs->write(v,"/CHOICE.BIN",0,payload,unit*2u));OK(fs->unmount(v));
    g=geometry(i,width);e=root_entry(i,&g,"CHOICE  BIN");REQUIRE(e);
    unsigned first=le16(e+26),second=fat(i,&g,width,0,first),alternate=find_free(i,&g,width);
    REQUIRE(second>=2u && second<g.clusters+2u && alternate!=second);
    memset(i->p+g.data+(size_t)(alternate-2u)*g.unit,0x43,g.unit);
    /* Two independently consistent but contradictory allocations. */
    set_raw_fat(i,&g,width,1,first,alternate);
    set_raw_fat(i,&g,width,1,second,0);
    set_raw_fat(i,&g,width,1,alternate,width==12u?0xfffu:0xffffu);
    OK(fs->mount(&h,&v,&info));uint64_t repaired=0;
    REQUIRE(vol->repair(v,0,&repaired)==IFS_FS_CORRUPT);
    REQUIRE(fat(i,&g,width,0,first)==second && fat(i,&g,width,1,first)==alternate);
    OK(fs->unmount(v));
    options[2]=2;h.options_format_id=width==12u?"fat12":"fat16";
    h.options_data=options;h.options_bytes=sizeof options;
    OK(fs->mount(&h,&v,&info));OK(vol->repair(v,0,&repaired));REQUIRE(repaired);
    REQUIRE(fat(i,&g,width,0,first)==alternate && fat(i,&g,width,0,second)==0);
    uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(!errors);
    OK(fs->read(v,"/CHOICE.BIN",0,payload,unit*2u));
    for(unsigned j=0;j<unit;++j)REQUIRE(payload[j]==0x41 && payload[unit+j]==0x43);
    OK(fs->unmount(v));
    puts("CANONICAL V2 CIVIL TIME AND EXPLICIT MIRROR SELECTION PASS");
}
static void maintenance_suite(Image *i,unsigned width,const IfsFsModuleApiV2 *api)
{
    const IfsFsMetadataOpsV2 *meta=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_METADATA);
    const IfsFsFormatProfileOpsV2 *profile=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_FORMAT_PROFILE);
    const IfsFsVolumeMediaOpsV2 *media=ifs_fs_volume_media_v2(api);
    REQUIRE(meta && meta->get && meta->set && profile && profile->get_default && media && media->retire);
    IfsFsFormatProfileV2 defaults={.structure_bytes=sizeof defaults};
    OK(profile->get_default(&defaults));REQUIRE(ifs_fs_format_profile_v2_valid(&defaults) &&
        defaults.format_variant==width && defaults.probe_variant==width);
    REQUIRE(!(vol->header.capabilities&IFS_FS_VOLUME_RESIZE) && !vol->resize);
    REQUIRE(!meta->symlink && !meta->hardlink && !meta->get_xattr && !meta->get_acl);
    IfsFsHostRuntimeV2 h=host(i);
    h.capabilities|=IFS_FS_HOST_DISCARD;h.discard=discard_record;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};void *v=NULL;
    uint64_t errors=99;
    for(unsigned policy_index=0;policy_index<2;++policy_index){
        OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
        REQUIRE(info.block_bytes>0 && info.block_bytes<=CAP/3u);
        unsigned unit=info.block_bytes;Model models[2]={0};
        for(unsigned f=0;f<2;++f){
            char path[20];path_for(path,f,&models[f]);
            OK(fs->create(v,path,IFS_FS_ENTRY_FILE));models[f].live=1;models[f].size=unit*3u;
            for(unsigned j=0;j<unit*3u;++j)models[f].data[j]=(unsigned char)((f+1u)*37u+j*19u+(j/unit)*11u);
        }
        for(unsigned j=0;j<3;++j)for(unsigned f=0;f<2;++f){
            char path[20];path_for(path,f,&models[f]);
            OK(fs->write(v,path,j*unit,models[f].data+j*unit,unit));
        }
        OK(vol->sync(v));
        for(unsigned f=0;f<2;++f){
            char path[20];path_for(path,f,&models[f]);IfsFsExtentV2 ext[8];uint32_t count=0;
            OK(defrag->map(v,path,0,ext,8,&count));REQUIRE(count>1);
            verify_file(i,v,width,f,&models[f]);
        }
        void *plan=NULL;uint64_t moved=0;
        OK(defrag->plan(v,"/",policy_index?10u:0u,&plan));REQUIRE(plan);
        OK(defrag->execute(v,plan,&moved));REQUIRE(moved>0);
        OK(defrag->verify(v,plan));defrag->release_plan(v,plan);
        OK(fs->unmount(v));OK(fs->mount(&h,&v,&info));
        for(unsigned f=0;f<2;++f){
            char path[20];path_for(path,f,&models[f]);IfsFsExtentV2 ext[8];uint32_t count=0;
            OK(defrag->map(v,path,0,ext,8,&count));REQUIRE(count==1 && ext[0].length==3u*unit);
            verify_file(i,v,width,f,&models[f]);
            if(policy_index){
                Geometry g=geometry(i,width);
                unsigned next=(unsigned)((ext[0].physical_offset-g.data)/unit)+2u+3u;
                REQUIRE(next<g.clusters+2u && fat(i,&g,width,0,next)==0);
            }
        }
        OK(vol->check(v,0,&errors));REQUIRE(!errors);
        OK(vol->scrub(v,0,&errors));REQUIRE(!errors);
        check_allocation(i,v,width);
        OK(fs->unmount(v));
    }
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/META.TXT",IFS_FS_ENTRY_FILE));
    OK(fs->write(v,"/META.TXT",0,"z",1));
    IfsFsMetadataV2 desired={.structure_bytes=sizeof desired,
        .mask=IFS_FS_METADATA_CREATED|IFS_FS_METADATA_MODIFIED|IFS_FS_METADATA_ACCESSED|IFS_FS_METADATA_ATTRIBUTES,
        .created_ns=INT64_C(946684801230000000),.modified_ns=INT64_C(946684802000000000),
        .accessed_ns=INT64_C(946684800000000000),.attributes=0x24u};
    OK(meta->set(v,"/META.TXT",&desired));OK(vol->set_label(v,"ORACLE"));
    OK(vol->sync(v));
    Geometry g=geometry(i,width);
    unsigned char *entry=root_entry(i,&g,"META    TXT");
    REQUIRE(entry && entry[11]==0x24u && entry[13]==123u &&
        le16(entry+14)==0 && le16(entry+16)==0x2821u &&
        le16(entry+18)==0x2821u && le16(entry+22)==1u && le16(entry+24)==0x2821u);
    REQUIRE(!memcmp(i->p+43,"ORACLE     ",11));
    unsigned c=le16(entry+26),free_c=find_free(i,&g,width);
    uint64_t occupied=g.data+(uint64_t)(c-2u)*g.unit;
    uint64_t vacant=g.data+(uint64_t)(free_c-2u)*g.unit;
    unsigned before=i->discards;
    REQUIRE(vol->trim(v,occupied,g.unit)==IFS_FS_ACCESS && i->discards==before);
    OK(vol->trim(v,vacant,g.unit));
    REQUIRE(i->discards==before+1u && i->discard_at==vacant && i->discard_len==g.unit);
    IfsFsMediaTargetV2 target={.host=&h,.variant=width};
    REQUIRE(media->retire(&target,vacant,g.unit)==IFS_FS_BUSY);
    OK(fs->unmount(v));
    OK(media->retire(&target,vacant,g.unit));
    REQUIRE(fat(i,&g,width,0,free_c)==(width==12u?0xff7u:0xfff7u));
    for(unsigned k=1;k<g.copies;++k)REQUIRE(fat(i,&g,width,k,free_c)==fat(i,&g,width,0,free_c));
    /* Add an orphan to exactly one FAT copy. A repair must select the
     * independently sound copy, not copy the first table unconditionally. */
    REQUIRE(g.copies>=2u);unsigned bad=find_free(i,&g,width);
    set_raw_fat(i,&g,width,1,bad,width==12u?0xfffu:0xffffu);
    OK(fs->mount(&h,&v,&info));OK(vol->check(v,0,&errors));REQUIRE(errors>0);
    uint64_t repairs=0;OK(vol->repair(v,0,&repairs));REQUIRE(repairs>0);
    OK(vol->check(v,0,&errors));REQUIRE(!errors && fat(i,&g,width,1,bad)==0);
    IfsFsMetadataV2 got={.structure_bytes=sizeof got};
    OK(meta->get(v,"/META.TXT",&got));
    REQUIRE(got.created_ns==desired.created_ns && got.modified_ns==desired.modified_ns &&
        got.accessed_ns==desired.accessed_ns && got.attributes==desired.attributes);
    char label[32];uint32_t bytes=0;OK(vol->label(v,label,sizeof label,&bytes));REQUIRE(!strcmp(label,"ORACLE"));
    char z=0;OK(fs->read(v,"/META.TXT",0,&z,1));REQUIRE(z=='z');
    REQUIRE(vol->trim(v,vacant,g.unit)==IFS_FS_ACCESS);
    check_allocation(i,v,width);
    OK(fs->unmount(v));
    /* Same 512-byte formatted media under a strict 4096-byte host lease. */
    REQUIRE(i->bytes%4096u==0);i->sector=4096;h=host(i);
    h.capabilities=IFS_FS_HOST_READ_ONLY;h.write_at=NULL;h.flush=NULL;
    before=i->writes;OK(fs->mount(&h,&v,&info));
    OK(fs->read(v,"/META.TXT",0,&z,1));REQUIRE(z=='z');
    OK(fs->unmount(v));REQUIRE(i->writes==before);i->sector=512;
    puts("INDEPENDENT METADATA, RELOCATION, REPAIR, SCRUB, TRIM AND RETIRE PASS");
}


/* Interleaved operations, live handles and directory cursors on distinct
 * images must survive context switches without touching the other image. */
static void multi_volume_suite(unsigned width,size_t bytes)
{
    Image a={.bytes=bytes,.sector=512},b={.bytes=bytes,.sector=512};
    a.p=calloc(1,bytes);b.p=calloc(1,bytes);REQUIRE(a.p && b.p);
    IfsFsHostRuntimeV2 ha=host(&a),hb=host(&b);
    IfsFsVolumeInfoV2 ia={.structure_bytes=sizeof ia},ib={.structure_bytes=sizeof ib};
    void *va=NULL,*vb=NULL,*duplicate=NULL,*fa=NULL,*fb=NULL,*cursor=NULL;
    OK(vol->format(&ha,width,NULL,0));OK(vol->format(&hb,width,NULL,0));
    OK(fs->mount(&ha,&va,&ia));OK(fs->mount(&hb,&vb,&ib));REQUIRE(va && vb && va!=vb);
    REQUIRE(fs->mount(&ha,&duplicate,&ia)==IFS_FS_BUSY && !duplicate);
    OK(fs->create(va,"/ALPHA.TXT",IFS_FS_ENTRY_FILE));
    OK(fs->create(vb,"/BETA.TXT",IFS_FS_ENTRY_FILE));
    OK(handles->open(va,"/ALPHA.TXT",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE,&fa));
    OK(handles->open(vb,"/BETA.TXT",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE,&fb));
    REQUIRE(fa!=fb);
    uint32_t n=0;char data[4];
    unsigned before=b.writes;
    OK(handles->pwrite(va,fa,0,"AAAA",4,&n));REQUIRE(n==4 && b.writes==before);
    before=a.writes;
    OK(handles->pwrite(vb,fb,0,"BBBB",4,&n));REQUIRE(n==4 && a.writes==before);
    for(unsigned j=0;j<20;++j){
        OK(handles->pread(va,fa,0,data,4,&n));REQUIRE(n==4 && !memcmp(data,"AAAA",4));
        OK(handles->pread(vb,fb,0,data,4,&n));REQUIRE(n==4 && !memcmp(data,"BBBB",4));
        REQUIRE(handles->pread(va,fb,0,data,4,&n)==IFS_FS_INVALID);
    }
    REQUIRE(fs->unmount(va)==IFS_FS_BUSY);
    OK(handles->close(va,fa));OK(handles->close(vb,fb));
    OK(handles->open_dir(va,"/",&cursor));
    OK(vol->set_label(vb,"SECOND"));
    char name[64];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};
    OK(handles->next_dir(va,cursor,&e));REQUIRE(!strcmp(name,"ALPHA.TXT"));
    OK(handles->close_dir(va,cursor));OK(fs->unmount(va));
    REQUIRE(fs->stat(va,"/ALPHA.TXT",&e)==IFS_FS_INVALID);
    OK(fs->read(vb,"/BETA.TXT",0,data,4));REQUIRE(!memcmp(data,"BBBB",4));
    OK(fs->mount(&ha,&va,&ia));
    OK(fs->read(va,"/ALPHA.TXT",0,data,4));REQUIRE(!memcmp(data,"AAAA",4));
    REQUIRE(fs->stat(va,"/BETA.TXT",&e)==IFS_FS_NOT_FOUND);
    REQUIRE(fs->stat(vb,"/ALPHA.TXT",&e)==IFS_FS_NOT_FOUND);
    uint64_t errors=99;OK(vol->check(va,0,&errors));REQUIRE(!errors);
    OK(vol->check(vb,0,&errors));REQUIRE(!errors);
    OK(fs->unmount(vb));OK(fs->unmount(va));free(a.p);free(b.p);
    puts("INDEPENDENT SIMULTANEOUS VOLUME ISOLATION PASS");
}


/* Independently validate the explicit undelete contract, not merely the
 * existence of a callback. The data and FAT ownership must agree after
 * recovery and a conflicting live allocation must never be overwritten. */
static void deleted_suite(Image *i,unsigned width,const IfsFsModuleApiV2 *api)
{
    const IfsFsDeletedRecoveryOpsV2 *du=ifs_fs_deleted_recovery_v2(api);REQUIRE(du);
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/SUB",IFS_FS_ENTRY_DIRECTORY));
    OK(fs->create(v,"/SUB/LOST.BIN",IFS_FS_ENTRY_FILE));
    unsigned char data[CAP];unsigned size=info.block_bytes*2u+7u;REQUIRE(size<=CAP);
    for(unsigned j=0;j<size;++j)data[j]=(unsigned char)(j*31u+17u);
    OK(fs->write(v,"/SUB/LOST.BIN",0,data,size));OK(fs->remove(v,"/SUB/LOST.BIN"));
    IfsFsDeletedEntryV2 e={.structure_bytes=sizeof e};OK(du->next(v,"/SUB",0,&e));
    REQUIRE(e.size_bytes==size && (e.flags&IFS_FS_DELETED_CONTIGUOUS_POSSIBLE));
    uint64_t restored=99;unsigned writes=i->writes;
    REQUIRE(du->restore(v,"/SUB",e.cookie,e.fingerprint,"NEW.BIN",0,&restored)==IFS_FS_INVALID && !restored);
    REQUIRE(du->restore(v,"/SUB",e.cookie,e.fingerprint^1u,"NEW.BIN",IFS_FS_DELETED_ASSUME_CONTIGUOUS,&restored)==IFS_FS_NOT_FOUND && !restored);
    REQUIRE(i->writes==writes);
    OK(du->restore(v,"/SUB",e.cookie,e.fingerprint,"NEW.BIN",IFS_FS_DELETED_ASSUME_CONTIGUOUS,&restored));
    REQUIRE(restored==size);unsigned char actual[CAP];OK(fs->read(v,"/SUB/NEW.BIN",0,actual,size));
    REQUIRE(!memcmp(actual,data,size));check_allocation(i,v,width);
    REQUIRE(du->next(v,"/SUB",0,&e)==IFS_FS_END);
    OK(fs->unmount(v));OK(fs->mount(&h,&v,&info));
    OK(fs->read(v,"/SUB/NEW.BIN",0,actual,size));REQUIRE(!memcmp(actual,data,size));
    OK(fs->create(v,"/EMPTY.TXT",IFS_FS_ENTRY_FILE));OK(fs->remove(v,"/EMPTY.TXT"));
    OK(du->next(v,"/",0,&e));REQUIRE(!e.size_bytes && (e.flags&IFS_FS_DELETED_CONTIGUOUS_POSSIBLE));
    OK(du->restore(v,"/",e.cookie,e.fingerprint,"EMPTY2.TXT",IFS_FS_DELETED_ASSUME_CONTIGUOUS,&restored));REQUIRE(!restored);
    uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(!errors);
    OK(fs->unmount(v));
    puts("INDEPENDENT DELETED FILE RECOVERY PASS");
}


/* Reject ENOSPC before even extending a gap. A failed path/handle growth
 * cannot consume free space or alter the original file bytes. */
static void capacity_suite(Image *i,unsigned width)
{
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL,*f=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/LIMIT.BIN",IFS_FS_ENTRY_FILE));
    OK(fs->write(v,"/LIMIT.BIN",0,"keep",4));
    OK(vol->query(v,&info));uint64_t free=info.free_bytes;
    uint64_t impossible=free+2u*info.block_bytes;
    REQUIRE(impossible<UINT32_MAX);
    unsigned writes=i->writes;
    REQUIRE(fs->write(v,"/LIMIT.BIN",impossible,"x",1)==IFS_FS_NO_SPACE);
    REQUIRE(fs->truncate(v,"/LIMIT.BIN",impossible)==IFS_FS_NO_SPACE);
    REQUIRE(i->writes==writes);
    OK(handles->open(v,"/LIMIT.BIN",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE,&f));
    writes=i->writes;uint32_t got=99;
    REQUIRE(handles->pwrite(v,f,impossible,"x",1,&got)==IFS_FS_NO_SPACE && !got);
    REQUIRE(handles->resize(v,f,impossible)==IFS_FS_NO_SPACE);
    REQUIRE(i->writes==writes);
    OK(handles->close(v,f));OK(vol->query(v,&info));REQUIRE(info.free_bytes==free);
    char name[32],buf[4];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};
    OK(fs->stat(v,"/LIMIT.BIN",&e));REQUIRE(e.size_bytes==4);
    OK(fs->read(v,"/LIMIT.BIN",0,buf,4));REQUIRE(!memcmp(buf,"keep",4));
    uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(!errors);
    OK(fs->unmount(v));puts("INDEPENDENT NO-SPACE PREFLIGHT PASS");
}


/* An orphan graph with a cycle, two heads sharing a tail, and a pointer
 * into a live file. Every orphan payload must survive exactly once, and
 * the live file and all its allocations must remain untouched. */
static void orphan_graph_suite(Image *i,unsigned width,const char *filename)
{
    FILE *f=fopen(filename,"rb");REQUIRE(f);
    REQUIRE(fread(i->p,1,i->bytes,f)==i->bytes && fgetc(f)==EOF);REQUIRE(!fclose(f));
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(fs->mount(&h,&v,&info));OK(fs->create(v,"/LIVE.BIN",IFS_FS_ENTRY_FILE));
    OK(fs->write(v,"/LIVE.BIN",0,"LIVE",4));OK(fs->unmount(v));
    Geometry g=geometry(i,width);unsigned char *live=root_entry(i,&g,"LIVE    BIN");REQUIRE(live);
    unsigned live_c=le16(live+26),c[6],count=0;
    for(unsigned k=2;k<g.clusters+2u && count<6;++k)if(!fat(i,&g,width,0,k))c[count++]=k;
    REQUIRE(count==6);
    unsigned next[6]={c[1],c[0],c[4],c[4],width==12u?0xfffu:0xffffu,live_c};
    for(unsigned k=0;k<6;++k){
        for(unsigned j=0;j<g.copies;++j)set_raw_fat(i,&g,width,j,c[k],next[k]);
        memset(i->p+g.data+(size_t)(c[k]-2u)*g.unit,(int)(0x71u+k),g.unit);
    }
    OK(fs->mount(&h,&v,&info));uint64_t errors=0,recovered=0;
    OK(vol->check(v,0,&errors));REQUIRE(errors>0);
    OK(defrag->recover(v,0,&recovered));REQUIRE(recovered==4);
    OK(vol->check(v,0,&errors));REQUIRE(!errors);
    char payload[4];OK(fs->read(v,"/LIVE.BIN",0,payload,4));REQUIRE(!memcmp(payload,"LIVE",4));
    unsigned seen=0;char name[300];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};
    unsigned char *buf=malloc(g.unit);REQUIRE(buf);
    for(uint64_t ordinal=0;;++ordinal){
        int rc=fs->directory_entry(v,"/",ordinal,&e);if(rc==IFS_FS_END)break;OK(rc);
        if(!strstr(name,".CHK"))continue;
        char path[302];snprintf(path,sizeof path,"/%s",name);REQUIRE(e.size_bytes && e.size_bytes%g.unit==0);
        for(uint64_t at=0;at<e.size_bytes;at+=g.unit){
            OK(fs->read(v,path,at,buf,g.unit));REQUIRE(buf[0]>=0x71u && buf[0]<0x77u);
            unsigned bit=1u<<(buf[0]-0x71u);REQUIRE(!(seen&bit));seen|=bit;
            for(unsigned j=0;j<g.unit;++j)REQUIRE(buf[j]==buf[0]);
        }
    }
    free(buf);REQUIRE(seen==63u);OK(fs->unmount(v));
    f=fopen(filename,"wb");REQUIRE(f);REQUIRE(fwrite(i->p,1,i->bytes,f)==i->bytes);REQUIRE(!fclose(f));
    puts("INDEPENDENT CYCLIC AND CROSS-LINKED ORPHAN GRAPH RECOVERY PASS");
}


/* A file with a circular chain is not readable as repeated payload, nor
 * may ordinary truncate/delete silently free the damaged chain. */
static void cycle_suite(Image *i,unsigned width)
{
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL,*f=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/CYCLE.BIN",IFS_FS_ENTRY_FILE));
    unsigned size=info.block_bytes*3u;unsigned char *buf=malloc(size);REQUIRE(buf);
    memset(buf,0x6b,size);OK(fs->write(v,"/CYCLE.BIN",0,buf,size));OK(fs->unmount(v));
    Geometry g=geometry(i,width);unsigned char *e=root_entry(i,&g,"CYCLE   BIN");REQUIRE(e);
    unsigned first=le16(e+26),second=fat(i,&g,width,0,first),third=fat(i,&g,width,0,second);
    REQUIRE(second>=2 && third>=2 && third<g.clusters+2);
    for(unsigned k=0;k<g.copies;++k)set_raw_fat(i,&g,width,k,third,first);
    OK(fs->mount(&h,&v,&info));unsigned writes=i->writes;
    REQUIRE(fs->read(v,"/CYCLE.BIN",0,buf,size)==IFS_FS_CORRUPT);
    REQUIRE(handles->open(v,"/CYCLE.BIN",IFS_FS_OPEN_READ,&f)==IFS_FS_CORRUPT && !f);
    REQUIRE(fs->truncate(v,"/CYCLE.BIN",0)==IFS_FS_CORRUPT);
    REQUIRE(fs->remove(v,"/CYCLE.BIN")==IFS_FS_CORRUPT);
    REQUIRE(i->writes==writes);
    uint64_t errors=0;OK(vol->check(v,0,&errors));REQUIRE(errors>0);
    OK(fs->unmount(v));free(buf);
    puts("INDEPENDENT ORDINARY FILE CHAIN CYCLE REJECTION PASS");
}
/* Measure host transactions, not elapsed wall time. A sequential read
 * across eight clusters must issue fewer than eight payload transfers.
 * Then verify a second allocation-map page avoids another full check. */
static void io_efficiency_suite(Image *i,unsigned width)
{
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/BULK.BIN",IFS_FS_ENTRY_FILE));
    unsigned size=info.block_bytes*8u;REQUIRE(size<=65536u);
    unsigned char *buf=malloc(size),*actual=malloc(size);REQUIRE(buf && actual);
    for(unsigned j=0;j<size;++j)buf[j]=(unsigned char)(j*19u+7u);
    Geometry g=geometry(i,width);i->data_start=g.data;i->data_writes=0;
    OK(fs->write(v,"/BULK.BIN",0,buf,size));REQUIRE(i->data_writes<8u);
    i->data_reads=0;
    OK(fs->read(v,"/BULK.BIN",0,actual,size));REQUIRE(!memcmp(buf,actual,size));
    REQUIRE(i->data_reads<8u);printf("Eight-cluster transfer payload calls: write=%u read=%u\n",i->data_writes,i->data_reads);i->data_start=0;
    IfsFsAllocationRangeV2 a;uint32_t count=0;
    OK(allocation->map(v,0,&a,1,&count));REQUIRE(count==1);
    unsigned first_reads=i->reads;uint64_t next=a.physical_offset+a.length;
    OK(allocation->map(v,next,&a,1,&count));REQUIRE(count==1);
    unsigned page_reads=i->reads-first_reads;
    OK(fs->create(v,"/MORE.BIN",IFS_FS_ENTRY_FILE));OK(fs->write(v,"/MORE.BIN",0,"x",1));
    unsigned before=i->reads;OK(allocation->map(v,next,&a,1,&count));
    REQUIRE(i->reads-before>page_reads);
    check_allocation(i,v,width);
    OK(fs->unmount(v));free(buf);free(actual);
    puts("INDEPENDENT CONTIGUOUS TRANSFER AND PAGINATION CACHE PASS");
}


/* Lookups reuse only a verified directory slot, not stale metadata.
 * Rename, deletion, recreation and long-name aliases must invalidate it. */
static void directory_cache_suite(Image *i,unsigned width)
{
    IfsFsHostRuntimeV2 h=host(i);void *v=NULL,*f=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(vol->format(&h,width,NULL,0));OK(fs->mount(&h,&v,&info));
    OK(fs->create(v,"/DIR",IFS_FS_ENTRY_DIRECTORY));
    for(unsigned j=0;j<72;++j){
        char path[40];snprintf(path,sizeof path,"/DIR/F%03u.TXT",j);
        OK(fs->create(v,path,IFS_FS_ENTRY_FILE));
    }
    OK(fs->create(v,"/DIR/Repeated long filename.bin",IFS_FS_ENTRY_FILE));
    OK(fs->write(v,"/DIR/Repeated long filename.bin",0,"old",3));
    /* Discard the creation/initial-write lookup cache before timing. */
    OK(fs->unmount(v));OK(fs->mount(&h,&v,&info));
    char name[300];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};
    unsigned reads=i->reads;OK(fs->stat(v,"/DIR/Repeated long filename.bin",&e));
    unsigned cold=i->reads-reads;
    reads=i->reads;OK(fs->stat(v,"/DIR/Repeated long filename.bin",&e));
    printf("Directory lookup host reads: cold=%u warm=%u\n",cold,i->reads-reads);
    REQUIRE(i->reads-reads<cold && e.size_bytes==3);
    OK(fs->rename(v,"/DIR/Repeated long filename.bin","/DIR/Another name.bin"));
    REQUIRE(fs->stat(v,"/DIR/Repeated long filename.bin",&e)==IFS_FS_NOT_FOUND);
    OK(fs->create(v,"/DIR/Repeated long filename.bin",IFS_FS_ENTRY_FILE));
    OK(fs->stat(v,"/DIR/Repeated long filename.bin",&e));REQUIRE(!e.size_bytes);
    OK(fs->stat(v,"/DIR/Another name.bin",&e));REQUIRE(e.size_bytes==3);
    OK(fs->remove(v,"/DIR/F030.TXT"));
    OK(fs->create(v,"/DIR/NEW.TXT",IFS_FS_ENTRY_FILE));
    REQUIRE(fs->stat(v,"/DIR/F030.TXT",&e)==IFS_FS_NOT_FOUND);
    OK(fs->stat(v,"/DIR/NEW.TXT",&e));
    /* Read/write handles build an extent map lazily and discard it before
     * any chain mutation, including shrinking and regrowing the same file. */
    OK(handles->open(v,"/DIR/Another name.bin",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE,&f));
    unsigned length=info.block_bytes*3u;unsigned char *buf=malloc(length),*actual=malloc(length);REQUIRE(buf && actual);
    memset(buf,0x6c,length);uint32_t n=0;
    OK(handles->pwrite(v,f,0,buf,length,&n));REQUIRE(n==length);
    OK(handles->pread(v,f,0,actual,length,&n));REQUIRE(n==length && !memcmp(buf,actual,length));
    OK(handles->resize(v,f,1));OK(handles->resize(v,f,length));
    OK(handles->pread(v,f,0,actual,length,&n));REQUIRE(n==length && actual[0]==0x6c);
    for(unsigned j=1;j<length;++j)REQUIRE(!actual[j]);
    OK(handles->close(v,f));free(buf);free(actual);
    uint64_t errors=99;OK(vol->check(v,0,&errors));REQUIRE(!errors);
    OK(fs->unmount(v));puts("INDEPENDENT DIRECTORY AND MUTABLE HANDLE CACHE PASS");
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
    if(argc==3){model_suite(&i,width);capacity_suite(&i,width);cycle_suite(&i,width);io_efficiency_suite(&i,width);directory_cache_suite(&i,width);multi_volume_suite(width,i.bytes);deleted_suite(&i,width,api);maintenance_suite(&i,width,api);boot_state_suite(&i,width);boundary_suite(width);options_suite(&i,width,api);dos1_suite(width);}
    else if(!strcmp(argv[3],"orphan-graph"))orphan_graph_suite(&i,width,argv[4]);
    else if(!strcmp(argv[3],"namespace-audit"))rc=namespace_audit(&i,width,argv[4]);
    else {REQUIRE(!strcmp(argv[3],"native") || !strcmp(argv[3],"foreign"));exchange(&i,width,argv[3],argv[4]);}
    free(i.p);REQUIRE(!dlclose(lib));return rc;
}

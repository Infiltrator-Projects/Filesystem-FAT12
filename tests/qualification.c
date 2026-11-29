/* SPDX-License-Identifier: GPL-3.0-or-later
 * Independent black-box qualification. Only the public Common V2 header is
 * linked; storage, file content and allocation expectations belong to the test.
 */
#include <infiltratr/filesystem_module_v2.h>
#include <infiltratr/filesystem_deleted_v2.h>
#include <infiltratr/filesystem_format_choices_v2.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x); exit(1); } } while(0)
#define OK(x) do { int result_=(x); if(result_!=IFS_FS_OK){fprintf(stderr,"%s:%d: %s returned %d\n",__FILE__,__LINE__,#x,result_);exit(1);} } while(0)
typedef struct { uint8_t *data; size_t size; uint32_t sector; uint64_t reads,writes,flushes; int fail_read; } Disk;
static unsigned width;
static const IfsFsModuleApiV2 *api;
static const IfsFsCoreOpsV2 *core;
static const IfsFsVolumeOpsV2 *vol;
static const IfsFsHandlesV2 *handles;
static const IfsFsMetadataOpsV2 *meta;
static const IfsFsDefragOpsV2 *defrag;
static const IfsFsAllocationOpsV2 *allocation;
static const IfsFsDeletedRecoveryOpsV2 *deleted;
static const IfsFsVolumeMediaOpsV2 *media;
static void *mem_alloc(void *ctx,size_t n){(void)ctx;return malloc(n);}
static void mem_free(void *ctx,void *p){(void)ctx;free(p);}
static void bounds(Disk *d,uint64_t off,uint32_t n){
    REQUIRE(n && n<=65536 && off%d->sector==0 && n%d->sector==0);
    REQUIRE(off<=d->size && n<=d->size-off);
}
static int read_disk(void *ctx,uint64_t off,void *buf,uint32_t n){
    Disk *d=ctx;bounds(d,off,n);d->reads++;if(d->fail_read)return -1;
    memcpy(buf,d->data+off,n);return 0;
}
static int write_disk(void *ctx,uint64_t off,const void *buf,uint32_t n){
    Disk *d=ctx;bounds(d,off,n);d->writes++;memcpy(d->data+off,buf,n);return 0;
}
static int flush_disk(void *ctx){((Disk *)ctx)->flushes++;return 0;}
static IfsFsHostRuntimeV2 host(Disk *d,int ro){
    IfsFsHostRuntimeV2 h={.abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof h,
      .capabilities=ro?IFS_FS_HOST_READ_ONLY:IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
      .volume_bytes=d->size,.logical_sector_bytes=d->sector,.physical_sector_bytes=d->sector,
      .maximum_transfer_bytes=65536,.context=d,.read_at=read_disk,
      .write_at=ro?NULL:write_disk,.flush=ro?NULL:flush_disk,.allocate=mem_alloc,.release=mem_free};
    REQUIRE(ifs_fs_host_v2_valid(&h));return h;
}
static Disk disk(size_t n,uint32_t sector){
    Disk d={.data=calloc(1,n),.size=n,.sector=sector};REQUIRE(d.data);return d;
}
static uint32_t le16(const uint8_t *p){return p[0]|((uint32_t)p[1]<<8);}
static uint32_t le32(const uint8_t *p){return le16(p)|(le16(p+2)<<16);}
typedef struct {uint32_t bytes,cluster,count,fat_len,copies;uint64_t fat,root,data;} Geometry;
static Geometry geometry(Disk *d){
    uint8_t *p=d->data;
    REQUIRE(p[510]==0x55 && p[511]==0xaa);
    uint32_t b=le16(p+11),spc=p[13],reserved=le16(p+14),nf=p[16],roots=le16(p+17);
    uint32_t total=le16(p+19);if(!total)total=le32(p+32);
    uint32_t f=le16(p+22);
    REQUIRE(b==d->sector && spc && !(spc&(spc-1)) && reserved && nf && roots && f);
    uint64_t root=(uint64_t)(reserved+nf*f)*b;
    uint64_t data=root+((roots*32u+b-1u)/b)*b;
    REQUIRE(data<(uint64_t)total*b && (uint64_t)total*b<=d->size);
    uint32_t count=(uint32_t)(((uint64_t)total*b-data)/(b*spc));
    REQUIRE(width==12?count<4085:count>=4085 && count<65525);
    REQUIRE((uint64_t)(count+2)*width<=(uint64_t)f*b*8);
    return (Geometry){b,b*spc,count,f*b,nf,(uint64_t)reserved*b,root,data};
}
static uint32_t fat_entry(Disk *d,Geometry g,uint32_t c){
    REQUIRE(c<g.count+2);const uint8_t *p=d->data+g.fat;
    if(width==16)return le16(p+2*c);
    uint32_t n=le16(p+c+c/2);return c&1?n>>4:n&4095;
}
static uint64_t raw_free(Disk *d,Geometry g){
    uint64_t total=0;for(uint32_t i=2;i<g.count+2;i++)if(!fat_entry(d,g,i))total+=g.cluster;
    return total;
}
static void *mount_disk(IfsFsHostRuntimeV2 *h){
    void *v=NULL;uint32_t variant=0;IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    OK(core->probe(h,&variant));REQUIRE(variant==width);
    OK(core->mount(h,&v,&info));REQUIRE(v && info.variant==width && info.block_bytes);
    return v;
}
static void clean(void *v){
    uint64_t n=UINT64_MAX;OK(vol->check(v,0,&n));REQUIRE(n==0);
}
static void stat_size(void *v,const char *p,uint64_t size){
    char name[1024];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=name,.name_capacity=sizeof name};
    OK(core->stat(v,p,&e));REQUIRE(e.type==IFS_FS_ENTRY_FILE && e.size_bytes==size);
}
static void payload(void *v,const char *p,const uint8_t *expected,size_t n){
    stat_size(v,p,n);uint8_t *buf=malloc(n?n:1);REQUIRE(buf);
    if(n){OK(core->read(v,p,0,buf,(uint32_t)n));REQUIRE(!memcmp(buf,expected,n));}
    free(buf);
}
static void pattern(uint8_t *p,size_t n,unsigned key){
    for(size_t i=0;i<n;i++)p[i]=(uint8_t)((i*73u+(i>>3)*19u+key*31u)&255u);
}
static void audit_allocation(void *v,Disk *d){
    Geometry g=geometry(d);uint64_t pos=0,free_bytes=0;
    for(;;){
        IfsFsAllocationRangeV2 a[7];uint32_t got=0;
        int rc=allocation->map(v,pos,a,7,&got);
        if(rc==IFS_FS_END){REQUIRE(pos==d->size && got==0);break;}
        REQUIRE(rc==IFS_FS_OK && got && got<=7);
        for(uint32_t i=0;i<got;i++){
            REQUIRE(a[i].physical_offset==pos && a[i].length && a[i].length<=d->size-pos);
            REQUIRE(!a[i].reserved && a[i].state>=IFS_FS_SPACE_FREE && a[i].state<=IFS_FS_SPACE_RESERVED);
            if(a[i].state==IFS_FS_SPACE_FREE)free_bytes+=a[i].length;
            pos+=a[i].length;
        }
    }
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};OK(vol->query(v,&info));
    REQUIRE(free_bytes==raw_free(d,g) && info.free_bytes==free_bytes);
}
static void extents(void *v,Disk *d,const char *path,const uint8_t *expected,size_t size){
    uint64_t cursor=0,logical=0;
    while(logical<size){
        IfsFsExtentV2 page[2];uint32_t got=0;
        OK(defrag->map(v,path,cursor,page,2,&got));REQUIRE(got && got<=2);
        for(uint32_t i=0;i<got;i++){
            IfsFsExtentV2 e=page[i];
            REQUIRE(!e.flags && !e.reserved && e.logical_offset==logical && e.length);
            REQUIRE(e.physical_offset<=d->size && e.length<=d->size-e.physical_offset);
            size_t n=(size_t)(size-logical<e.length?size-logical:e.length);
            REQUIRE(!memcmp(d->data+e.physical_offset,expected+logical,n));logical+=n;
            REQUIRE(logical<size || i+1==got);
        }cursor+=got;
    }
}
static void require_abi(void *lib){
    IfsFsModuleApiEntryV2 entry=(IfsFsModuleApiEntryV2)dlsym(lib,IFS_FS_COMMON_EXPORT_V2);
    REQUIRE(entry);api=entry();REQUIRE(ifs_fs_api_v2_valid(api,width==12?"fat12":"fat16"));
    REQUIRE((api->runtime_profiles&(IFS_FS_PROFILE_HOSTED|IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE))==
      (IFS_FS_PROFILE_HOSTED|IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE));
    REQUIRE(!api->query_group(IFS_FS_GROUP_CORE,1,1) && !api->query_group(99,2,2));
    core=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    vol=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    handles=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_HANDLES);
    meta=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_METADATA);
    defrag=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    allocation=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
    const IfsFsFormatProfileOpsV2 *profile=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_FORMAT_PROFILE);
    REQUIRE(core && vol && handles && meta && defrag && allocation && profile);
    REQUIRE(core->header.capabilities==IFS_FS_CORE_ALL && handles->header.capabilities==IFS_FS_HANDLE_ALL);
    REQUIRE(defrag->header.capabilities==IFS_FS_DEFRAG_ALL);
    REQUIRE(vol->header.capabilities==(IFS_FS_VOLUME_ALL&~IFS_FS_VOLUME_RESIZE));
    REQUIRE(meta->get && meta->set && !meta->symlink && !meta->hardlink);
    REQUIRE(!ifs_fs_group_v2(api,IFS_FS_GROUP_STREAMS) && !ifs_fs_group_v2(api,IFS_FS_GROUP_SNAPSHOTS));
    deleted=ifs_fs_deleted_recovery_v2(api);media=ifs_fs_volume_media_v2(api);
    REQUIRE(deleted && media && media->retire);
    IfsFsFormatProfileV2 p={.structure_bytes=sizeof p};OK(profile->get_default(&p));
    REQUIRE(ifs_fs_format_profile_v2_valid(&p) && p.format_variant==width && p.probe_variant==width);
}
static void lifecycle(uint32_t sector,size_t size){
    Disk d=disk(size,sector);IfsFsHostRuntimeV2 h=host(&d,0);
    uint32_t variant=0;REQUIRE(core->probe(&h,&variant)!=IFS_FS_OK && !d.writes);
    REQUIRE(vol->format(&h,width==12?16:12,"WRONG",0)!=IFS_FS_OK && !d.writes);
    OK(vol->format(&h,width,"QA",0));REQUIRE(d.writes && d.flushes);
    Geometry g=geometry(&d);void *v=mount_disk(&h);clean(v);
    OK(core->create(v,"/Work",IFS_FS_ENTRY_DIRECTORY));
    const char *name="/Work/Long mixed name.bin",*renamed="/Work/Final payload.bin";
    uint8_t data[8193];pattern(data,sizeof data,1);
    OK(core->create(v,name,IFS_FS_ENTRY_FILE));
    REQUIRE(core->create(v,name,IFS_FS_ENTRY_FILE)!=IFS_FS_OK);
    OK(core->write(v,name,0,data,4097));payload(v,name,data,4097);
    void *file=NULL;uint32_t done=0;
    OK(handles->open(v,name,IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE,&file));
    OK(handles->pwrite(v,file,4097,data+4097,sizeof data-4097,&done));REQUIRE(done==sizeof data-4097);
    uint8_t readback[513];OK(handles->pread(v,file,511,readback,sizeof readback,&done));
    REQUIRE(done==sizeof readback && !memcmp(readback,data+511,sizeof readback));
    OK(handles->resize(v,file,6001));OK(handles->sync(v,file,0));OK(handles->close(v,file));
    OK(core->rename(v,name,renamed));payload(v,renamed,data,6001);
    OK(core->truncate(v,renamed,7003));memset(data+6001,0,1002);payload(v,renamed,data,7003);
    void *cursor=NULL;OK(handles->open_dir(v,"/Work",&cursor));unsigned count=0;
    for(;;){
        char filename[1024];IfsFsEntryV2 e={.structure_bytes=sizeof e,.name=filename,.name_capacity=sizeof filename};
        int rc=handles->next_dir(v,cursor,&e);if(rc==IFS_FS_END)break;
        REQUIRE(rc==IFS_FS_OK && ++count<10);
        if(!strcmp(filename,"Final payload.bin"))REQUIRE(e.size_bytes==7003);
    }
    REQUIRE(count>=1);OK(handles->close_dir(v,cursor));
    IfsFsMetadataV2 m={.structure_bytes=sizeof m,.mask=IFS_FS_METADATA_MODIFIED,
      .modified_ns=INT64_C(1704067200000000000)};
    OK(meta->set(v,renamed,&m));m=(IfsFsMetadataV2){.structure_bytes=sizeof m};
    OK(meta->get(v,renamed,&m));REQUIRE((m.mask&IFS_FS_METADATA_MODIFIED) && m.modified_ns==INT64_C(1704067200000000000));
    OK(vol->set_label(v,"QATEST"));char label[64];uint32_t bytes=0;
    OK(vol->label(v,label,sizeof label,&bytes));REQUIRE(!strcmp(label,"QATEST"));
    OK(vol->sync(v));extents(v,&d,renamed,data,7003);audit_allocation(v,&d);clean(v);
    OK(core->unmount(v));
    for(uint32_t i=1;i<g.copies;i++)REQUIRE(!memcmp(d.data+g.fat,d.data+g.fat+i*g.fat_len,g.fat_len));
    uint64_t writes=d.writes;IfsFsHostRuntimeV2 ro=host(&d,1);v=mount_disk(&ro);
    payload(v,renamed,data,7003);REQUIRE(core->create(v,"/NO.BIN",IFS_FS_ENTRY_FILE)!=IFS_FS_OK);
    REQUIRE(core->write(v,renamed,0,data,1)!=IFS_FS_OK);clean(v);OK(core->unmount(v));REQUIRE(d.writes==writes);
    v=mount_disk(&h);OK(core->remove(v,renamed));OK(core->remove(v,"/Work"));clean(v);
    OK(core->unmount(v));free(d.data);
}
static void model(void){
    Disk d=disk(width==12?1474560u:16777216u,512);IfsFsHostRuntimeV2 h=host(&d,0);
    OK(vol->format(&h,width,"MODEL",0));void *v=mount_disk(&h);
    enum {FILES=12,MAX=8192};uint8_t expected[FILES][MAX],buf[MAX];
    uint32_t length[FILES]={0};int live[FILES]={0};uint32_t rng=0x9f34aa21;
    for(unsigned i=0;i<360;i++){
        rng=rng*1664525u+1013904223u;unsigned f=(rng>>16)%FILES,op=(rng>>24)%4;
        char path[32];snprintf(path,sizeof path,"/F%02u.BIN",f);
        if(!live[f]){OK(core->create(v,path,IFS_FS_ENTRY_FILE));live[f]=1;length[f]=0;}
        else if(op==0){
            uint32_t at=(rng>>4)%(length[f]+1),n=1+(rng%1024);if(at+n>MAX)n=MAX-at;
            pattern(buf,n,i);if(n){OK(core->write(v,path,at,buf,n));memcpy(expected[f]+at,buf,n);if(at+n>length[f])length[f]=at+n;}
        }else if(op==1){uint32_t n=rng%MAX;OK(core->truncate(v,path,n));
            if(n>length[f])memset(expected[f]+length[f],0,n-length[f]);
            length[f]=n;
        }else if(op==2){OK(core->remove(v,path));live[f]=0;}
        else payload(v,path,expected[f],length[f]);
        if(i%30==29){
            OK(vol->sync(v));clean(v);audit_allocation(v,&d);OK(core->unmount(v));v=mount_disk(&h);
            for(unsigned j=0;j<FILES;j++)if(live[j]){snprintf(path,sizeof path,"/F%02u.BIN",j);payload(v,path,expected[j],length[j]);}
        }
    }
    clean(v);OK(core->unmount(v));free(d.data);
}
static void recovery(void){
    Disk d=disk(width==12?1474560u:16777216u,512);IfsFsHostRuntimeV2 h=host(&d,0);
    OK(vol->format(&h,width,"RECOVERY",0));void *v=mount_disk(&h);
    uint8_t content[37];pattern(content,sizeof content,5);
    OK(core->create(v,"/LOST.BIN",IFS_FS_ENTRY_FILE));OK(core->write(v,"/LOST.BIN",0,content,sizeof content));
    OK(core->remove(v,"/LOST.BIN"));
    IfsFsDeletedEntryV2 e={.structure_bytes=sizeof e};OK(deleted->next(v,"/",0,&e));
    REQUIRE(e.size_bytes==sizeof content && (e.flags&IFS_FS_DELETED_CONTIGUOUS_POSSIBLE));
    uint64_t restored=0;OK(deleted->restore(v,"/",e.cookie,e.fingerprint,"FOUND.BIN",IFS_FS_DELETED_ASSUME_CONTIGUOUS,&restored));
    REQUIRE(restored==sizeof content);payload(v,"/FOUND.BIN",content,sizeof content);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};OK(vol->query(v,&info));
    uint64_t before=info.free_bytes;
    REQUIRE(core->truncate(v,"/FOUND.BIN",before+sizeof content+2*info.block_bytes)!=IFS_FS_OK);
    payload(v,"/FOUND.BIN",content,sizeof content);
    OK(vol->query(v,&info));REQUIRE(info.free_bytes==before);
    clean(v);OK(core->unmount(v));free(d.data);
}
static void multivolume(void){
    size_t n=width==12?1474560u:16777216u;Disk a=disk(n,512),b=disk(n,512);
    IfsFsHostRuntimeV2 ha=host(&a,0),hb=host(&b,0);
    OK(vol->format(&ha,width,"A",0));OK(vol->format(&hb,width,"B",0));
    void *va=mount_disk(&ha),*vb=mount_disk(&hb);REQUIRE(va!=vb);
    void *f=NULL,*g=NULL;uint32_t done;
    OK(handles->open(va,"/SAME.BIN",IFS_FS_OPEN_WRITE|IFS_FS_OPEN_READ|IFS_FS_OPEN_CREATE,&f));
    OK(handles->open(vb,"/SAME.BIN",IFS_FS_OPEN_WRITE|IFS_FS_OPEN_READ|IFS_FS_OPEN_CREATE,&g));
    OK(handles->pwrite(va,f,0,"abc",3,&done));REQUIRE(done==3);
    OK(handles->pwrite(vb,g,0,"xyz",3,&done));REQUIRE(done==3);
    char buf[3];REQUIRE(handles->pread(va,g,0,buf,3,&done)!=IFS_FS_OK);
    OK(handles->pread(va,f,0,buf,3,&done));REQUIRE(done==3&&!memcmp(buf,"abc",3));
    OK(handles->pread(vb,g,0,buf,3,&done));REQUIRE(done==3&&!memcmp(buf,"xyz",3));
    OK(handles->close(va,f));OK(handles->close(vb,g));OK(core->unmount(va));OK(core->unmount(vb));
    free(a.data);free(b.data);
}

static int discard_disk(void *ctx,uint64_t at,uint64_t length){
    Disk *d=ctx;REQUIRE(length && at%d->sector==0 && length%d->sector==0 && at<=d->size && length<=d->size-at);
    memset(d->data+at,0,(size_t)length);d->writes++;return 0;
}
static void maintenance(void){
    for(unsigned policy=0;policy<=10;policy+=10){
        Disk d=disk(width==12?1474560u:16777216u,512);IfsFsHostRuntimeV2 h=host(&d,0);
        h.capabilities|=IFS_FS_HOST_DISCARD;h.discard=discard_disk;
        OK(vol->format(&h,width,"MAINT",0));Geometry g=geometry(&d);
        void *v=mount_disk(&h);uint8_t *target=malloc(g.cluster*3u),*blocker=malloc(g.cluster);
        REQUIRE(target && blocker);pattern(target,g.cluster*3u,3);pattern(blocker,g.cluster,9);
        OK(core->create(v,"/TARGET.BIN",IFS_FS_ENTRY_FILE));
        OK(core->write(v,"/TARGET.BIN",0,target,g.cluster));
        OK(core->create(v,"/BLOCK.BIN",IFS_FS_ENTRY_FILE));
        OK(core->write(v,"/BLOCK.BIN",0,blocker,g.cluster));
        OK(core->write(v,"/TARGET.BIN",g.cluster,target+g.cluster,g.cluster*2u));
        OK(vol->sync(v));IfsFsExtentV2 e[8];uint32_t n=0;
        OK(defrag->map(v,"/TARGET.BIN",0,e,8,&n));REQUIRE(n>=2);
        uint64_t errors=1;OK(vol->scrub(v,0,&errors));REQUIRE(!errors);
        uint64_t at=e[0].physical_offset;
        uint64_t writes=d.writes;REQUIRE(vol->trim(v,at,g.cluster)!=IFS_FS_OK && d.writes==writes);
        void *plan=NULL;OK(defrag->plan(v,"/",policy,&plan));REQUIRE(plan);
        uint64_t moved=0;OK(defrag->execute(v,plan,&moved));REQUIRE(moved>0);
        OK(defrag->verify(v,plan));defrag->release_plan(v,plan);
        OK(defrag->map(v,"/TARGET.BIN",0,e,8,&n));REQUIRE(n==1);
        payload(v,"/TARGET.BIN",target,g.cluster*3u);payload(v,"/BLOCK.BIN",blocker,g.cluster);
        OK(vol->sync(v));clean(v);audit_allocation(v,&d);
        uint32_t free_cluster=2;while(free_cluster<g.count+2 && fat_entry(&d,g,free_cluster))free_cluster++;
        REQUIRE(free_cluster<g.count+2);
        uint64_t free_at=g.data+(uint64_t)(free_cluster-2)*g.cluster;
        OK(vol->trim(v,free_at,g.cluster));OK(core->unmount(v));
        IfsFsMediaTargetV2 m={.host=&h,.variant=width};
        OK(media->retire(&m,free_at,g.cluster));
        REQUIRE(fat_entry(&d,g,free_cluster)==(width==12?0xff7u:0xfff7u));
        v=mount_disk(&h);payload(v,"/TARGET.BIN",target,g.cluster*3u);
        payload(v,"/BLOCK.BIN",blocker,g.cluster);clean(v);audit_allocation(v,&d);
        uint64_t repaired=99;OK(defrag->recover(v,0,&repaired));REQUIRE(!repaired);
        OK(core->unmount(v));free(target);free(blocker);free(d.data);
    }
}
static void fault_probe(void){
    Disk d=disk(width==12?1474560u:16777216u,512);IfsFsHostRuntimeV2 h=host(&d,0);
    OK(vol->format(&h,width,"FAULT",0));uint64_t before=d.writes;uint32_t variant=0;
    d.fail_read=1;REQUIRE(core->probe(&h,&variant)!=IFS_FS_OK);
    REQUIRE(d.writes==before);d.fail_read=0;
    void *v=mount_disk(&h);clean(v);OK(core->unmount(v));free(d.data);
}


/* The FAT classification is based on the number of data clusters, not the
 * BPB's advisory string. Manufacture the media directly, without either
 * provider's formatter, including the highest valid cluster numbers. */
static void put16(uint8_t *p,uint32_t x){p[0]=(uint8_t)x;p[1]=(uint8_t)(x>>8);}
static void put32(uint8_t *p,uint32_t x){put16(p,x);put16(p+2,x>>16);}
static void set_entry(Disk *d,Geometry g,uint32_t c,uint32_t value){
    for(uint32_t i=0;i<g.copies;i++){
        uint8_t *p=d->data+g.fat+i*g.fat_len;
        if(width==16)put16(p+2*c,value);
        else{
            p+=c+c/2;uint32_t old=le16(p);
            put16(p,c&1?(old&15u)|(value<<4):(old&0xf000u)|value);
        }
    }
}
static Disk boundary_disk(unsigned clusters){
    unsigned fats=(unsigned)(((uint64_t)(clusters+2)*width+4095)/4096);
    unsigned sectors=1+2*fats+4+clusters;
    Disk d=disk((size_t)sectors*512u,512);uint8_t *b=d.data;
    b[0]=0xeb;b[1]=0x3c;b[2]=0x90;memcpy(b+3,"QAORACLE",8);
    put16(b+11,512);b[13]=1;put16(b+14,1);b[16]=2;put16(b+17,64);
    if(sectors<65536)put16(b+19,sectors);else put32(b+32,sectors);
    b[21]=0xf8;put16(b+22,fats);put16(b+24,32);put16(b+26,64);
    b[38]=0x29;put32(b+39,12345);memcpy(b+43,"NO NAME    ",11);
    memcpy(b+54,width==12?"FAT12   ":"FAT16   ",8);b[510]=0x55;b[511]=0xaa;
    for(unsigned i=0;i<2;i++){
        uint8_t *p=b+(1+i*fats)*512u;p[0]=0xf8;p[1]=0xff;p[2]=0xff;if(width==16)p[3]=0xff;
    }
    Geometry g=geometry(&d);
    set_entry(&d,g,2,clusters+1);set_entry(&d,g,clusters+1,width==12?0xfffu:0xffffu);
    uint8_t *entry=b+g.root;memcpy(entry,"HIGH    BIN",11);entry[11]=0x20;
    put16(entry+26,2);put32(entry+28,1024);
    memset(b+g.data,0x67,512);memset(b+g.data+(uint64_t)(clusters-1)*512,0x9a,512);
    return d;
}
static void boundary(void){
    unsigned counts[2]={width==12?4083u:4085u,width==12?4084u:65524u};
    for(unsigned i=0;i<2;i++){
        Disk d=boundary_disk(counts[i]);IfsFsHostRuntimeV2 h=host(&d,1);
        void *v=mount_disk(&h);uint8_t expected[1024];
        memset(expected,0x67,512);memset(expected+512,0x9a,512);
        payload(v,"/HIGH.BIN",expected,sizeof expected);clean(v);audit_allocation(v,&d);
        OK(core->unmount(v));REQUIRE(!d.writes);free(d.data);
    }
}
static void historic(void){
    if(width!=12)return;
    const unsigned layouts[][4]={{320,64,1,0xfe},{360,64,2,0xfc},{640,112,1,0xff},{720,112,2,0xfd}};
    for(unsigned i=0;i<4;i++){
        unsigned sectors=layouts[i][0],roots=layouts[i][1],fat=layouts[i][2],descriptor=layouts[i][3];
        Disk d=disk((size_t)sectors*512u,512);
        d.data[0]=0xeb;d.data[1]=0x3c;d.data[2]=0x90;d.data[97]=0x51;
        for(unsigned k=0;k<2;k++){uint8_t *p=d.data+(1+k*fat)*512;p[0]=(uint8_t)descriptor;p[1]=p[2]=p[3]=0xff;p[4]=0x0f;}
        uint8_t *root=d.data+(1+2*fat)*512;
        memcpy(root,"VINTAGE BIN",11);root[11]=0x20;put16(root+26,2);put32(root+28,5);
        memcpy(root+roots*32,"DOS1!",5);
        uint8_t bootstrap[512];memcpy(bootstrap,d.data,512);
        IfsFsHostRuntimeV2 h=host(&d,1);void *v=mount_disk(&h);
        payload(v,"/VINTAGE.BIN",(const uint8_t *)"DOS1!",5);
        OK(core->unmount(v));REQUIRE(!d.writes);
        d.data[512]=0;h=host(&d,0);v=mount_disk(&h);
        uint64_t n=0;OK(vol->check(v,0,&n));REQUIRE(n>0);OK(vol->repair(v,0,&n));REQUIRE(n>0);
        OK(core->unmount(v));h=host(&d,1);v=mount_disk(&h);
        payload(v,"/VINTAGE.BIN",(const uint8_t *)"DOS1!",5);clean(v);OK(core->unmount(v));
        REQUIRE(!memcmp(bootstrap,d.data,512));
        d.data[512]=0;d.data[(1+fat)*512]=0;
        uint32_t variant=0;REQUIRE(core->probe(&h,&variant)!=IFS_FS_OK);free(d.data);
    }
}

static Disk load_image(const char *path){
    FILE *f=fopen(path,"rb");REQUIRE(f);REQUIRE(!fseek(f,0,SEEK_END));long size=ftell(f);
    REQUIRE(size>0 && !fseek(f,0,SEEK_SET));Disk d=disk((size_t)size,512);
    REQUIRE(fread(d.data,1,d.size,f)==d.size && !fclose(f));return d;
}
static void save_image(Disk *d,const char *path){
    FILE *f=fopen(path,"wb");REQUIRE(f);REQUIRE(fwrite(d->data,1,d->size,f)==d->size && !fclose(f));
}
static void exchange(const char *mode,const char *path){
    Disk d=!strcmp(mode,"produce")?disk(width==12?1474560u:16777216u,512):load_image(path);
    IfsFsHostRuntimeV2 h=host(&d,0);
    if(!strcmp(mode,"produce"))OK(vol->format(&h,width,"NATIVE",0));
    void *v=mount_disk(&h);
    if(!strcmp(mode,"repair")||!strcmp(mode,"recheck")){
        int damaged=!strcmp(mode,"repair");
        uint64_t errors=0,repairs=0,writes=d.writes;
        OK(vol->check(v,0,&errors));REQUIRE(d.writes==writes);
        REQUIRE(damaged?errors>0:errors==0);
        OK(vol->repair(v,0,&repairs));REQUIRE(damaged?repairs>0:repairs==0);OK(core->unmount(v));
        v=mount_disk(&h);clean(v);OK(core->unmount(v));save_image(&d,path);free(d.data);return;
    }
    uint8_t data[4099];pattern(data,sizeof data,7);
    if(!strcmp(mode,"consume"))payload(v,"/Foreign long name.bin",data,sizeof data);
    OK(core->create(v,"/Native long name.bin",IFS_FS_ENTRY_FILE));
    OK(core->write(v,"/Native long name.bin",0,data,sizeof data));payload(v,"/Native long name.bin",data,sizeof data);
    OK(vol->sync(v));clean(v);OK(core->unmount(v));save_image(&d,path);free(d.data);
}
int main(int argc,char **argv){
    REQUIRE(argc==3||argc==5);width=(unsigned)strtoul(argv[2],NULL,10);REQUIRE(width==12||width==16);
    void *lib=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);if(!lib){fprintf(stderr,"%s\n",dlerror());return 1;}
    require_abi(lib);
    if(argc==5){REQUIRE(!strcmp(argv[3],"produce")||!strcmp(argv[3],"consume")||!strcmp(argv[3],"repair")||!strcmp(argv[3],"recheck"));exchange(argv[3],argv[4]);}
    else{
        lifecycle(512,width==12?1474560u:16777216u);
        lifecycle(4096,width==12?8388608u:67108864u);
        model();recovery();multivolume();maintenance();fault_probe();boundary();historic();
    }
    REQUIRE(!dlclose(lib));printf("FAT%u independent qualification PASS\n",width);return 0;
}

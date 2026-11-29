/* SPDX-License-Identifier: GPL-3.0-or-later
 * Black-box Common ABI integration on an existing disposable file image.
 * Tests the production filesystem shared object, never a test-only engine.
 */
#define _POSIX_C_SOURCE 200809L
#include "infiltratr/filesystem_module_v2.h"
#include "infiltratr/filesystem_media_v2.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { int fd; uint64_t bytes; uint32_t sector; unsigned reads,writes,flushes,fail_flush; int fail_reads; unsigned failed_reads; int fail_write; uint64_t fail_write_at; unsigned failed_writes; unsigned discards; uint64_t discarded_at,discarded_bytes; } Disk;
static int bounds(const Disk *d,uint64_t at,uint32_t n)
{ return d->sector && !(at%d->sector) && !(n%d->sector) &&
         at<=d->bytes && n<=d->bytes-at; }
static const IfsFsCoreOpsV2 *unmount_during_read;
static void *active_volume;
static int observed_unmount;
static int rd(void *u,uint64_t at,void *p,uint32_t n)
{
    if (unmount_during_read) {
        const IfsFsCoreOpsV2 *ops=unmount_during_read;
        unmount_during_read=NULL;
        observed_unmount=ops->unmount(active_volume);
        if (observed_unmount!=IFS_FS_BUSY) return -1;
    }
    Disk *d=u;
    ++d->reads;
    if (d->fail_reads) { ++d->failed_reads; return -1; }
    return bounds(d,at,n) &&
        pread(d->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int wr(void *u,uint64_t at,const void *p,uint32_t n)
{
    Disk *d=u;
    if(d->fail_write && at<=d->fail_write_at && d->fail_write_at-at<n){
        ++d->failed_writes;return -1;
    }
    if(!bounds(d,at,n) ||
       pwrite(d->fd,p,n,(off_t)at)!=(ssize_t)n)return -1;
    ++d->writes;
    return 0;
}
static int record_discard(void *u,uint64_t at,uint64_t bytes)
{
    Disk *d=u;
    if(!bytes || at>d->bytes || bytes>d->bytes-at ||
       at%d->sector || bytes%d->sector)return -1;
    ++d->discards;d->discarded_at=at;d->discarded_bytes=bytes;
    return 0;
}
static int flush(void *u) {
    Disk *d=u;
    if(++d->flushes==d->fail_flush)return -1;
    return fsync(d->fd)==0?0:-1;
}
static int fail(const char *message)
{ fprintf(stderr,"FAT12-COMMON-FAIL: %s\n",message);return 1; }
static void *allocate_at(void *ctx,size_t n) {(void)ctx;return malloc(n);}
static void release_at(void *ctx,void *p) {(void)ctx;free(p);}

/* Inspect the short directory entry directly, independently of FatFs. */
static uint64_t fixture_clock(void *ctx)
{ (void)ctx; return UINT64_C(1709212456000000000); }
static uint32_t read16(const unsigned char *p)
{ return (uint32_t)p[0]|((uint32_t)p[1]<<8); }
static uint32_t read32(const unsigned char *p)
{ return read16(p)|(read16(p+2)<<16); }
static int check_clock_entry(Disk *disk)
{
    unsigned char boot[512], root[4096];
    if (pread(disk->fd,boot,sizeof boot,0)!=(ssize_t)sizeof boot) return -1;
    uint32_t sector=read16(boot+11), reserved=read16(boot+14), fats=boot[16];
    uint32_t fat_sectors=read16(boot+22);
    if (!fat_sectors) fat_sectors=read32(boot+36);
    if (sector<512u || sector>sizeof root || !fat_sectors) return -1;
    uint64_t root_sector=(uint64_t)reserved+(uint64_t)fats*fat_sectors;
    if (!read16(boot+17)) {
        uint32_t cluster=read32(boot+44);
        if (cluster<2u || !boot[13]) return -1;
        root_sector+=(uint64_t)(cluster-2u)*boot[13];
    }
    if (pread(disk->fd,root,sector,(off_t)(root_sector*sector))!=(ssize_t)sector) return -1;
    for (uint32_t i=0;i+32u<=sector;i+=32u) {
        if (!root[i]) break;
        if (!memcmp(root+i,"CLOCK   TXT",11u)) {
            const uint32_t date=((2024u-1980u)<<9)|(2u<<5)|29u;
            const uint32_t time=(13u<<11)|(14u<<5)|8u;
            return read16(root+i+24u)==date && read16(root+i+22u)==time?0:-1;
        }
    }
    return -1;
}

/* A production-module test: each file is allocated in alternating writes.
 * Verify bytes independently of the planner and read the actual FAT entries
 * for Growth's trailing reservation. Finally interrupt a real checkpoint
 * after its commit is durable and require a fresh V2 mount to replay it. */
static int relocation_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io,
                                 Disk *disk)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    const IfsFsDefragOpsV2 *defrag=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    const char *paths[2];
    uint8_t *payload=NULL,*actual=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    void *session=NULL,*plan=NULL;
    int rc=1;
#define RELOC_CHECK(x) do{if(!(x)){fprintf(stderr,"FAT12 relocation line %d: %s\n",__LINE__,#x);goto cleanup;}}while(0)
    for(unsigned pass=0u;pass<5u;++pass){
        RELOC_CHECK(vol->format(io,12u,NULL,0u)==IFS_FS_OK);
        uint8_t foreign_boot[512];
        RELOC_CHECK(pread(disk->fd,foreign_boot,512u,0)==512);
        const int journaled=!memcmp(foreign_boot+3,"IFSJFAT1",8u);
        if(pass>=3u && journaled){
            /* An ordinary FAT volume may reserve more than one sector.
             * Remove the private OEM marker and erase the journal area.
             * The provider must not recreate either during relocation. */
            uint8_t blank[512]={0};
            RELOC_CHECK(pread(disk->fd,foreign_boot,512u,0)==512);
            memcpy(foreign_boot+3,"MSDOS5.0",8u);
            RELOC_CHECK(pwrite(disk->fd,foreign_boot,512u,0)==512);
            for(unsigned n=1;n<64u;++n)
                RELOC_CHECK(pwrite(disk->fd,blank,512u,(off_t)n*512u)==512);
            RELOC_CHECK(fsync(disk->fd)==0);
        }
        RELOC_CHECK(fs->mount(io,&session,&info)==IFS_FS_OK);
        const uint32_t unit=info.block_bytes;
        if(pass){
            RELOC_CHECK(fs->create(session,"/NEST",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
            RELOC_CHECK(fs->create(session,"/NEST/DEEP",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
            paths[0]="/NEST/DEEP/RELOC-A.BIN";
            paths[1]="/NEST/DEEP/RELOC-B.BIN";
        }else{
            paths[0]="/RELOC-A.BIN";paths[1]="/RELOC-B.BIN";
        }
        if(!payload)payload=malloc((size_t)unit*3u);
        if(!actual)actual=malloc(unit);
        RELOC_CHECK(payload && actual && unit>=512u && unit<=65536u);
        for(unsigned f=0u;f<2u;++f)
            RELOC_CHECK(fs->create(session,paths[f],IFS_FS_ENTRY_FILE)==IFS_FS_OK);
        for(unsigned j=0u;j<3u;++j)
            for(unsigned f=0u;f<2u;++f){
                for(uint32_t k=0u;k<unit;++k)
                    payload[(size_t)j*unit+k]=(uint8_t)(k*13u+j*47u+f*83u);
                RELOC_CHECK(fs->write(session,paths[f],(uint64_t)j*unit,
                    payload+(size_t)j*unit,unit)==IFS_FS_OK);
            }
        IfsFsExtentV2 ext[8];uint32_t n=0u;
        for(unsigned f=0u;f<2u;++f)
            RELOC_CHECK(defrag->map(session,paths[f],0u,ext,8u,&n)==IFS_FS_OK && n>1u);
        RELOC_CHECK(fs->unmount(session)==IFS_FS_OK);session=NULL;
        IfsFsHostRuntimeV2 ro=*io;
        ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
        RELOC_CHECK(fs->mount(&ro,&session,&info)==IFS_FS_OK);
        const unsigned writes=disk->writes;
        RELOC_CHECK(defrag->plan(session,"/",pass?10u:0u,&plan)==IFS_FS_OK && plan);
        uint64_t moved=UINT64_MAX;
        RELOC_CHECK(defrag->execute(session,plan,&moved)==IFS_FS_ACCESS && !moved);
        RELOC_CHECK(disk->writes==writes);
        defrag->release_plan(session,plan);plan=NULL;
        RELOC_CHECK(fs->unmount(session)==IFS_FS_OK);session=NULL;
        RELOC_CHECK(fs->mount(io,&session,&info)==IFS_FS_OK);
        RELOC_CHECK(defrag->plan(session,"/",pass?10u:0u,&plan)==IFS_FS_OK && plan);
        if(pass==2u && journaled){
            disk->fail_flush=disk->flushes+5u;
            RELOC_CHECK(defrag->execute(session,plan,&moved)!=IFS_FS_OK);
            disk->fail_flush=0u;
            defrag->release_plan(session,plan);plan=NULL;
            RELOC_CHECK(fs->unmount(session)==IFS_FS_IO_ERROR);session=NULL;
            uint32_t variant=0u;
            RELOC_CHECK(fs->probe(&ro,&variant)==IFS_FS_OK && variant==12u);
            RELOC_CHECK(fs->mount(&ro,&session,&info)!=IFS_FS_OK && !session);
            RELOC_CHECK(fs->mount(io,&session,&info)==IFS_FS_OK);
            uint64_t repaired=UINT64_MAX;
            RELOC_CHECK(defrag->recover(session,0u,&repaired)==IFS_FS_OK && repaired==1u);
            RELOC_CHECK(defrag->recover(session,0u,&repaired)==IFS_FS_OK && !repaired);
            /* A second fresh plan completes relocation from the recovered
             * consistent, potentially still fragmented filesystem. */
            RELOC_CHECK(defrag->plan(session,"/",10u,&plan)==IFS_FS_OK && plan);
        }
        if(pass==4u){
            disk->fail_flush=disk->flushes+2u;
            RELOC_CHECK(defrag->execute(session,plan,&moved)!=IFS_FS_OK);
            disk->fail_flush=0u;
            defrag->release_plan(session,plan);plan=NULL;
            RELOC_CHECK(fs->unmount(session)==IFS_FS_IO_ERROR);session=NULL;
            RELOC_CHECK(fs->mount(io,&session,&info)==IFS_FS_OK);
            uint64_t repaired=UINT64_MAX;
            RELOC_CHECK(defrag->recover(session,0u,&repaired)==IFS_FS_OK && repaired==1u);
            for(unsigned j=0u;j<3u;++j){
                RELOC_CHECK(fs->read(session,"/F0000000.CHK",(uint64_t)j*unit,actual,unit)==IFS_FS_OK);
                for(uint32_t k=0u;k<unit;++k)
                    RELOC_CHECK(actual[k]==(uint8_t)(k*13u+j*47u));
            }
            RELOC_CHECK(defrag->recover(session,0u,&repaired)==IFS_FS_OK && !repaired);
            RELOC_CHECK(defrag->plan(session,"/",10u,&plan)==IFS_FS_OK && plan);
        }
        RELOC_CHECK(defrag->execute(session,plan,&moved)==IFS_FS_OK);
        RELOC_CHECK(defrag->verify(session,plan)==IFS_FS_OK);
        defrag->release_plan(session,plan);plan=NULL;
        RELOC_CHECK(fs->unmount(session)==IFS_FS_OK);session=NULL;
        RELOC_CHECK(fs->mount(&ro,&session,&info)==IFS_FS_OK);
        uint8_t boot[512];
        RELOC_CHECK(pread(disk->fd,boot,sizeof boot,0)==(ssize_t)sizeof boot);
        if(pass>=3u){
            RELOC_CHECK(!memcmp(boot,foreign_boot,512u));
            uint8_t blank[512]={0},sector_data[512];
            for(unsigned n=1;n<read16(foreign_boot+14);++n){
                RELOC_CHECK(pread(disk->fd,sector_data,512u,(off_t)n*512u)==512);
                RELOC_CHECK(!memcmp(sector_data,blank,512u));
            }
        }
        const uint32_t reserved=read16(boot+14),fat_sectors=read16(boot+22),
            data_sector=reserved+boot[16]*fat_sectors+(read16(boot+17)*32u+511u)/512u;
        for(unsigned f=0u;f<2u;++f){
            RELOC_CHECK(defrag->map(session,paths[f],0u,ext,8u,&n)==IFS_FS_OK &&
                n==1u && ext[0].length==(uint64_t)unit*3u);
            if(pass){
                RELOC_CHECK(ext[0].physical_offset>=(uint64_t)data_sector*512u);
                const uint64_t c=(ext[0].physical_offset-(uint64_t)data_sector*512u)/unit+2u+3u;
                uint8_t pair[2];
                RELOC_CHECK(pread(disk->fd,pair,2u,(off_t)((uint64_t)reserved*512u+c+c/2u))==2);
                uint32_t value=read16(pair);
                RELOC_CHECK(!((c&1u)?value>>4:value&0xfffu));
            }
            for(unsigned j=0u;j<3u;++j){
                RELOC_CHECK(fs->read(session,paths[f],(uint64_t)j*unit,actual,unit)==IFS_FS_OK);
                for(uint32_t k=0u;k<unit;++k)
                    RELOC_CHECK(actual[k]==(uint8_t)(k*13u+j*47u+f*83u));
            }
        }
        uint64_t errors=UINT64_MAX;
        RELOC_CHECK(vol->check(session,0u,&errors)==IFS_FS_OK && !errors);
        RELOC_CHECK(fs->unmount(session)==IFS_FS_OK);session=NULL;
    }
    /* Leave an empty, formatted FAT for the pre-existing 4 KiB host tests. */
    RELOC_CHECK(vol->format(io,12u,NULL,0u)==IFS_FS_OK);
    rc=0;
cleanup:
    disk->fail_flush=0u;
    if(plan && session)defrag->release_plan(session,plan);
    if(session)(void)fs->unmount(session);
    free(payload);free(actual);
#undef RELOC_CHECK
    return rc;
}

/* Independently encoded short-only names from foreign FAT media. The
 * provider may not guess the codepage from the boot sector or reinterpret
 * the OEM name as UTF-8. The host option is local to each mount. */
static int codepage_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io,Disk *disk)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    static const uint16_t pages[]={437,720,737,771,775,850,852,855,857,860,861,
        862,863,864,865,866,869,932,936,949,950};
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    IfsFsHostRuntimeV2 selected=*io;void *session=NULL;
    if(vol->format(io,12u,NULL,0u)!=IFS_FS_OK)return 1;
    for(unsigned k=0;k<sizeof pages/sizeof pages[0];++k){
        selected.legacy_codepage=pages[k];
        if(fs->mount(&selected,&session,&info)!=IFS_FS_OK ||
           fs->unmount(session)!=IFS_FS_OK)return 1;
    }
    selected.legacy_codepage=99999u;unsigned writes=disk->writes;
    if(vol->format(&selected,12u,NULL,0u)!=IFS_FS_UNSUPPORTED ||
       fs->mount(&selected,&session,&info)!=IFS_FS_UNSUPPORTED ||
       disk->writes!=writes)return 1;
    const struct {uint16_t cp;uint8_t raw[4];uint32_t length;const char *name;} fixtures[]={
        {850,{0x9d,0,0,0},1,"\xc3\x98.TXT"},
        {932,{0x93,0xfa,0x96,0x7b},4,"\xe6\x97\xa5\xe6\x9c\xac.TXT"}
    };
    for(unsigned k=0;k<sizeof fixtures/sizeof fixtures[0];++k){
        uint8_t boot[512],entry[32]={0};char path[64],name[768];
        selected.legacy_codepage=fixtures[k].cp;
        if(vol->format(&selected,12u,NULL,0u)!=IFS_FS_OK ||
           pread(disk->fd,boot,512u,0)!=512)return 1;
        uint64_t root=(uint64_t)(read16(boot+14)+boot[16]*read16(boot+22))*512u;
        memset(entry,' ',11u);memcpy(entry,fixtures[k].raw,fixtures[k].length);
        memcpy(entry+8u,"TXT",3u);entry[11]=0x20u;
        if(pwrite(disk->fd,entry,sizeof entry,(off_t)root)!=(ssize_t)sizeof entry ||
           fsync(disk->fd)!=0)return 1;
        path[0]='/';strcpy(path+1,fixtures[k].name);
        IfsFsEntryV2 item={.structure_bytes=sizeof(item),.name=name,.name_capacity=sizeof(name)};
        if(fs->mount(&selected,&session,&info)!=IFS_FS_OK ||
           fs->stat(session,path,&item)!=IFS_FS_OK ||
           fs->directory_entry(session,"/",0u,&item)!=IFS_FS_OK ||
           strcmp(item.name,fixtures[k].name) ||
           fs->write(session,path,0u,"x",1u)!=IFS_FS_OK ||
           fs->unmount(session)!=IFS_FS_OK)return 1;
        char value=0;
        if(fs->mount(&selected,&session,&info)!=IFS_FS_OK ||
           fs->read(session,path,0u,&value,1u)!=IFS_FS_OK || value!='x' ||
           fs->unmount(session)!=IFS_FS_OK)return 1;
    }
    return 0;
}

/* Exercise the production indexed interface, including backward seeks,
 * buffer retries, mutation invalidation and the sequential I/O bound. */
static int listing_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io,Disk *disk)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *session=NULL;
    char path[64],name[768],expected[32],tiny[1];
    IfsFsEntryV2 entry={.structure_bytes=sizeof entry,.name=name,.name_capacity=sizeof name};
    if(vol->format(io,12u,NULL,0u)!=IFS_FS_OK || fs->mount(io,&session,&info)!=IFS_FS_OK ||
       fs->create(session,"/LIST",IFS_FS_ENTRY_DIRECTORY)!=IFS_FS_OK)return 1;
    for(unsigned i=0;i<128u;++i){
        snprintf(path,sizeof path,"/LIST/F%03u.TXT",i);
        if(fs->create(session,path,IFS_FS_ENTRY_FILE)!=IFS_FS_OK)return 1;
    }
    unsigned reads=disk->reads;
    for(unsigned i=0;i<128u;++i){
        snprintf(expected,sizeof expected,"F%03u.TXT",i);
        if(fs->directory_entry(session,"/LIST",i,&entry)!=IFS_FS_OK ||
           strcmp(name,expected))return 1;
    }
    if(fs->directory_entry(session,"/LIST",128u,&entry)!=IFS_FS_END ||
       disk->reads-reads>128u)return 1;
    entry.name=tiny;entry.name_capacity=sizeof tiny;
    if(fs->directory_entry(session,"/LIST",5u,&entry)!=IFS_FS_NO_SPACE)return 1;
    entry.name=name;entry.name_capacity=sizeof name;
    if(fs->directory_entry(session,"/LIST",5u,&entry)!=IFS_FS_OK ||
       strcmp(name,"F005.TXT") ||
       fs->remove(session,"/LIST/F005.TXT")!=IFS_FS_OK ||
       fs->directory_entry(session,"/LIST",5u,&entry)!=IFS_FS_OK ||
       strcmp(name,"F006.TXT") ||
       fs->directory_entry(session,"/",0u,&entry)!=IFS_FS_OK ||
       strcmp(name,"LIST") ||
       fs->directory_entry(session,"/LIST",0u,&entry)!=IFS_FS_OK ||
       strcmp(name,"F000.TXT") || fs->unmount(session)!=IFS_FS_OK)return 1;
    return 0;
}

/* Native file/cursor handles must retain the mount generation, honour
 * sharing locks, support partial EOF reads, and prevent raw relocation
 * or namespace mutation until every caller releases its handle. */
static int handles_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    const IfsFsHandlesV2 *ops=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_HANDLES);
    const IfsFsDefragOpsV2 *defrag=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *v=NULL,*w=NULL,*reader=NULL,*other=NULL,*dir=NULL,*plan=NULL;
    uint32_t n=0;char data[8],name[32],tiny[1];
    IfsFsEntryV2 entry={.structure_bytes=sizeof entry,.name=name,.name_capacity=sizeof name};
    if(!ops || vol->format(io,12u,NULL,0u)!=IFS_FS_OK || fs->mount(io,&v,&info)!=IFS_FS_OK ||
       ops->open(v,"/HANDLE.TXT",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE|IFS_FS_OPEN_CREATE|IFS_FS_OPEN_EXCLUSIVE,&w)!=IFS_FS_OK ||
       ops->pwrite(v,w,0u,"abcdef",6u,&n)!=IFS_FS_OK || n!=6u ||
       ops->pread(v,w,4u,data,sizeof data,&n)!=IFS_FS_OK || n!=2u || memcmp(data,"ef",2u) ||
       ops->open(v,"/HANDLE.TXT",IFS_FS_OPEN_READ,&other)!=IFS_FS_BUSY || other ||
       fs->remove(v,"/HANDLE.TXT")!=IFS_FS_BUSY ||
       defrag->plan(v,"/",0u,&plan)!=IFS_FS_BUSY || plan ||
       fs->unmount(v)!=IFS_FS_BUSY ||
       ops->resize(v,w,8u)!=IFS_FS_OK ||
       ops->pread(v,w,6u,data,sizeof data,&n)!=IFS_FS_OK || n!=2u || data[0] || data[1] ||
       ops->sync(v,w,IFS_FS_SYNC_DATA_ONLY)!=IFS_FS_OK ||
       ops->close(v,w)!=IFS_FS_OK || ops->close(v,w)!=IFS_FS_INVALID)return 1;
    /* A zero-byte path write past EOF must be an exact media no-op. */
    IfsFsVolumeInfoV2 before={.structure_bytes=sizeof before},after={.structure_bytes=sizeof after};
    if(vol->query(v,&before)!=IFS_FS_OK ||
       fs->write(v,"/HANDLE.TXT",(uint64_t)info.block_bytes*3u,NULL,0u)!=IFS_FS_OK ||
       fs->stat(v,"/HANDLE.TXT",&entry)!=IFS_FS_OK || entry.size_bytes!=8u ||
       vol->query(v,&after)!=IFS_FS_OK || before.free_bytes!=after.free_bytes)return 1;
    if(ops->open(v,"/HANDLE.TXT",IFS_FS_OPEN_READ,&reader)!=IFS_FS_OK ||
       ops->open(v,"/HANDLE.TXT",IFS_FS_OPEN_READ,&other)!=IFS_FS_OK ||
       ops->pread(v,reader,0u,data,sizeof data,&n)!=IFS_FS_OK || n!=8u ||
       memcmp(data,"abcdef",6u) || data[6] || data[7] ||
       ops->pread(v,reader,8u,data,sizeof data,&n)!=IFS_FS_OK || n ||
       ops->pwrite(v,reader,0u,"x",1u,&n)!=IFS_FS_ACCESS ||
       ops->close(v,reader)!=IFS_FS_OK || ops->close(v,other)!=IFS_FS_OK)return 1;
    if(ops->open_dir(v,"/",&dir)!=IFS_FS_OK)return 1;
    entry.name=tiny;entry.name_capacity=sizeof tiny;
    if(ops->next_dir(v,dir,&entry)!=IFS_FS_NO_SPACE)return 1;
    entry.name=name;entry.name_capacity=sizeof name;
    if(ops->next_dir(v,dir,&entry)!=IFS_FS_OK || strcmp(name,"HANDLE.TXT") ||
       ops->next_dir(v,dir,&entry)!=IFS_FS_END ||
       ops->close_dir(v,dir)!=IFS_FS_OK || fs->unmount(v)!=IFS_FS_OK)return 1;
    IfsFsHostRuntimeV2 ro=*io;ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
    if(fs->mount(&ro,&v,&info)!=IFS_FS_OK ||
       ops->open(v,"/HANDLE.TXT",IFS_FS_OPEN_WRITE,&w)!=IFS_FS_ACCESS ||
       ops->pread(v,reader,0u,data,1u,&n)!=IFS_FS_INVALID ||
       ops->open(v,"/HANDLE.TXT",IFS_FS_OPEN_READ,&reader)!=IFS_FS_OK ||
       ops->pread(v,reader,1u,data,3u,&n)!=IFS_FS_OK || n!=3u || memcmp(data,"bcd",3u) ||
       ops->close(v,reader)!=IFS_FS_OK || fs->unmount(v)!=IFS_FS_OK)return 1;
    return 0;
}

/* Construct isolated free clusters ahead of a long free run. A newly
 * created large file should choose the long run instead of consuming
 * isolated holes. Growth must remain zero-filled even after using a hint. */
static int contiguous_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    const IfsFsDefragOpsV2 *defrag=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *v=NULL;uint8_t *data=NULL;int rc=1;
    if(vol->format(io,12u,NULL,0u)!=IFS_FS_OK || fs->mount(io,&v,&info)!=IFS_FS_OK)goto done;
    const uint32_t unit=info.block_bytes;
    if(!unit || unit>65536u)goto done;
    data=malloc((size_t)unit*3u);if(!data)goto done;
    memset(data,0x65,(size_t)unit*3u);
    const char *paths[]={"/H0.BIN","/B0.BIN","/H1.BIN","/B1.BIN"};
    for(unsigned i=0;i<4u;++i){
        if(fs->create(v,paths[i],IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
           fs->write(v,paths[i],0u,data,unit)!=IFS_FS_OK)goto done;
    }
    if(fs->remove(v,paths[0])!=IFS_FS_OK || fs->remove(v,paths[2])!=IFS_FS_OK ||
       fs->unmount(v)!=IFS_FS_OK)goto done;
    v=NULL;
    if(fs->mount(io,&v,&info)!=IFS_FS_OK ||
       fs->create(v,"/LARGE.BIN",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
       fs->truncate(v,"/LARGE.BIN",(uint64_t)unit*3u)!=IFS_FS_OK)goto done;
    IfsFsExtentV2 ext[8];uint32_t count=0;
    if(defrag->map(v,"/LARGE.BIN",0u,ext,8u,&count)!=IFS_FS_OK || count!=1u ||
       ext[0].length!=(uint64_t)unit*3u ||
       fs->read(v,"/LARGE.BIN",0u,data,unit*3u)!=IFS_FS_OK)goto done;
    for(uint32_t i=0;i<unit*3u;++i)if(data[i])goto done;
    rc=0;
done:
    free(data);
    if(v && fs->unmount(v)!=IFS_FS_OK)rc=1;
    return rc;
}

/* A failed secondary FAT write must not be hidden by the native engine
 * or by a retry in f_close. The failed lease is quarantined until remount. */
static int mirror_io_failure_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io,Disk *disk)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *v=NULL;uint8_t boot[512];int rc=1;
    if(vol->format(io,12u,NULL,0u)!=IFS_FS_OK ||
       pread(disk->fd,boot,512u,0)!=512 || boot[16]<2u ||
       fs->mount(io,&v,&info)!=IFS_FS_OK ||
       fs->create(v,"/FAIL.BIN",IFS_FS_ENTRY_FILE)!=IFS_FS_OK)goto done;
    disk->fail_write_at=(uint64_t)(read16(boot+14)+read16(boot+22))*512u;
    unsigned before=disk->failed_writes;
    disk->fail_write=1;
    int result=fs->write(v,"/FAIL.BIN",0u,"x",1u);
    disk->fail_write=0;
    if(result==IFS_FS_OK || disk->failed_writes==before ||
       fs->create(v,"/AFTER.BIN",IFS_FS_ENTRY_FILE)==IFS_FS_OK)goto done;
    result=fs->unmount(v);v=NULL;
    if(result!=IFS_FS_IO_ERROR)goto done;
    rc=0;
done:
    disk->fail_write=0;
    if(v)(void)fs->unmount(v);
    return rc;
}

/* Corrupt the native FAT directly, not through the provider's writer.
 * Repair must restore a cyclic chain and clamp an impossible size to
 * its actual allocated capacity, without changing its original payload. */
static int chain_repair_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io,Disk *disk)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *v=NULL;uint8_t *payload=NULL,*fat=NULL;int rc=1;
    uint8_t boot[512],entry[32],shared[32];
    if(vol->format(io,12u,NULL,0u)!=IFS_FS_OK || fs->mount(io,&v,&info)!=IFS_FS_OK)goto done;
    uint32_t unit=info.block_bytes;
    if(!unit || unit>65536u)goto done;
    payload=malloc(unit*2u);if(!payload)goto done;
    memset(payload,0x5a,unit*2u);
    if(fs->create(v,"/CYCLE.BIN",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
       fs->write(v,"/CYCLE.BIN",0u,payload,unit*2u)!=IFS_FS_OK ||
       fs->create(v,"/SHARED.BIN",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
       fs->unmount(v)!=IFS_FS_OK)goto done;
    v=NULL;
    if(pread(disk->fd,boot,512u,0)!=512)goto done;
    uint32_t reserved=read16(boot+14),copies=boot[16],width=read16(boot+22)*512u;
    uint64_t root=(uint64_t)reserved*512u+(uint64_t)copies*width;
    if(!width || pread(disk->fd,entry,32u,(off_t)root)!=32 ||
       memcmp(entry,"CYCLE   BIN",11u) ||
       pread(disk->fd,shared,32u,(off_t)(root+32u))!=32 ||
       memcmp(shared,"SHARED  BIN",11u))goto done;
    fat=malloc(width);if(!fat)goto done;
    if(pread(disk->fd,fat,width,(off_t)reserved*512u)!=(ssize_t)width)goto done;
    uint32_t first=read16(entry+26);
    uint32_t at=first+first/2u;
    uint32_t second=(first&1u)?read16(fat+at)>>4:read16(fat+at)&0xfffu;
    at=second+second/2u;
    if(second<2u || second>=0xff0u || at+1u>=width)goto done;
    uint32_t pair=read16(fat+at);
    pair=(second&1u)?(pair&15u)|(first<<4):(pair&0xf000u)|first;
    fat[at]=(uint8_t)pair;fat[at+1u]=(uint8_t)(pair>>8);
    uint32_t bad_size=unit*3u,shared_size=unit*2u;
    for(unsigned k=0;k<4u;++k){
        entry[28u+k]=(uint8_t)(bad_size>>(8u*k));
        shared[28u+k]=(uint8_t)(shared_size>>(8u*k));
    }
    shared[26]=(uint8_t)first;shared[27]=(uint8_t)(first>>8);
    for(uint32_t copy=0;copy<copies;++copy)
        if(pwrite(disk->fd,fat,width,(off_t)((uint64_t)reserved*512u+(uint64_t)copy*width))!=(ssize_t)width)goto done;
    if(pwrite(disk->fd,entry,32u,(off_t)root)!=32 ||
       pwrite(disk->fd,shared,32u,(off_t)(root+32u))!=32 || fsync(disk->fd)!=0 ||
       fs->mount(io,&v,&info)!=IFS_FS_OK)goto done;
    uint64_t errors=0u,repaired=0u;
    if(vol->check(v,0u,&errors)!=IFS_FS_OK || !errors ||
       vol->repair(v,0u,&repaired)!=IFS_FS_OK || repaired<2u ||
       vol->check(v,0u,&errors)!=IFS_FS_OK || errors)goto done;
    char name[64];
    IfsFsEntryV2 info_entry={.structure_bytes=sizeof info_entry,.name=name,.name_capacity=sizeof name};
    if(fs->stat(v,"/CYCLE.BIN",&info_entry)!=IFS_FS_OK || info_entry.size_bytes!=unit*2u ||
       fs->read(v,"/CYCLE.BIN",0u,payload,unit*2u)!=IFS_FS_OK)goto done;
    for(uint32_t i=0;i<unit*2u;++i)if(payload[i]!=0x5au)goto done;
    if(fs->stat(v,"/SHARED.BIN",&info_entry)!=IFS_FS_OK || info_entry.size_bytes!=unit*2u ||
       fs->read(v,"/SHARED.BIN",0u,payload,unit*2u)!=IFS_FS_OK)goto done;
    for(uint32_t i=0;i<unit*2u;++i)if(payload[i]!=0x5au)goto done;
    if(pread(disk->fd,shared,32u,(off_t)(root+32u))!=32 ||
       read16(shared+26)==first)goto done;
    if(fs->write(v,"/SHARED.BIN",0u,"x",1u)!=IFS_FS_OK ||
       fs->read(v,"/CYCLE.BIN",0u,payload,1u)!=IFS_FS_OK || payload[0]!=0x5au ||
       vol->repair(v,0u,&repaired)!=IFS_FS_OK || repaired)goto done;
    rc=0;
done:
    free(fat);free(payload);
    if(v && fs->unmount(v)!=IFS_FS_OK)rc=1;
    return rc;
}

/* Discard must be forwarded only for actual free data clusters.
 * The host callback deliberately records the operation instead of
 * altering the test image, making its exact range independently visible. */
static int trim_regression(const IfsFsModuleApiV2 *api,IfsFsHostRuntimeV2 *io,Disk *disk)
{
    const IfsFsCoreOpsV2 *fs=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    const IfsFsDefragOpsV2 *defrag=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    const IfsFsAllocationOpsV2 *allocation=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
    IfsFsHostRuntimeV2 selected=*io;
    selected.capabilities|=IFS_FS_HOST_DISCARD;selected.discard=record_discard;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};
    void *v=NULL;int rc=1;
    if(!vol->trim || !vol->scrub || vol->format(io,12u,NULL,0u)!=IFS_FS_OK ||
       fs->mount(&selected,&v,&info)!=IFS_FS_OK ||
       fs->create(v,"/USED.BIN",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
       fs->write(v,"/USED.BIN",0u,"x",1u)!=IFS_FS_OK)goto done;
    IfsFsExtentV2 extent[4];uint32_t count=0;
    if(defrag->map(v,"/USED.BIN",0u,extent,4u,&count)!=IFS_FS_OK || count!=1u)goto done;
    IfsFsAllocationRangeV2 ranges[64];uint32_t nr=0;
    if(allocation->map(v,0u,ranges,64u,&nr)!=IFS_FS_OK)goto done;
    uint64_t free_at=UINT64_MAX;
    for(uint32_t i=0;i<nr;++i)if(ranges[i].state==IFS_FS_SPACE_FREE &&
       ranges[i].length>=info.block_bytes){free_at=ranges[i].physical_offset;break;}
    if(free_at==UINT64_MAX)goto done;
    unsigned before=disk->discards;
    if(vol->trim(v,0u,info.block_bytes)!=IFS_FS_INVALID ||
       vol->trim(v,extent[0].physical_offset,info.block_bytes)!=IFS_FS_ACCESS ||
       disk->discards!=before ||
       vol->trim(v,free_at,info.block_bytes)!=IFS_FS_OK ||
       disk->discards!=before+1u || disk->discarded_at!=free_at ||
       disk->discarded_bytes!=info.block_bytes)goto done;
    char value=0;
    if(fs->read(v,"/USED.BIN",0u,&value,1u)!=IFS_FS_OK || value!='x')goto done;
    const IfsFsVolumeMediaOpsV2 *media=ifs_fs_volume_media_v2(api);
    IfsFsMediaTargetV2 target={.host=&selected,.variant=12u};
    uint32_t unit=info.block_bytes;
    if(!media || !(media->media_capabilities&IFS_FS_MEDIA_RETIRE) ||
       media->retire(&target,free_at,unit)!=IFS_FS_BUSY ||
       fs->unmount(v)!=IFS_FS_OK)goto done;
    v=NULL;
    unsigned writes=disk->writes;
    if(media->retire(&target,0u,unit)!=IFS_FS_INVALID ||
       media->retire(&target,extent[0].physical_offset,unit)!=IFS_FS_ACCESS ||
       disk->writes!=writes ||
       media->retire(&target,free_at,unit)!=IFS_FS_OK)goto done;
    writes=disk->writes;
    if(media->retire(&target,free_at,unit)!=IFS_FS_OK || disk->writes!=writes ||
       fs->mount(&selected,&v,&info)!=IFS_FS_OK ||
       vol->trim(v,free_at,unit)!=IFS_FS_ACCESS)goto done;
    nr=0;
    if(allocation->map(v,free_at,ranges,64u,&nr)!=IFS_FS_OK || !nr ||
       ranges[0].physical_offset!=free_at || ranges[0].state!=IFS_FS_SPACE_RESERVED ||
       ranges[0].length<unit || fs->read(v,"/USED.BIN",0u,&value,1u)!=IFS_FS_OK || value!='x')goto done;
    rc=0;
done:
    if(v && fs->unmount(v)!=IFS_FS_OK)rc=1;
    return rc;
}

int main(int argc,char **argv)
{
    const int floppy_only=argc==5 && strcmp(argv[4],"--floppy-only")==0;
    if(argc!=4 && !floppy_only)return fail("usage: module regular-file-image sector-bytes");
    Disk disk={0};
    disk.fd=open(argv[2],O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    struct stat st={0};
    if(disk.fd<0 || fstat(disk.fd,&st)!=0 || !S_ISREG(st.st_mode) ||
       st.st_size<=0)return fail("only an existing regular-file image is permitted");
    disk.bytes=(uint64_t)st.st_size;
    char *end=NULL;
    errno=0;
    unsigned long bps=strtoul(argv[3],&end,10);
    if(errno || !end || *end || bps!=512u)
        return fail("fixture needs 512-byte logical sectors");
    disk.sector=(uint32_t)bps;

    void *library=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    if(!library)return fail(dlerror());
    void *symbol=dlsym(library,IFS_FS_COMMON_EXPORT_V2);
    IfsFsModuleApiEntryV2 resolve=NULL;
    if (sizeof(symbol)!=sizeof(resolve))return fail("function pointer size");
    memcpy(&resolve,&symbol,sizeof(resolve));
    const IfsFsModuleApiV2 *api=resolve?resolve():NULL;
    if(!ifs_fs_api_v2_valid(api,"fat12"))
        return fail("canonical Common V2 descriptor invalid");
    const IfsFsCoreOpsV2 *fs =
        (const IfsFsCoreOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol =
        (const IfsFsVolumeOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    if(!fs || !vol || !fs->probe || !fs->mount || !fs->unmount ||
       !fs->read || !fs->write || !fs->create || !fs->remove ||
       !fs->rename || !fs->truncate || !fs->directory_entry ||
       !fs->stat || !vol->format || !vol->check || !vol->query)
        return fail("canonical V2 operations missing");

    IfsFsHostRuntimeV2 io={0};
    io.abi_version=IFS_FS_HOST_ABI_V2;
    io.structure_bytes=sizeof io;
    io.capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE;
    io.context=&disk;
    io.volume_bytes=disk.bytes;
    io.logical_sector_bytes=(uint32_t)bps;
    io.physical_sector_bytes=(uint32_t)bps;
    io.maximum_transfer_bytes=65536u;
    io.read_at=rd;
    io.write_at=wr;
    io.flush=flush;
    io.allocate=allocate_at;
    io.release=release_at;
    if(floppy_only){
        static const struct {uint32_t sectors,root,spc,fat,media,heads,spt;} cases[]={
            {320,64,1,1,0xfe,1,8},{360,64,1,2,0xfc,1,9},
            {640,112,2,1,0xff,2,8},{720,112,2,2,0xfd,2,9},
            {1440,112,2,3,0xf9,2,9},{2400,224,1,7,0xf9,2,15},
            {2880,224,1,9,0xf0,2,18},{5760,240,2,9,0xf0,2,36}
        };
        unsigned k=0;
        for(;k<sizeof cases/sizeof cases[0] && disk.bytes!=(uint64_t)cases[k].sectors*512u;++k){}
        if(k==sizeof cases/sizeof cases[0])return fail("unknown floppy fixture");
        unsigned char boot[512],fat[512];
        uint32_t variant=0;void *session=NULL;uint64_t errors=UINT64_MAX;
        IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
        if(vol->format(&io,12u,"FLOPPY",0u)!=IFS_FS_OK ||
           pread(disk.fd,boot,512u,0)!=512 ||
           read16(boot+11)!=512u || boot[13]!=cases[k].spc ||
           read16(boot+14)!=1u || boot[16]!=2u ||
           read16(boot+17)!=cases[k].root || read16(boot+19)!=cases[k].sectors ||
           boot[21]!=cases[k].media || read16(boot+22)!=cases[k].fat ||
           read16(boot+24)!=cases[k].spt || read16(boot+26)!=cases[k].heads ||
           read32(boot+28)!=0u || boot[36]!=0u ||
           memcmp(boot+54,"FAT12   ",8u) || !memcmp(boot+3,"IFSJFAT1",8u))
            return fail("noncanonical floppy BPB");
        for(unsigned n=0;n<2u;++n){
            if(pread(disk.fd,fat,512u,(off_t)(1u+n*cases[k].fat)*512u)!=512 ||
               fat[0]!=cases[k].media || fat[1]!=0xffu || fat[2]!=0xffu)
                return fail("floppy FAT reserved media entries");
        }
        char data=0;
        if(fs->probe(&io,&variant)!=IFS_FS_OK || variant!=12u ||
           fs->mount(&io,&session,&info)!=IFS_FS_OK ||
           fs->create(session,"/FLOPPY.TXT",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
           fs->write(session,"/FLOPPY.TXT",0u,"x",1u)!=IFS_FS_OK ||
           fs->read(session,"/FLOPPY.TXT",0u,&data,1u)!=IFS_FS_OK || data!='x' ||
           vol->check(session,0u,&errors)!=IFS_FS_OK || errors ||
           fs->unmount(session)!=IFS_FS_OK)return fail("floppy filesystem roundtrip");
        close(disk.fd);dlclose(library);puts("FAT12-CANONICAL-FLOPPY-PASS");return 0;
    }
    uint32_t variant=UINT32_MAX;
    IfsFsHostRuntimeV2 invalid_host=io;
    invalid_host.abi_version=1u;
    if(fs->probe(&invalid_host,&variant)!=IFS_FS_INVALID || variant!=0u)
        return fail("Common V2 probe retained a stale variant for invalid host");

    if(vol->format(&io,16u,NULL,0u)!=IFS_FS_UNSUPPORTED || disk.writes)
        return fail("foreign format must not write");
    if(vol->format(&io,12u,"BAD:LABEL",0u)!=IFS_FS_INVALID ||
       vol->format(&io,12u,"0123456789AB",0u)!=IFS_FS_INVALID || disk.writes)
        return fail("invalid format label must not write");
    io.logical_sector_bytes=256u;
    if(vol->format(&io,12u,NULL,0u)!=IFS_FS_INVALID || disk.writes)
        return fail("invalid sector size must not write");
    io.logical_sector_bytes=(uint32_t)bps;
    io.capabilities=IFS_FS_HOST_READ_ONLY;
    io.write_at=NULL;io.flush=NULL;
    if(vol->format(&io,12u,NULL,0u)!=IFS_FS_ACCESS || disk.writes)
        return fail("read-only format must not write");
    io.capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE;
    io.write_at=wr;io.flush=flush;

    if(vol->format(&io,12u,"FORMAT TEST",0u)!=IFS_FS_OK || !disk.writes ||
       fs->probe(&io,&variant)!=IFS_FS_OK || variant!=12u)
        return fail("blank FAT12 format and probe");

    IfsFsVolumeInfoV2 info={0};
    info.structure_bytes=sizeof info;
    void *session=NULL;
    IfsFsHostRuntimeV2 clock_io=io;
    clock_io.capabilities|=IFS_FS_HOST_CLOCK;
    clock_io.monotonic_ns=fixture_clock;
    clock_io.realtime_ns=fixture_clock;
    if(fs->mount(&clock_io,&session,&info)!=IFS_FS_OK || !session ||
       info.variant!=12u || info.free_bytes>info.total_bytes)
        return fail("mount formatted FAT12 image");
    {
        char label[64];uint32_t bytes=0u;unsigned char boot[512];
        if(vol->label(session,label,sizeof(label),&bytes)!=IFS_FS_OK ||
           bytes!=11u || strcmp(label,"FORMAT TEST") ||
           pread(disk.fd,boot,sizeof boot,0)!=(ssize_t)sizeof boot ||
           memcmp(boot+43,"FORMAT TEST",11u))
            return fail("format-time label in root and boot sector");
    }
    if (fs->create(session,"/CLOCK.TXT",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
        fs->write(session,"/CLOCK.TXT",0u,"x",1u)!=IFS_FS_OK ||
        vol->sync(session)!=IFS_FS_OK || check_clock_entry(&disk)!=0 ||
        fs->remove(session,"/CLOCK.TXT")!=IFS_FS_OK)
        return fail("native FAT timestamp must match host leap-day clock");
    {
        const uint64_t empty_free=info.free_bytes;
        const IfsFsMetadataOpsV2 *meta=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_METADATA);
        IfsFsMetadataV2 set={.structure_bytes=sizeof(set),.mask=IFS_FS_METADATA_CREATED|IFS_FS_METADATA_MODIFIED|IFS_FS_METADATA_ACCESSED,
            .created_ns=INT64_C(1709212456120000000),.modified_ns=INT64_C(1709212456000000000),
            .accessed_ns=INT64_C(1709078400000000000)};
        IfsFsMetadataV2 got={.structure_bytes=sizeof(got)};
        if(!meta || !meta->get || !meta->set ||
           fs->create(session,"/META.TXT",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
           fs->write(session,"/META.TXT",0u,"x",1u)!=IFS_FS_OK ||
           meta->set(session,"/META.TXT",&set)!=IFS_FS_OK ||
           vol->sync(session)!=IFS_FS_OK ||
           fs->unmount(session)!=IFS_FS_OK)
            return fail("native FAT metadata write");
        session=NULL;info.structure_bytes=sizeof info;
        if(fs->mount(&clock_io,&session,&info)!=IFS_FS_OK ||
           meta->get(session,"/META.TXT",&got)!=IFS_FS_OK ||
           got.mask!=(IFS_FS_METADATA_CREATED|IFS_FS_METADATA_MODIFIED|IFS_FS_METADATA_ACCESSED|IFS_FS_METADATA_ATTRIBUTES) ||
           got.created_ns!=set.created_ns || got.modified_ns!=set.modified_ns ||
           got.accessed_ns!=set.accessed_ns || got.changed_ns)
            return fail("native FAT metadata persisted across remount");
        char data=0;
        if(fs->read(session,"/META.TXT",0u,&data,1u)!=IFS_FS_OK || data!='x' ||
           meta->get(session,"/META.TXT",&got)!=IFS_FS_OK ||
           got.accessed_ns!=INT64_C(1709164800000000000) ||
           got.created_ns!=set.created_ns || got.modified_ns!=set.modified_ns)
            return fail("writable FAT read must update only the access date");
        unsigned same_day=disk.writes;
        if(fs->read(session,"/META.TXT",0u,&data,1u)!=IFS_FS_OK ||
           disk.writes!=same_day || fs->unmount(session)!=IFS_FS_OK)
            return fail("same-day access must not write media again");
        session=NULL;info.structure_bytes=sizeof info;
        if(fs->mount(&io,&session,&info)!=IFS_FS_OK)
            return fail("mount FAT without clock");
        unsigned no_clock=disk.writes;
        if(fs->read(session,"/META.TXT",0u,&data,1u)!=IFS_FS_OK ||
           meta->get(session,"/META.TXT",&got)!=IFS_FS_OK ||
           got.accessed_ns!=INT64_C(1709164800000000000) ||
           disk.writes!=no_clock)
            return fail("clockless FAT read must preserve the access date");
        set.mask=IFS_FS_METADATA_ATTRIBUTES;set.attributes=0x22u;
        if(meta->set(session,"/META.TXT",&set)!=IFS_FS_OK ||
           meta->get(session,"/META.TXT",&got)!=IFS_FS_OK || got.attributes!=0x22u ||
           got.created_ns!=set.created_ns || got.modified_ns!=set.modified_ns ||
           got.accessed_ns!=INT64_C(1709164800000000000))
            return fail("native FAT attributes must preserve all unselected timestamps");
        set.mask=IFS_FS_METADATA_MODIFIED|IFS_FS_METADATA_ATTRIBUTES;
        set.modified_ns=INT64_C(1709212458000000000);set.attributes=0x24u;
        if(meta->set(session,"/META.TXT",&set)!=IFS_FS_OK ||
           meta->get(session,"/META.TXT",&got)!=IFS_FS_OK ||
           got.modified_ns!=set.modified_ns || got.attributes!=0x24u ||
           got.created_ns!=set.created_ns || got.accessed_ns!=INT64_C(1709164800000000000))
            return fail("combined native FAT metadata change");
        unsigned before_invalid=disk.writes;
        set.mask=IFS_FS_METADATA_CHANGED;
        if(meta->set(session,"/META.TXT",&set)!=IFS_FS_UNSUPPORTED || disk.writes!=before_invalid)
            return fail("unsupported change timestamp modified FAT media");
        set.mask=IFS_FS_METADATA_CREATED;set.created_ns=0;
        if(meta->set(session,"/META.TXT",&set)!=IFS_FS_OK ||
           meta->get(session,"/META.TXT",&got)!=IFS_FS_OK ||
           (got.mask&IFS_FS_METADATA_CREATED) || got.created_ns ||
           got.modified_ns!=set.modified_ns || got.attributes!=0x24u ||
           fs->remove(session,"/META.TXT")!=IFS_FS_OK)
            return fail("native FAT DOS attributes through Common V2");
        /* The previous mount snapshot included META.TXT's one allocated
         * cluster. Prove deletion restored it; do not compare a stale
         * snapshot against the now-empty volume or relax allocation checks. */
        IfsFsVolumeInfoV2 cleaned={.structure_bytes=sizeof(cleaned)};
        if(vol->query(session,&cleaned)!=IFS_FS_OK ||
           cleaned.free_bytes!=info.free_bytes+info.block_bytes ||
           cleaned.free_bytes!=empty_free ||
           fs->unmount(session)!=IFS_FS_OK)
            return fail("metadata cleanup must reclaim the allocated cluster");
        session=NULL;info.structure_bytes=sizeof info;
        if(fs->mount(&io,&session,&info)!=IFS_FS_OK ||
           info.free_bytes!=empty_free)
            return fail("metadata cleanup must persist across remount");
    }
    {
        IfsFsVolumeInfoV2 current={0};
        current.structure_bytes=sizeof current;
        if (!(vol->header.capabilities & IFS_FS_VOLUME_QUERY) ||
            vol->query(session,&current)!=IFS_FS_OK ||
            current.variant!=info.variant ||
            current.total_bytes!=info.total_bytes ||
            current.free_bytes!=info.free_bytes ||
            current.block_bytes!=info.block_bytes)
            return fail("Common V2 volume inquiry differs from mounted engine");
    }
    if(disk.bytes==255u*1024u*1024u && info.block_bytes!=65536u)
        return fail("255 MiB FAT12 allocation unit must be 64 KiB");
    {
        const IfsFsAllocationOpsV2 *allocation=(const void*)
            ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
        if(!allocation || !allocation->map || vol->sync(session)!=IFS_FS_OK)
            return fail("canonical allocation interface unavailable");
        uint64_t at=0u,unknown=0u,free_bytes=0u,used_bytes=0u,reserved=0u;
        for(;;) {
            IfsFsAllocationRangeV2 ranges[3]={{0}};
            uint64_t next=at;uint32_t count=99u;
            int rc=allocation->map(session,at,ranges,3u,&count);
            if(!ifs_fs_allocation_page_v2_valid(io.volume_bytes,at,rc,
                        ranges,3u,count,&next,&unknown))
                return fail("invalid physical allocation page");
            if(rc==IFS_FS_END)break;
            for(uint32_t j=0u;j<count;++j) {
                if(ranges[j].state==IFS_FS_SPACE_FREE)free_bytes+=ranges[j].length;
                else if(ranges[j].state==IFS_FS_SPACE_ALLOCATED)used_bytes+=ranges[j].length;
                else if(ranges[j].state==IFS_FS_SPACE_RESERVED)reserved+=ranges[j].length;
            }
            if(next<=at)return fail("allocation cursor did not advance");
            at=next;
        }
        if(at!=io.volume_bytes || unknown || free_bytes!=info.free_bytes ||
           !reserved || free_bytes+used_bytes+reserved!=io.volume_bytes)
            return fail("allocation map does not reconcile with native free space");
    }
    const char *dir="/SUBDIR";
    const char *name="/SUBDIR/Verified Café Unicode Data.txt";
    const char *renamed="/SUBDIR/Renamed File.txt";
    unsigned char payload[3072],readback[3072];
    for(unsigned i=0;i<sizeof payload;++i)
        payload[i]=(unsigned char)((i*17u+23u)&255u);
    char outname[768]={0};
    IfsFsEntryV2 entry={0};
    entry.structure_bytes=sizeof entry;
    entry.name=outname;
    entry.name_capacity=sizeof outname;
    if(fs->create(session,dir,IFS_FS_ENTRY_DIRECTORY)!=IFS_FS_OK ||
       fs->create(session,name,IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
       fs->write(session,name,0u,payload,sizeof payload)!=IFS_FS_OK ||
       fs->read(session,name,0u,readback,sizeof readback)!=IFS_FS_OK ||
       memcmp(payload,readback,sizeof payload)!=0 ||
       fs->rename(session,name,renamed)!=IFS_FS_OK ||
       fs->stat(session,renamed,&entry)!=IFS_FS_OK ||
       entry.size_bytes!=sizeof payload ||
       fs->truncate(session,renamed,1000u)!=IFS_FS_OK ||
       fs->stat(session,renamed,&entry)!=IFS_FS_OK ||
       entry.size_bytes!=1000u)
        return fail("create/write/read/Unicode/rename/truncate");
    /* Disk callback attempts to unmount during a real data transfer. */
    active_volume=session;
    unmount_during_read=fs;
    observed_unmount=IFS_FS_INVALID;
    if (fs->read(session,renamed,0u,readback,1000u)!=IFS_FS_OK ||
        unmount_during_read || observed_unmount!=IFS_FS_BUSY)
        return fail("reentrant unmount must report BUSY");
    /* Verify a failed host read cannot be reported as a missing file.
     * Directory entries may be cached; assert STAT only when I/O occurs. */
    disk.fail_reads=1;
    disk.failed_reads=0u;
    int fault_stat=fs->stat(session,renamed,&entry);
    if (disk.failed_reads && fault_stat!=IFS_FS_IO_ERROR)
        return fail("STAT disguised media I/O failure as missing path");
    disk.failed_reads=0u;
    if (fs->read(session,renamed,0u,readback,1000u)!=IFS_FS_IO_ERROR ||
        !disk.failed_reads)
        return fail("read failed to propagate the host I/O error");
    disk.fail_reads=0;
    /* Verify distinct native errors, with no accidental file creation
     * or data modification on failed lookups or duplicate creates. */
    if (fs->read(session,"/SUBDIR/ABSENT.TXT",0u,readback,1u)!=IFS_FS_NOT_FOUND ||
        fs->write(session,"/SUBDIR/ABSENT.TXT",0u,"x",1u)!=IFS_FS_NOT_FOUND ||
        fs->truncate(session,"/SUBDIR/ABSENT.TXT",1u)!=IFS_FS_NOT_FOUND ||
        fs->remove(session,"/SUBDIR/ABSENT.TXT")!=IFS_FS_NOT_FOUND ||
        fs->create(session,renamed,IFS_FS_ENTRY_FILE)!=IFS_FS_EXISTS ||
        fs->read(session,renamed,1000u,readback,1u)!=IFS_FS_INVALID)
        return fail("native FAT error status collapsed or wrong range accepted");
    {
        char tiny[2]={'X','X'};
        IfsFsEntryV2 short_entry={.structure_bytes=sizeof(short_entry),
            .name=tiny,.name_capacity=sizeof(tiny),.name_bytes=99u};
        if(fs->stat(session,renamed,&short_entry)!=IFS_FS_NO_SPACE ||
           short_entry.name_bytes || tiny[0]!='X' || tiny[1]!='X')
            return fail("short FAT name output was not atomic");
    }
    if (fs->stat(session,"/SUBDIR/ABSENT.TXT",&entry)!=IFS_FS_NOT_FOUND ||
        fs->read(session,renamed,0u,readback,1000u)!=IFS_FS_OK)
        return fail("fault recovery confused a missing FAT12 path");

    {
        const IfsFsDefragOpsV2 *defrag=
            (const IfsFsDefragOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
        IfsFsExtentV2 spans[8]={{0}};
        uint32_t count=UINT32_MAX;
        if (!defrag || defrag->header.capabilities!=IFS_FS_DEFRAG_ALL ||
            !defrag->map || !defrag->plan || !defrag->execute ||
            !defrag->verify || !defrag->recover || !defrag->release_plan ||
            defrag->map(session,renamed,0u,spans,8u,&count)!=IFS_FS_OK ||
            count==0u || spans[0].logical_offset!=0u ||
            spans[0].physical_offset>=disk.bytes ||
            spans[0].length<1000u)
            return fail("FAT12 Common V2 extent map contract");
        count=UINT32_MAX;
        if(defrag->map(session,dir,0u,spans,8u,&count)!=IFS_FS_OK ||
           count!=1u || spans[0].logical_offset ||
           spans[0].length!=info.block_bytes ||
           spans[0].physical_offset>=disk.bytes ||
           defrag->map(session,dir,1u,spans,8u,&count)!=IFS_FS_END || count)
            return fail("native Common V2 directory chain mapping or terminal page");
        count=UINT32_MAX;
        if (defrag->map(session,"/",0u,spans,8u,&count)!=IFS_FS_OK ||
            count==0u || spans[0].physical_offset>=disk.bytes ||
            spans[0].length==0u)
            return fail("FAT12 Common V2 root allocation map");
    }

    uint64_t errors=UINT64_MAX;
    if(vol->check(session,0u,&errors)!=IFS_FS_OK || errors!=0u ||
       fs->unmount(session)!=IFS_FS_OK)
        return fail("new-media FAT integrity or unmount");

    info.structure_bytes=sizeof info;
    if(fs->mount(&io,&session,&info)!=IFS_FS_OK ||
       fs->read(session,renamed,0,readback,1000u)!=IFS_FS_OK ||
       memcmp(payload,readback,1000u)!=0 ||
       fs->read(session,"/../SUBDIR/Renamed File.txt",0,readback,1)!=IFS_FS_INVALID)
        return fail("remount persistence or path traversal check");
    /* Rename the native volume, then prove persistence under a fresh
     * read-only lease and reject attempts to modify that lease. */
    {
        char new_label[64],small[2]={'X','X'};
        uint32_t bytes=UINT32_MAX;
        if (!vol->set_label || !vol->label ||
            vol->set_label(session,"NATIVE FAT")!=IFS_FS_OK ||
            vol->label(session,new_label,sizeof(new_label),&bytes)!=IFS_FS_OK ||
            strcmp(new_label,"NATIVE FAT") || bytes!=10u ||
            vol->label(session,small,sizeof(small),&bytes)!=IFS_FS_NO_SPACE ||
            bytes || small[0]!='X' || small[1]!='X')
            return fail("native FAT volume label update and capacity");
        unsigned before=disk.writes;
        if (vol->set_label(session,"BAD:LABEL")!=IFS_FS_INVALID ||
            vol->set_label(session,"0123456789AB")!=IFS_FS_INVALID ||
            disk.writes!=before || fs->unmount(session)!=IFS_FS_OK)
            return fail("invalid FAT volume label changed media");
        IfsFsHostRuntimeV2 ro=io;
        ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
        if (fs->mount(&ro,&session,&info)!=IFS_FS_OK ||
            vol->label(session,new_label,sizeof(new_label),&bytes)!=IFS_FS_OK ||
            strcmp(new_label,"NATIVE FAT") ||
            vol->set_label(session,"DENIED")!=IFS_FS_ACCESS ||
            fs->unmount(session)!=IFS_FS_OK ||
            fs->mount(&io,&session,&info)!=IFS_FS_OK ||
            vol->set_label(session,"")!=IFS_FS_OK ||
            vol->label(session,new_label,sizeof(new_label),&bytes)!=IFS_FS_OK ||
            bytes || new_label[0])
            return fail("FAT volume label remount, protection and deletion");
    }

    int found=0;
    for(uint32_t index=0;index<32u;++index) {
        int rc=fs->directory_entry(session,dir,index,&entry);
        if(rc==IFS_FS_END)break;
        if(rc!=IFS_FS_OK)return fail("directory enumeration error");
        if(strcmp(entry.name,"Renamed File.txt")==0)found=1;
    }
    if(!found || fs->remove(session,renamed)!=IFS_FS_OK ||
       fs->remove(session,dir)!=IFS_FS_OK ||
       vol->check(session,0u,&errors)!=IFS_FS_OK || errors!=0u ||
       fs->unmount(session)!=IFS_FS_OK || flush(&disk)!=0)
        return fail("enumerate/delete/final integrity");

    if(trim_regression(api,&io,&disk)!=0)return fail("native free-space-only discard");
    if(chain_repair_regression(api,&io,&disk)!=0)return fail("native staged cyclic and short-chain repair");
    if(mirror_io_failure_regression(api,&io,&disk)!=0)return fail("native mirror write failure propagation");
    if(contiguous_regression(api,&io)!=0)return fail("native contiguous allocation hint");
    if(handles_regression(api,&io)!=0)return fail("native persistent Common V2 handles");
    if(listing_regression(api,&io,&disk)!=0)return fail("native sequential directory cursor");
    if(codepage_regression(api,&io,&disk)!=0)return fail("foreign OEM codepage compatibility");
    if(relocation_regression(api,&io,&disk)!=0)return fail("durable native relocation qualification");

    /* The existing 512-byte FAT filesystem also runs over a strict 4 KiB
     * host lease; sub-sector file updates must preserve neighbouring bytes. */
    if (disk.bytes % 4096u == 0u) {
        disk.sector=4096u;
        io.logical_sector_bytes=io.physical_sector_bytes=4096u;
        info.structure_bytes=sizeof info;
        session=NULL;
        if (fs->probe(&io,&variant)!=IFS_FS_OK ||
            fs->mount(&io,&session,&info)!=IFS_FS_OK || !session ||
            fs->create(session,"/FOURK.TXT",IFS_FS_ENTRY_FILE)!=IFS_FS_OK ||
            fs->write(session,"/FOURK.TXT",0u,payload,sizeof payload)!=IFS_FS_OK ||
            fs->read(session,"/FOURK.TXT",0u,readback,sizeof readback)!=IFS_FS_OK ||
            memcmp(payload,readback,sizeof payload)!=0 ||
            fs->remove(session,"/FOURK.TXT")!=IFS_FS_OK)
            return fail("4 KiB host-sector V2 round trip");
        /* Damage only the second FAT in this disposable file, then exercise
         * the V2 repair's 128-byte requests through the 4 KiB host lease. */
        unsigned char boot[512], original, damaged, verified;
        if (pread(disk.fd,boot,sizeof boot,0)!=(ssize_t)sizeof boot || boot[16]<2u)
            return fail("FAT mirror fixture geometry");
        uint32_t reserved=(uint32_t)boot[14] | ((uint32_t)boot[15]<<8);
        uint32_t fat_sectors=(uint32_t)boot[22] | ((uint32_t)boot[23]<<8);
        uint32_t fs_sector=(uint32_t)boot[11] | ((uint32_t)boot[12]<<8);
        const uint32_t total=read16(boot+19)?read16(boot+19):read32(boot+32);
        const uint32_t root_sectors=(read16(boot+17)*32u+fs_sector-1u)/fs_sector;
        const uint32_t clusters=(total-reserved-boot[16]*fat_sectors-root_sectors)/boot[13];
        const uint32_t last=clusters+1u;
        const uint64_t used=(uint64_t)last+last/2u+2u;
        const uint64_t second=(uint64_t)(reserved+fat_sectors)*fs_sector;
        uint64_t preserved_at=0u;
        unsigned char preserved=0u;
        if(!(last&1u) || used<(uint64_t)fat_sectors*fs_sector) {
            preserved_at=second+(!(last&1u)?used-1u:used);
            if(pread(disk.fd,&preserved,1,(off_t)preserved_at)!=1)
                return fail("read unused FAT12 bits");
            preserved^=0xa0u;
            if(pwrite(disk.fd,&preserved,1,(off_t)preserved_at)!=1)
                return fail("inject unused FAT12 bits");
            uint64_t clean=UINT64_MAX,repairs=UINT64_MAX;
            if(vol->check(session,0u,&clean)!=IFS_FS_OK || clean ||
               vol->repair(session,0u,&repairs)!=IFS_FS_OK || repairs)
                return fail("unused FAT12 bits are not corruption");
        }
        uint64_t mirror=second+128u;
        if (mirror>=disk.bytes || pread(disk.fd,&original,1,(off_t)mirror)!=1)
            return fail("FAT mirror fixture read");
        damaged=(unsigned char)(original ^ 0x40u);
        uint64_t repairs=0;
        if (pwrite(disk.fd,&damaged,1,(off_t)mirror)!=1 ||
            vol->repair(session,0u,&repairs)!=IFS_FS_OK || repairs==0 ||
            pread(disk.fd,&verified,1,(off_t)mirror)!=1 || verified!=original ||
            fs->unmount(session)!=IFS_FS_OK)
            return fail("4 KiB host-sector FAT mirror repair");
        if(preserved_at &&
           (pread(disk.fd,&verified,1,(off_t)preserved_at)!=1 || verified!=preserved))
            return fail("FAT12 mirror repair overwrote unused bits");
        /* Repeat with the primary damaged. The independently consistent
         * secondary must be used without changing its allocation bytes. */
        const uint64_t first=(uint64_t)reserved*fs_sector+128u;
        if(fs->mount(&io,&session,&info)!=IFS_FS_OK ||
           pwrite(disk.fd,&damaged,1,(off_t)first)!=1 ||
           vol->repair(session,0u,&repairs)!=IFS_FS_OK || !repairs ||
           pread(disk.fd,&verified,1,(off_t)first)!=1 || verified!=original ||
           pread(disk.fd,&verified,1,(off_t)mirror)!=1 || verified!=original ||
           fs->unmount(session)!=IFS_FS_OK)
            return fail("FAT12 primary recovery from validated secondary");
    }

    if(close(disk.fd)!=0 || dlclose(library)!=0)return fail("close");
    puts("FAT12-COMMON-FORMAT-READ-WRITE-RENAME-PERSISTENCE-PASS");
    return 0;
}

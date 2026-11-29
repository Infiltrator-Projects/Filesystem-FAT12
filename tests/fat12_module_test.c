/* SPDX-License-Identifier: GPL-3.0-or-later
 * FAT12 native Common V2 media and filesystem regression.
 * The linked release engine owns all format and file semantics.
 */
#include "infiltratr/filesystem_module_v2.h"
#include <infiltratr/filesystem_media_v2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void);
#define SECTOR 512u
#define SECTORS 2880u
static unsigned char media[SECTOR * 4111u];
static size_t media_bytes=SECTOR * SECTORS;
static unsigned writes;
static int read_media(void *ctx,uint64_t at,void *buf,uint32_t length)
{
    (void)ctx;
    if (!buf || at>media_bytes || length>media_bytes-at) return -1;
    memcpy(buf,media+(size_t)at,length);
    return 0;
}
static int fail_read(void *ctx,uint64_t at,void *buf,uint32_t length)
{
    (void)ctx;(void)at;(void)buf;(void)length;
    return -1;
}
static int write_media(void *ctx,uint64_t at,const void *buf,uint32_t length)
{
    (void)ctx;
    if (!buf || at>media_bytes || length>media_bytes-at) return -1;
    memcpy(media+(size_t)at,buf,length);
    ++writes;
    return 0;
}
static int flush_media(void *ctx) { (void)ctx;return 0; }
static void *allocate(void *ctx,size_t bytes) { (void)ctx;return malloc(bytes); }
static void release(void *ctx,void *p) { (void)ctx;free(p); }
#define CHECK(expr) do { if(!(expr)) {     fprintf(stderr,"FAT12 V2 regression: %s (%u)\n",#expr,(unsigned)__LINE__);     return 1; } } while(0)

int main(void)
{
    const IfsFsModuleApiV2 *api=infiltrator_filesystem_api_v2();
    CHECK(ifs_fs_api_v2_valid(api,"fat12"));
    CHECK((api->runtime_profiles &
          (IFS_FS_PROFILE_HOSTED|IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE)) ==
          (IFS_FS_PROFILE_HOSTED|IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE));
    CHECK(!(api->runtime_profiles & IFS_FS_PROFILE_KERNEL));
    CHECK(api->group_mask ==
        (IFS_FS_GROUP_BIT(IFS_FS_GROUP_HANDLES)|IFS_FS_GROUP_BIT(IFS_FS_GROUP_METADATA)|
         IFS_FS_GROUP_BIT(IFS_FS_GROUP_CORE)|
         IFS_FS_GROUP_BIT(IFS_FS_GROUP_VOLUME)|
         IFS_FS_GROUP_BIT(IFS_FS_GROUP_DEFRAG)|
         IFS_FS_GROUP_BIT(IFS_FS_GROUP_ALLOCATION)|
         IFS_FS_GROUP_BIT(IFS_FS_GROUP_FORMAT_PROFILE)));
    const IfsFsFormatProfileOpsV2 *profile=(const IfsFsFormatProfileOpsV2 *)
        ifs_fs_group_v2(api,IFS_FS_GROUP_FORMAT_PROFILE);
    IfsFsFormatProfileV2 defaults={.structure_bytes=sizeof(defaults)};
    CHECK(profile && profile->get_default &&
          profile->get_default(NULL)==IFS_FS_INVALID);
    CHECK(profile->get_default(&defaults)==IFS_FS_OK &&
          ifs_fs_format_profile_v2_valid(&defaults));
    CHECK(defaults.format_variant==12u && defaults.probe_variant==12u &&
          defaults.layout==IFS_FS_LAYOUT_MULTI_EXTENT &&
          defaults.recommended_bytes==255ull*1024u*1024u &&
          defaults.exact_block_bytes==65536u &&
          defaults.flags==IFS_FS_FORMAT_REQUIRE_CHECK);
    const IfsFsCoreOpsV2 *core=
        (const IfsFsCoreOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *volume_ops=
        (const IfsFsVolumeOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    const IfsFsDefragOpsV2 *defrag=
        (const IfsFsDefragOpsV2 *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    const IfsFsAllocationOpsV2 *allocation=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
    CHECK(allocation && allocation->header.capabilities==IFS_FS_ALLOCATION_MAP && allocation->map);
    const IfsFsHandlesV2 *handles=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_HANDLES);
    const IfsFsVolumeMediaOpsV2 *media_ops=ifs_fs_volume_media_v2(api);
    CHECK(handles && handles->header.capabilities==IFS_FS_HANDLE_ALL && handles->open && handles->close && handles->pread && handles->pwrite && handles->resize && handles->sync && handles->open_dir && handles->next_dir && handles->close_dir && volume_ops && volume_ops->scrub && volume_ops->trim && media_ops && (media_ops->media_capabilities&IFS_FS_MEDIA_RETIRE) && media_ops->retire);
    CHECK(core && volume_ops && defrag && defrag->map);
    CHECK(defrag->header.capabilities==IFS_FS_DEFRAG_ALL &&
          defrag->plan && defrag->execute && defrag->verify &&
          defrag->recover && defrag->release_plan);
    CHECK((core->header.capabilities &
          (IFS_FS_CORE_PROBE|IFS_FS_CORE_MOUNT|IFS_FS_CORE_STAT|
           IFS_FS_CORE_LIST|IFS_FS_CORE_READ|IFS_FS_CORE_WRITE|
           IFS_FS_CORE_CREATE|IFS_FS_CORE_REMOVE|IFS_FS_CORE_RENAME|
           IFS_FS_CORE_TRUNCATE)) == IFS_FS_CORE_ALL);
    CHECK((volume_ops->header.capabilities &
          (IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_SYNC|IFS_FS_VOLUME_CHECK|
           IFS_FS_VOLUME_REPAIR|IFS_FS_VOLUME_FORMAT)) ==
          (IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_SYNC|IFS_FS_VOLUME_CHECK|
           IFS_FS_VOLUME_REPAIR|IFS_FS_VOLUME_FORMAT));

    IfsFsHostRuntimeV2 host={0};
    host.abi_version=IFS_FS_HOST_ABI_V2;
    host.structure_bytes=sizeof(host);
    host.capabilities=IFS_FS_HOST_READ_ONLY;
    host.volume_bytes=media_bytes;
    host.logical_sector_bytes=SECTOR;
    host.physical_sector_bytes=SECTOR;
    host.maximum_transfer_bytes=8192u;
    host.read_at=read_media;
    host.allocate=allocate;
    host.release=release;
    CHECK(ifs_fs_host_v2_valid(&host));
    host.read_at=fail_read;
    uint32_t failed_variant=99u;
    IfsFsVolumeInfoV2 failed_info={.structure_bytes=sizeof(failed_info)};
    void *failed_mount=(void *)(uintptr_t)1u;
    CHECK(core->probe(&host,&failed_variant)==IFS_FS_IO_ERROR &&
          failed_variant==0u);
    CHECK(core->mount(&host,&failed_mount,&failed_info)==IFS_FS_IO_ERROR &&
          failed_mount==NULL);
    host.read_at=read_media;
    CHECK(core->probe(&host,&failed_variant)==IFS_FS_NOT_FOUND);
    CHECK(volume_ops->format(&host,12u,NULL,0u)==IFS_FS_ACCESS);
    CHECK(writes==0u);

    host.capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE;
    host.write_at=write_media;
    host.flush=flush_media;
    CHECK(ifs_fs_host_v2_valid(&host));
    CHECK(volume_ops->format(&host,16u,NULL,0u)==IFS_FS_UNSUPPORTED);
    CHECK(volume_ops->format(&host,12u,"NOT-SUPPORTED",0u)==IFS_FS_INVALID);
    CHECK(volume_ops->format(&host,12u,NULL,1u)==IFS_FS_UNSUPPORTED);
    CHECK(writes==0u);
    uint32_t variant=0u;
    {
        volatile size_t prefix_bytes=IFS_FS_HOST_V2_BASE_BYTES;
        IfsFsHostRuntimeV2 *prefix=malloc(prefix_bytes);
        CHECK(prefix);
        memcpy(prefix,&host,IFS_FS_HOST_V2_BASE_BYTES);
        prefix->structure_bytes=IFS_FS_HOST_V2_BASE_BYTES;
        CHECK(volume_ops->format(prefix,12u,NULL,0u)==IFS_FS_OK);
        CHECK(core->probe(prefix,&variant)==IFS_FS_OK && variant==12u);
        free(prefix);
    }
    CHECK(writes>0u);
    CHECK(core->probe(&host,&variant)==IFS_FS_OK && variant==12u);
    /* FAT[1] may contain any valid FAT12 end-of-chain marker. Change
     * the on-media packed entry directly in both copies, while leaving
     * the neighbouring FAT[0] media descriptor untouched. */
    {
        const unsigned reserved=(unsigned)media[14]|((unsigned)media[15]<<8);
        const unsigned sectors_per_fat=(unsigned)media[22]|((unsigned)media[23]<<8);
        CHECK(reserved && sectors_per_fat && media[16]==2u);
        size_t fat0=(size_t)reserved*SECTOR;
        size_t fat1=fat0+(size_t)sectors_per_fat*SECTOR;
        CHECK(fat1+3u<media_bytes);
        const unsigned char original=media[fat0+1u];
        unsigned before=writes;
        for(unsigned marker=8u;marker<=15u;++marker) {
            media[fat0+1u]=media[fat1+1u]=(unsigned char)((marker<<4)|15u);
            CHECK(core->probe(&host,&variant)==IFS_FS_OK && variant==12u);
        }
        media[fat0+1u]=media[fat1+1u]=0x7fu; /* 0xFF7 is bad, not EOC */
        CHECK(core->probe(&host,&variant)==IFS_FS_NOT_FOUND);
        media[fat0+1u]=media[fat1+1u]=original;
        CHECK(writes==before);
    }
    IfsFsVolumeInfoV2 info={0};
    info.structure_bytes=sizeof(info);
    void *mounted=NULL;
    volatile size_t short_bytes=IFS_FS_HOST_V2_BASE_BYTES;
    IfsFsHostRuntimeV2 *short_host=malloc(short_bytes);
    CHECK(short_host);
    memcpy(short_host,&host,IFS_FS_HOST_V2_BASE_BYTES);
    short_host->structure_bytes=IFS_FS_HOST_V2_BASE_BYTES;
    CHECK(core->mount(short_host,&mounted,&info)==IFS_FS_OK && mounted);
    CHECK(core->unmount(mounted)==IFS_FS_OK);
    free(short_host);
    mounted=NULL;info.structure_bytes=sizeof(info);
    CHECK(core->mount(&host,&mounted,&info)==IFS_FS_OK && mounted);
    CHECK(info.variant==12u && info.block_bytes && info.free_bytes<=info.total_bytes);
    IfsFsVolumeInfoV2 measured={0};
    measured.structure_bytes=sizeof(measured);
    CHECK(volume_ops->query(mounted,&measured)==IFS_FS_OK);
    CHECK(measured.free_bytes==info.free_bytes && measured.total_bytes==info.total_bytes);

    const char payload[]="STRICT-NATIVE-V2-FAT12";
    char data[sizeof(payload)]={0};
    char name[768]={0};
    IfsFsEntryV2 entry={0};
    entry.structure_bytes=sizeof(entry);
    entry.name=name;entry.name_capacity=sizeof(name);
    CHECK(core->create(mounted,"/TEST",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(mounted,"/TEST/FILE.TXT",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->write(mounted,"/TEST/FILE.TXT",0u,payload,sizeof(payload)-1u)==IFS_FS_OK);
    CHECK(core->read(mounted,"/TEST/FILE.TXT",0u,data,sizeof(payload)-1u)==IFS_FS_OK);
    CHECK(memcmp(data,payload,sizeof(payload)-1u)==0);
    CHECK(core->rename(mounted,"/TEST/FILE.TXT","/TEST/RENAMED.TXT")==IFS_FS_OK);
    CHECK(core->stat(mounted,"/TEST/RENAMED.TXT",&entry)==IFS_FS_OK);
    CHECK(entry.size_bytes==sizeof(payload)-1u);
    /* Extent mapping must match physical media exactly and never write it. */
    IfsFsExtentV2 extents[4]={0};
    uint32_t extent_count=99u;
    unsigned map_writes=writes;
    CHECK(defrag->map(mounted,"/TEST/RENAMED.TXT",0u,extents,4u,
                      &extent_count)==IFS_FS_OK);
    CHECK(extent_count==1u && extents[0].logical_offset==0u);
    CHECK(extents[0].length==sizeof(payload)-1u);
    CHECK(extents[0].physical_offset<media_bytes &&
          extents[0].length<=media_bytes-extents[0].physical_offset);
    CHECK(memcmp(media+(size_t)extents[0].physical_offset,payload,
                 sizeof(payload)-1u)==0);
    CHECK(writes==map_writes);
    CHECK(defrag->map(mounted,"/TEST/RENAMED.TXT",1u,extents,4u,
                      &extent_count)==IFS_FS_END && extent_count==0u);
    CHECK(defrag->map(mounted,"/missing",0u,extents,4u,
                      &extent_count)==IFS_FS_NOT_FOUND);
    CHECK(core->stat(mounted,"/../TEST/RENAMED.TXT",&entry)==IFS_FS_INVALID);
    uint64_t errors=UINT64_MAX;
    CHECK(volume_ops->check(mounted,0u,&errors)==IFS_FS_OK && errors==0u);
    CHECK(volume_ops->sync(mounted)==IFS_FS_OK);
    CHECK(core->unmount(mounted)==IFS_FS_OK);
    CHECK(core->unmount(mounted)==IFS_FS_INVALID);

    host.capabilities=IFS_FS_HOST_READ_ONLY;
    host.write_at=NULL;host.flush=NULL;
    CHECK(ifs_fs_host_v2_valid(&host));
    CHECK(volume_ops->format(&host,12u,NULL,0u)==IFS_FS_ACCESS);
    info.structure_bytes=sizeof(info);
    CHECK(core->mount(&host,&mounted,&info)==IFS_FS_OK);
    CHECK(core->read(mounted,"/TEST/RENAMED.TXT",0u,data,sizeof(payload)-1u)==IFS_FS_OK);
    CHECK(memcmp(data,payload,sizeof(payload)-1u)==0);
    CHECK(core->write(mounted,"/TEST/RENAMED.TXT",0u,"x",1u)==IFS_FS_ACCESS);
    CHECK(volume_ops->repair(mounted,0u,&errors)==IFS_FS_ACCESS);
    CHECK(core->unmount(mounted)==IFS_FS_OK);
    /* Independently encode a maximal FAT12 volume: 4084 clusters, 12
     * sectors per FAT and a 32-entry fixed root. Link a directory and
     * a regular file through the highest geometrically valid numbers. */
    media_bytes=SECTOR*4111u;
    host.volume_bytes=media_bytes;
    memset(media,0,media_bytes);
    media[0]=0xebu;media[1]=0x3cu;media[2]=0x90u;
    memcpy(media+3,"MSDOS5.0",8u);
    media[12]=2u;media[13]=1u;media[14]=1u;media[16]=2u;
    media[17]=32u;media[19]=0x0fu;media[20]=0x10u;
    media[21]=0xf8u;media[22]=12u;media[24]=32u;media[26]=64u;
    media[38]=0x29u;memcpy(media+43,"NO NAME    FAT12   ",19u);
    media[510]=0x55u;media[511]=0xaau;
    const unsigned clusters[]={0,1,0xff0u,0xff1u,0xff4u,0xff5u};
    const unsigned values[]={0xff8u,0xfffu,0xff1u,0xfffu,0xff5u,0xfffu};
    for(unsigned copy=0;copy<2u;++copy){
        unsigned char *fat=media+(1u+copy*12u)*SECTOR;
        for(unsigned k=0;k<sizeof clusters/sizeof clusters[0];++k){
            unsigned c=clusters[k],v=values[k],at=c+c/2u;
            if(c&1u){fat[at]=(unsigned char)((fat[at]&15u)|(v<<4));fat[at+1u]=(unsigned char)(v>>4);}
            else{fat[at]=(unsigned char)v;fat[at+1u]=(unsigned char)((fat[at+1u]&240u)|(v>>8));}
        }
    }
    unsigned char *root=media+25u*SECTOR;
    memcpy(root,"UPPER      ",11u);root[11]=0x10u;root[26]=0xf0u;root[27]=0x0fu;
    memcpy(root+32u,"UPPER   BIN",11u);root[43]=0x20u;root[58]=0xf4u;root[59]=0x0fu;
    root[61]=4u;
    unsigned char *upper=media+(27u+0xff0u-2u)*SECTOR;
    memcpy(upper,".          ",11);upper[11]=0x10;upper[26]=0xf0;upper[27]=0x0f;
    memcpy(upper+32,"..         ",11);upper[43]=0x10;
    memset(media+(27u+0xff4u-2u)*SECTOR,0x31,SECTOR);
    memset(media+(27u+0xff5u-2u)*SECTOR,0x72,SECTOR);
    CHECK(core->probe(&host,&variant)==IFS_FS_OK && variant==12u);
    info.structure_bytes=sizeof(info);mounted=NULL;
    CHECK(core->mount(&host,&mounted,&info)==IFS_FS_OK);
    CHECK(volume_ops->check(mounted,0u,&errors)==IFS_FS_OK && errors==0u);
    CHECK(defrag->map(mounted,"/UPPER",0u,extents,4u,&extent_count)==IFS_FS_OK);
    CHECK(extent_count==1u && extents[0].length==1024u);
    CHECK(defrag->map(mounted,"/UPPER.BIN",0u,extents,4u,&extent_count)==IFS_FS_OK);
    CHECK(extent_count==1u && extents[0].length==1024u);
    void *file_handle=NULL;uint32_t got=0;unsigned char last_byte=0;
    CHECK(handles->open(mounted,"/UPPER.BIN",IFS_FS_OPEN_READ,&file_handle)==IFS_FS_OK);
    CHECK(handles->pread(mounted,file_handle,1023u,&last_byte,1u,&got)==IFS_FS_OK && got==1u && last_byte==0x72u);
    CHECK(handles->close(mounted,file_handle)==IFS_FS_OK);
    IfsFsAllocationRangeV2 upper_ranges[4]={0};
    uint32_t upper_count=0;
    CHECK(allocation->map(mounted,(27u+0xff4u-2u)*SECTOR,
                          upper_ranges,4u,&upper_count)==IFS_FS_OK);
    CHECK(upper_count && upper_ranges[0].state==IFS_FS_SPACE_ALLOCATED &&
          upper_ranges[0].length==1024u);
    void *upper_plan=NULL;
    CHECK(defrag->plan(mounted,"/",0u,&upper_plan)==IFS_FS_OK && upper_plan);
    defrag->release_plan(mounted,upper_plan);
    CHECK(core->unmount(mounted)==IFS_FS_OK);
    puts("FAT12-STRICT-COMMON-V2-NATIVE-ROUNDTRIP-PASS");
    return 0;
}

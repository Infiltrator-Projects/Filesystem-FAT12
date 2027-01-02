/* SPDX-License-Identifier: GPL-3.0-or-later
 * Infiltrator FAT12 provider. Multiple isolated leases per
 * standalone module: caller must ensure exclusive media ownership. Common V2
 * rejects overlapping operations with BUSY. A .so is not a Linux VFS mount or EFI driver.
 * Common exposes the one filesystem interface including formatting.
 */
#include "fat12_portable_module.h"
#include "filesystem_partition_provider_v2.h"
#include "fat12_native.h"
#include "fat12_classic_module.h"
#include "infiltratr/filesystem_module_v2.h"
#include "infiltratr/filesystem_media_v2.h"
#include "infiltratr/filesystem_deleted_v2.h"
#include "infiltratr/filesystem_format_choices_v2.h"
#include <string.h>
#include <stdatomic.h>
#include "fat12_metadata.h"

/* The native engine has one active image and shared scratch/IO state.
 * Enforce exclusion inside the V2 provider, not merely in its callers.
 * A reentrant host callback must receive BUSY rather than deadlocking
 * or replacing the device while a transfer is in progress. */
static atomic_flag v2_operation_gate=ATOMIC_FLAG_INIT;
static void fat_load_default(void);
static void fat_load_volume(void *token);
static int fat_begin_mount(const IfsFsHostRuntimeV2 *host);
static void fat_save_current(void);
static int v2_enter_operation(void)
{
    if(atomic_flag_test_and_set_explicit(&v2_operation_gate,memory_order_acquire))return 0;
    fat_load_default();return 1;
}
static int v2_enter_volume(void *token)
{
    if(atomic_flag_test_and_set_explicit(&v2_operation_gate,memory_order_acquire))return 0;
    fat_load_volume(token);return 1;
}
static int v2_leave_operation(int rc)
{
    fat_save_current();
    atomic_flag_clear_explicit(&v2_operation_gate,memory_order_release);
    return rc;
}


/* Source-owned FAT12 internal allocation-chain accessor. */
static int fat12_closedir(NativeDirectory *dir);
extern DWORD fat12_next_cluster(NativeFile *file, DWORD cluster);


#define REQUIRED_FS FS_FAT12
#define FS_ID "fat12"

static IfsFat12Io device;
static NativeVolume volume;
/* Operation-local read-ahead of the native allocation table. Do not retain
 * speculative data across a lease switch, a detach or a direct media write.
 * A failed speculative read falls back to the exact requested sector. */
#define FAT_READ_AHEAD_SECTORS 8u
static uint8_t fat_read_ahead[FAT_READ_AHEAD_SECTORS*4096u];
static NativeSector fat_read_ahead_first;
static UINT fat_read_ahead_count;
static int common_read_failure=IFS_FS_OK;
static int allocation_verified;

static int selected;
static int bound;
static uint16_t short_codepage=437u;
static int32_t fat_civil_offset_minutes;
static uint32_t fat_repair_copy;
/* Original DOS naming is the default. VFAT is an explicit per-lease policy. */
static uint32_t fat_allow_vfat;
int fat12_allow_vfat(void){return fat_allow_vfat!=0u;}
static int format_preview;
static int preview_boot_seen;
static uint8_t preview_boot[512];
/* Non-NULL only while the exclusive formatter defers publishing a BPB. */
static uint8_t *format_boot_target;
static int format_boot_captured;
/* A bounded, mount-local sequential directory cursor. Never retain a
 * FAT12 directory across a media mutation or a native detach. */
static NativeDirectory listing_dir;
static char listing_path[4096];
static IfsFat12Entry listing_entry;
static uint32_t listing_index;
static int listing_open,listing_valid,listing_have_entry,listing_end;
static void listing_reset(void)
{
    if(listing_open)(void)fat12_closedir(&listing_dir);
    listing_open=listing_valid=listing_have_entry=listing_end=0;
    listing_index=0u;
}
static int sector_valid(void)
{
    return device.read_at && device.write_at && device.flush &&
           device.fat_timestamp &&
           device.sector_bytes >= 512u && device.sector_bytes <= 4096u &&
           (device.sector_bytes & (device.sector_bytes - 1u)) == 0u &&
           device.partition_bytes >= 16u * device.sector_bytes &&
           device.partition_bytes % device.sector_bytes == 0u &&
           device.partition_bytes / device.sector_bytes <= UINT32_MAX;
}
static int io_valid(uint64_t sector, UINT count)
{
    uint64_t n = (uint64_t)count * device.sector_bytes;
    return bound && sector_valid() && count &&
           sector <= device.partition_bytes / device.sector_bytes &&
           n <= device.partition_bytes - sector * device.sector_bytes &&
           n <= UINT32_MAX;
}
NativeDriveStatus disk_initialize(BYTE pdrv)
{
    return pdrv == 0 && bound && sector_valid() ? 0 : STA_NOINIT;
}
NativeDriveStatus disk_status(BYTE pdrv)
{
    return disk_initialize(pdrv);
}
NativeTransferResult disk_read(BYTE pdrv, BYTE *dst, NativeSector sector, UINT count)
{
    if (pdrv || !dst || !io_valid((uint64_t)sector, count))
        return RES_PARERR;
    /* Formatting a partition-relative SFD should never read existing media.
     * Abort the dry-run if a future engine change violates that assumption. */
    if (format_preview) return RES_ERROR;
    if(selected && count==1u && sector>=volume.fatbase &&
       sector-volume.fatbase<volume.fsize){
        if(fat_read_ahead_count && sector>=fat_read_ahead_first &&
           sector-fat_read_ahead_first<fat_read_ahead_count){
            memcpy(dst,fat_read_ahead+(size_t)(sector-fat_read_ahead_first)*device.sector_bytes,device.sector_bytes);
            return RES_OK;
        }
        UINT span=(UINT)(volume.fsize-(sector-volume.fatbase));
        if(span>FAT_READ_AHEAD_SECTORS)span=FAT_READ_AHEAD_SECTORS;
        int previous=common_read_failure;
        fat_read_ahead_count=0;
        if(io_valid(sector,span) && device.read_at(device.user,(uint64_t)sector*device.sector_bytes,
           fat_read_ahead,span*device.sector_bytes)==0){
            fat_read_ahead_first=sector;fat_read_ahead_count=span;
            memcpy(dst,fat_read_ahead,device.sector_bytes);return RES_OK;
        }
        common_read_failure=previous; /* an optional read-ahead is not an I/O failure for the requested sector */
    }
    return device.read_at(device.user, (uint64_t)sector*device.sector_bytes,
                          dst, count*device.sector_bytes) == 0 ?
           RES_OK : RES_ERROR;
}
NativeTransferResult disk_write(BYTE pdrv, const BYTE *src, NativeSector sector, UINT count)
{
    if (pdrv || !src || !io_valid((uint64_t)sector, count))
        return RES_PARERR;
    if (format_preview) {
        if (sector==0) {
            for (unsigned i=0;i<sizeof preview_boot;++i) preview_boot[i]=src[i];
            preview_boot_seen=1;
        }
        return RES_OK;
    }
    if(format_boot_target && sector==0){
        if(count!=1u)return RES_PARERR;
        memcpy(format_boot_target,src,device.sector_bytes);format_boot_captured=1;
        return RES_OK;
    }
    fat_read_ahead_count=0;allocation_verified=0;
    /* A failed or partial native write can also change directory data. */
    listing_valid=0;
    return device.write_at(device.user, (uint64_t)sector*device.sector_bytes,
                           src, count*device.sector_bytes) == 0 ?
           RES_OK : RES_ERROR;
}
NativeTransferResult disk_ioctl(BYTE pdrv, BYTE command, void *out)
{
    if (pdrv || !bound || !sector_valid()) return RES_PARERR;
    switch (command) {
    case CTRL_SYNC:
        if (format_preview) return RES_OK;
        return device.flush(device.user) == 0 ? RES_OK : RES_ERROR;
    case GET_SECTOR_COUNT:
        if (!out) return RES_PARERR;
        *(NativeSector *)out = (NativeSector)(device.partition_bytes/device.sector_bytes);
        return RES_OK;
    case GET_SECTOR_SIZE:
        if (!out) return RES_PARERR;
        *(WORD *)out = (WORD)device.sector_bytes;
        return RES_OK;
    case GET_BLOCK_SIZE:
        if (!out) return RES_PARERR;
        *(DWORD *)out = 1u;
        return RES_OK;
    default: return RES_PARERR;
    }
}
DWORD get_fattime(void)
{
    return bound && device.fat_timestamp ?
           (DWORD)device.fat_timestamp(device.user) : 0u;
}
#include "fat12_native.inc"

static int mounted_bounds_valid(void)
{
    uint8_t bpb[4096];
    uint64_t sectors,limit=device.partition_bytes/device.sector_bytes;
    uint64_t data_end;
    if ((uint64_t)volume.volbase>=limit ||
        volume.fatbase<volume.volbase || volume.dirbase<=volume.fatbase ||
        volume.database<=volume.dirbase ||
        disk_read(0,bpb,volume.volbase,1)!=RES_OK) return 0;
    sectors=(uint64_t)bpb[19] | (uint64_t)bpb[20]<<8;
    if(!sectors && !bpb[11] && !bpb[12]){
        IfsClassicFatIo io={device.read_at,device.user,device.partition_bytes};
        IfsClassicFatVolume g;
        if(ifs_classic_fat_probe_dos1(&io,&g)==0)
            return volume.volbase==0 && volume.n_fatent==g.cluster_count+2u &&
                volume.database==g.data_offset/512u && volume.fatbase==g.fat_offset/512u &&
                volume.dirbase==g.root_offset/512u;
    }
    if (!sectors)
        sectors=(uint64_t)bpb[32] | (uint64_t)bpb[33]<<8 |
                (uint64_t)bpb[34]<<16 | (uint64_t)bpb[35]<<24;
    if (!sectors || sectors>limit-(uint64_t)volume.volbase) return 0;
    data_end=(uint64_t)volume.database +
             (uint64_t)(volume.n_fatent-2u)*volume.csize;
    return data_end<=(uint64_t)volume.volbase+sectors;
}
static int attach(const IfsFat12Io *io)
{
    fat_read_ahead_count=0;allocation_verified=0;
    if (bound || selected || !io) return -1;
    device = *io;
    bound = 1;
    if (!sector_valid() || fat12_setcp(short_codepage)!=FR_OK ||
        fat12_mount(&volume, "0:", 1) != FR_OK ||
        volume.fs_type != REQUIRED_FS || volume.n_fatent<3u ||
        !mounted_bounds_valid() ||
        volume.n_fatent-2u>=4085u) {
        (void)fat12_mount(0, "0:", 0);
        bound = 0;
        return -1;
    }
    selected = 1;
    return 0;
}
static int detach(void)
{
    fat_read_ahead_count=0;allocation_verified=0;
    if (!selected) return -1;
    listing_reset();
    if (fat12_mount(0, "0:", 0) != FR_OK) return -1;
    selected = 0;
    bound = 0;
    return 0;
}
/* Translate the native engine's result at the provider boundary. FR_DENIED
 * is ambiguous (permissions, nonempty directory, or a full directory);
 * only an observed short write or clipped seek is definitely NO_SPACE. */
static int fat_status(NativeStatus result)
{
    switch(result) {
    case FR_OK: return IFS_FS_OK;
    case FR_NO_FILE: case FR_NO_PATH: return IFS_FS_NOT_FOUND;
    case FR_EXIST: return IFS_FS_EXISTS;
    case FR_INVALID_NAME: case FR_INVALID_PARAMETER:
        return IFS_FS_INVALID;
    case FR_DENIED: case FR_WRITE_PROTECTED: return IFS_FS_ACCESS;
    case FR_NOT_ENOUGH_CORE: return IFS_FS_NO_MEMORY;
    case FR_LOCKED: case FR_TOO_MANY_OPEN_FILES: return IFS_FS_BUSY;
    case FR_INT_ERR: return IFS_FS_CORRUPT;
    default: return IFS_FS_IO_ERROR;
    }
}
static int create_file(const char *path)
{
    NativeFile f;
    if (!selected || !path) return IFS_FS_INVALID;
    NativeStatus result=fat12_open(&f,path,FA_WRITE|FA_CREATE_NEW);
    if (result!=FR_OK) return fat_status(result);
    return fat_status(fat12_close(&f));
}
static int file_read(const char *path,uint32_t offset,void *buffer,uint32_t n)
{
    NativeFile f;
    UINT got=0;
    if (!selected || !path || (!buffer && n)) return IFS_FS_INVALID;
    NativeStatus result=fat12_open(&f,path,FA_READ);
    if (result!=FR_OK) return fat_status(result);
    int rc=IFS_FS_OK;
    if (offset>fat12_size(&f) || n>fat12_size(&f)-(NativeLength)offset)
        rc=IFS_FS_INVALID;
    else if ((result=fat12_lseek(&f,(NativeLength)offset))!=FR_OK)
        rc=fat_status(result);
    else if (n) {
        result=fat12_read(&f,buffer,n,&got);
        rc=result!=FR_OK?fat_status(result):
           (got==n?IFS_FS_OK:IFS_FS_CORRUPT);
    }
    result=fat12_close(&f);
    if (result!=FR_OK && rc==IFS_FS_OK) rc=fat_status(result);
    return rc;
}
/* A contiguous-run hint avoids fragmenting new files when a suitable
 * free run exists. Mode zero never allocates or exposes old disk data.
 * Actual growth still goes through the native zero-filling seek/write
 * path. A lack of a contiguous run is not a failure on fragmented media. */
/* Reject impossible growth before allocating a gap or changing the
 * existing payload. The engine's free-cluster count is maintained by its
 * allocator and this check runs under the exclusive provider gate. */
static int growth_capacity(NativeFile *file,NativeLength end)
{
    if(end<=fat12_size(file))return IFS_FS_OK;
    uint64_t unit=(uint64_t)volume.csize*device.sector_bytes;
    if(!unit)return IFS_FS_CORRUPT;
    uint64_t old=((uint64_t)fat12_size(file)+unit-1u)/unit;
    uint64_t need=((uint64_t)end+unit-1u)/unit;
    if(need<=old)return IFS_FS_OK;
    DWORD free_clusters=0;NativeVolume *fs=NULL;
    NativeStatus fr=fat12_getfree("0:",&free_clusters,&fs);
    if(fr!=FR_OK)return fat_status(fr);
    if(fs!=&volume)return IFS_FS_CORRUPT;
    return need-old>free_clusters?IFS_FS_NO_SPACE:IFS_FS_OK;
}

/* A clean allocator shortfall is recoverable. Roll back a speculative
 * gap or unused extension while the engine remains usable. A transport
 * failure instead faults the lease: further writes must not be attempted
 * against uncertain durability. */
static NativeStatus rollback_growth(NativeFile *file,NativeLength keep)
{
    if(fat12_size(file)<=keep)return FR_OK;
    NativeStatus fr=fat12_lseek(file,keep);
    if(fr==FR_OK && fat12_tell(file)!=keep)return FR_INT_ERR;
    if(fr==FR_OK)fr=fat12_truncate(file);
    if(fr==FR_OK)fr=fat12_sync(file);
    return fr;
}

static NativeStatus prefer_contiguous(NativeFile *f,NativeLength end)
{
    uint32_t unit=(uint32_t)volume.csize*device.sector_bytes;
    if(!unit || fat12_size(f) || end<=unit)return FR_OK;
    NativeStatus fr=fat12_expand(f,end,0);
    return fr==FR_DENIED?FR_OK:fr;
}
static int file_write(const char *path,uint32_t offset,const void *buffer,uint32_t n)
{
    NativeFile f;
    UINT written=0;
    if (!selected || !path || (!buffer && n) || n>UINT32_MAX-offset)
        return IFS_FS_INVALID;
    NativeStatus result=fat12_open(&f,path,FA_WRITE|FA_OPEN_EXISTING);
    if (result!=FR_OK) return fat_status(result);
    /* A zero-length write validates the open but must not allocate a gap,
     * extend the file, change timestamps or consume free clusters. */
    if(!n)return fat_status(fat12_close(&f));
    NativeLength original=fat12_size(&f);
    /* A full volume can clip a successful seek or short-write. Report
     * exhaustion distinctly and never write at a clipped file offset. */
    int rc=growth_capacity(&f,(NativeLength)offset+n);
    if(rc==IFS_FS_OK)rc=fat_status(prefer_contiguous(&f,(NativeLength)offset+n));
    if(rc==IFS_FS_OK)rc=fat_status(fat12_lseek(&f,(NativeLength)offset));
    if (rc==IFS_FS_OK && fat12_tell(&f)!=(NativeLength)offset)
        rc=IFS_FS_NO_SPACE;
    if (rc==IFS_FS_OK && n) {
        result=fat12_write(&f,buffer,n,&written);
        rc=result!=FR_OK?fat_status(result):
           (written==n?IFS_FS_OK:IFS_FS_NO_SPACE);
    }
    if(rc==IFS_FS_NO_SPACE && fat12_size(&f)>original){
        NativeStatus undone=rollback_growth(&f,original);
        if(undone!=FR_OK)rc=fat_status(undone);
    }
    if (rc==IFS_FS_OK) rc=fat_status(fat12_sync(&f));
    result=fat12_close(&f);
    /* A failed close may mean a partially committed write, even when
     * the original operation stopped for lack of space. */
    if (result!=FR_OK) rc=fat_status(result);
    return rc;
}
static int file_truncate(const char *path,uint32_t bytes)
{
    NativeFile f;
    if (!selected || !path) return IFS_FS_INVALID;
    NativeStatus result=fat12_open(&f,path,FA_WRITE|FA_OPEN_EXISTING);
    if (result!=FR_OK) return fat_status(result);
    NativeLength original=fat12_size(&f);
    int rc=growth_capacity(&f,(NativeLength)bytes);
    if(rc==IFS_FS_OK)rc=fat_status(prefer_contiguous(&f,(NativeLength)bytes));
    if(rc==IFS_FS_OK)rc=fat_status(fat12_lseek(&f,(NativeLength)bytes));
    if (rc==IFS_FS_OK && fat12_tell(&f)!=(NativeLength)bytes) rc=IFS_FS_NO_SPACE;
    if (rc==IFS_FS_OK) rc=fat_status(fat12_truncate(&f));
    if(rc==IFS_FS_NO_SPACE && fat12_size(&f)>original){
        NativeStatus undone=rollback_growth(&f,original);
        if(undone!=FR_OK)rc=fat_status(undone);
    }
    if (rc==IFS_FS_OK) rc=fat_status(fat12_sync(&f));
    result=fat12_close(&f);
    if (result!=FR_OK) rc=fat_status(result);
    return rc;
}
static int make_dir(const char *path)
{ return selected && path?fat_status(fat12_mkdir(path)):IFS_FS_INVALID; }
static int remove_path(const char *path)
{ return selected && path?fat_status(fat12_unlink(path)):IFS_FS_INVALID; }
/* Reject moving a FAT directory under its own descendants.
 * Follow the destination parent's on-media '..' chain by cluster identity;
 * comparing path strings would miss short-name aliases and case differences.
 * Refuse malformed chains and excessive path lengths rather than mutating. */
static int rename_directory_safe(const char *from,const char *to)
{
    NativeInfo source_info;
    NativeDirectory source_dir,parent_dir;
    DWORD source_cluster,parent_cluster;
    char parent[4096];
    uint8_t sector[4096];
    unsigned length=0,last_separator=0,has_separator=0;
    NativeStatus fr=fat12_stat(from,&source_info);
    if(fr!=FR_OK)return fat_status(fr);
    if(!(source_info.fattrib & AM_DIR))return IFS_FS_OK;
    fr=fat12_opendir(&source_dir,from);
    if(fr!=FR_OK)return fat_status(fr);
    source_cluster=source_dir.obj.sclust;
    fr=fat12_closedir(&source_dir);
    if(fr!=FR_OK)return fat_status(fr);
    if(source_cluster<2u || source_cluster>=volume.n_fatent)return IFS_FS_CORRUPT;
    while (to[length]) {
        if (length+1u>=sizeof parent) return IFS_FS_INVALID;
        if (to[length]=='/' || to[length]=='\\') {
            last_separator=length;
            has_separator=1;
        }
        ++length;
    }
    if (has_separator) {
        unsigned count=last_separator+1u;
        for(unsigned i=0;i<count;++i) parent[i]=to[i];
        parent[count]='\0';
    } else {
        /* A path without a separator is relative to volume zero's root. */
        parent[0]='/'; parent[1]='\0';
    }
    fr=fat12_opendir(&parent_dir,parent);
    if(fr!=FR_OK)return fat_status(fr);
    parent_cluster=parent_dir.obj.sclust;
    fr=fat12_closedir(&parent_dir);
    if(fr!=FR_OK)return fat_status(fr);
    for(DWORD steps=0;parent_cluster!=0u && steps<volume.n_fatent;++steps) {
        NativeSector first_sector;
        if(parent_cluster==source_cluster)return IFS_FS_INVALID;
        if(parent_cluster<2u || parent_cluster>=volume.n_fatent)return IFS_FS_CORRUPT;
        first_sector=volume.database+(NativeSector)(parent_cluster-2u)*volume.csize;
        if(disk_read(0,sector,first_sector,1)!=RES_OK)return IFS_FS_IO_ERROR;
        if(sector[0]!='.' || sector[1]!=' ' || !(sector[11]&AM_DIR) ||
           sector[32]!='.' || sector[33]!='.' || sector[34]!=' ' ||
           !(sector[43]&AM_DIR) || sector[20] || sector[21] ||
           sector[52] || sector[53] ||
           ((DWORD)sector[26] | (DWORD)sector[27]<<8)!=parent_cluster)
            return IFS_FS_CORRUPT;
        parent_cluster=(DWORD)sector[58] | (DWORD)sector[59]<<8;
    }
    return parent_cluster==0u?IFS_FS_OK:IFS_FS_CORRUPT;
}
static int rename_path(const char *from,const char *to) {
    if(!selected || !from || !to)return IFS_FS_INVALID;
    int rc=rename_directory_safe(from,to);
    return rc==IFS_FS_OK?fat_status(fat12_rename(from,to)):rc;
}
static void copy_name(char out[768],const char *in)
{
    unsigned i=0;
    while (i<767u && in[i]) {out[i]=in[i];++i;}
    out[i]='\0';
}
static int stat_path(const char *path, IfsFat12Entry *out)
{
    NativeInfo i;
    if (!selected || !path || !out || fat12_stat(path,&i)!=FR_OK) return -1;
    copy_name(out->name,i.fname);
    out->bytes=(uint32_t)i.fsize;
    out->attributes=i.fattrib;
    return 0;
}
/* Common V2 exposes indexed enumeration. Keep the actual native cursor
 * rather than scanning entries 0..N for every index. Same-index retries
 * (e.g. a larger output buffer) return the cached record. Backward
 * seeks, path changes, writes and unmounts reset the cursor. */
static int nth_dir_entry(const char *path,uint32_t nth,IfsFat12Entry *out)
{
    NativeInfo i;
    if(!selected || !path || !out)return -1;
    if(!listing_valid || strcmp(path,listing_path) ||
       (listing_have_entry && nth<listing_index)){
        listing_reset();
        size_t len=strlen(path);
        if(len>=sizeof listing_path || fat12_opendir(&listing_dir,path)!=FR_OK)return -1;
        memcpy(listing_path,path,len+1u);
        listing_open=listing_valid=1;
    }
    if(listing_have_entry && nth==listing_index){*out=listing_entry;return 0;}
    if(listing_end)return 1;
    for(;;){
        if(fat12_readdir(&listing_dir,&i)!=FR_OK){listing_reset();return -1;}
        if(!i.fname[0]){listing_end=1;return 1;}
        if(listing_have_entry)++listing_index;
        listing_have_entry=1;
        copy_name(listing_entry.name,i.fname);
        listing_entry.bytes=(uint32_t)i.fsize;
        listing_entry.attributes=i.fattrib;
        if(listing_index==nth){*out=listing_entry;return 0;}
    }
}
static uint16_t boot16(unsigned offset)
{
    return (uint16_t)((uint16_t)preview_boot[offset] |
                      (uint16_t)preview_boot[offset+1u]<<8);
}
static uint32_t boot32(unsigned offset)
{
    return (uint32_t)boot16(offset) | (uint32_t)boot16(offset+2u)<<16;
}
static int preview_matches_format(void)
{
    uint64_t sectors=boot16(19u), root_sectors, overhead, clusters;
    unsigned bytes=boot16(11u), sectors_per_cluster=preview_boot[13u];
    unsigned reserved=boot16(14u), fats=preview_boot[16u];
    unsigned roots=boot16(17u), fat_sectors=boot16(22u);
    if (!preview_boot_seen || preview_boot[510]!=0x55u || preview_boot[511]!=0xaau ||
        bytes!=device.sector_bytes || !sectors_per_cluster ||
        (sectors_per_cluster & (sectors_per_cluster-1u)) ||
        reserved!=1u || (uint64_t)bytes*sectors_per_cluster>65536u ||
        !fats || !roots || !fat_sectors) return 0;
    if (!sectors) sectors=boot32(32u);
    root_sectors=((uint64_t)roots*32u+bytes-1u)/bytes;
    overhead=(uint64_t)reserved+(uint64_t)fats*fat_sectors+root_sectors;
    if (sectors<=overhead || sectors>device.partition_bytes/bytes) return 0;
    clusters=(sectors-overhead)/sectors_per_cluster;
    return clusters>32u && clusters<4085u;
}
/* Determine the real allocation domain from the non-mutating formatter
 * preview, not from a nominal floppy or hard-disk size. Scan every data
 * allocation unit before destructive formatting; retry failed reads once
 * so transient transport failures do not immediately retire storage. */
static int format_scan_bad(const IfsFsHostRuntimeV2 *h,uint8_t **bad,
                           uint32_t *clusters,uint32_t *bad_count)
{
    const uint32_t sector=device.sector_bytes,unit=(uint32_t)preview_boot[13]*sector;
    uint32_t total=boot16(19);if(!total)total=boot32(32);
    const uint64_t base=((uint64_t)boot16(14)+(uint64_t)preview_boot[16]*boot16(22)+
        ((uint64_t)boot16(17)*32u+sector-1u)/sector)*sector;
    if(!unit || base>=(uint64_t)total*sector)return IFS_FS_CORRUPT;
    *clusters=(uint32_t)(((uint64_t)total*sector-base)/unit);
    *bad_count=0;
    uint8_t *bits=h->allocate(h->context,(*clusters+7u)/8u);
    uint8_t *scratch=h->allocate(h->context,unit);
    if(!bits || !scratch){
        if(bits)h->release(h->context,bits);
        if(scratch)h->release(h->context,scratch);
        return IFS_FS_NO_MEMORY;
    }
    memset(bits,0,(*clusters+7u)/8u);
    int rc=IFS_FS_OK;
    for(uint32_t n=0;n<*clusters;++n){
        if(h->cancelled && h->cancelled(h->context)){rc=IFS_FS_BUSY;break;}
        const uint64_t at=base+(uint64_t)n*unit;
        rc=ifs_fs_host_read_bytes_v2(h,at,scratch,unit);
        if(rc==IFS_FS_IO_ERROR)rc=ifs_fs_host_read_bytes_v2(h,at,scratch,unit);
        if(rc==IFS_FS_IO_ERROR){bits[n/8u]|=(uint8_t)(1u<<(n%8u));++*bad_count;rc=IFS_FS_OK;}
        if(rc!=IFS_FS_OK)break;
    }
    h->release(h->context,scratch);
    if(rc==IFS_FS_OK && *bad_count==*clusters)rc=IFS_FS_NO_SPACE;
    if(rc==IFS_FS_OK)*bad=bits;else h->release(h->context,bits);
    return rc;
}
/* The real formatter has written its new FATs and root but the boot
 * sector is still withheld. Encode every confirmed unreadable cluster
 * in every FAT copy, preserving its adjacent packed nibble, then flush
 * and read back the allocation tables before publishing the new BPB. */
static int format_mark_bad(const IfsFsHostRuntimeV2 *h,const uint8_t *bad,uint32_t clusters)
{
    const uint32_t sector=device.sector_bytes,span=boot16(22)*sector;
    const uint64_t base=(uint64_t)boot16(14)*sector;
    uint8_t *table=h->allocate(h->context,span);
    if(!table)return IFS_FS_NO_MEMORY;
    uint8_t verify[4096];int rc=IFS_FS_OK;
    for(uint32_t copy=0;copy<preview_boot[16];++copy){
        const uint64_t at=base+(uint64_t)copy*span;
        rc=ifs_fs_host_read_bytes_v2(h,at,table,span);if(rc!=IFS_FS_OK)break;
        for(uint32_t n=0;n<clusters;++n){
            if(!(bad[n/8u]&(1u<<(n%8u))))continue;
            uint32_t c=n+2u;
            uint32_t off=c+c/2u;
            if(off+2u>span){rc=IFS_FS_CORRUPT;goto done;}
            uint32_t old=fat12_meta_u16(table+off);
            fat12_meta_p16(table+off,c&1u?(old&15u)|0xff70u:(old&0xf000u)|0xff7u);
        }
        rc=ifs_fs_host_write_bytes_v2(h,at,table,span);if(rc!=IFS_FS_OK)break;
        if(h->flush(h->context)){rc=IFS_FS_IO_ERROR;break;}
        for(uint32_t off=0;off<span;off+=sector){
            rc=ifs_fs_host_read_bytes_v2(h,at+off,verify,sector);
            if(rc!=IFS_FS_OK)goto done;
            if(memcmp(verify,table+off,sector)){rc=IFS_FS_IO_ERROR;goto done;}
        }
    }
done:
    h->release(h->context,table);return rc;
}

static int format_volume(const IfsFat12Io *io,uint32_t cluster_bytes,const char *label,
                         uint32_t roots,uint32_t copies,uint32_t flags)
{
    uint8_t work[4096],boot_image[4096];
    uint8_t *bad=NULL;uint32_t clusters=0,bad_count=0;
    const IfsFsHostRuntimeV2 *h=io?io->user:NULL;
    int result=IFS_FS_IO_ERROR;
    NativeFormat options={FM_FAT|FM_SFD,(BYTE)(copies?copies:2u),1u,(UINT)(roots?roots:512u),0u};
    if (bound || selected) return IFS_FS_BUSY;
    if(!io || !h)return IFS_FS_INVALID;
    device=*io;
    bound=1;
    if (!sector_valid() || fat12_setcp(short_codepage)!=FR_OK) goto done;
    if (cluster_bytes && (cluster_bytes<device.sector_bytes ||
        cluster_bytes>65536u ||
        (cluster_bytes & (cluster_bytes-1u)))) goto done;
    /* Select the smallest valid allocation unit for the requested FAT
     * width and bounds. Each candidate is a pure
     * dry run: disk_read rejects all calls and disk_write records only the
     * proposed BPB. No media writes occur until width is independently
     * validated against FAT12's strict cluster-count boundary. */
    int preview_ok=0;
    uint32_t candidate=cluster_bytes;
    for (unsigned attempt=0;attempt<10u;++attempt) {
        options.au_size=candidate;
        preview_boot_seen=0;
        format_preview=1;
        if (fat12_mkfs("0:",&options,work,sizeof work)==FR_OK &&
            preview_matches_format() && (!roots || boot16(17u)==roots) &&
            (!copies || preview_boot[16u]==copies) &&
            (!cluster_bytes || (uint64_t)preview_boot[13u]*device.sector_bytes==cluster_bytes)) {
            preview_ok=1;
            break;
        }
        if (cluster_bytes) break;
        if (!candidate) candidate=device.sector_bytes;
        else {
            if (candidate>=65536u) break;
            candidate*=2u;
        }
    }
    if (!preview_ok){result=IFS_FS_UNSUPPORTED;goto done;}
    format_preview=0;
    if(flags&IFS_FS_FORMAT_SCAN_BAD_UNITS){
        result=format_scan_bad(h,&bad,&clusters,&bad_count);
        if(result!=IFS_FS_OK)goto done;
        result=IFS_FS_IO_ERROR;
    }
    /* Invalidate any old commit records before publishing a new BPB. A
     * failed reformat must never replay transactions from the old volume. */
    if(h->cancelled && h->cancelled(h->context)){result=IFS_FS_BUSY;goto done;}
    /* After preflight, invalidate the old BPB before replacing its FAT. */
    memset(work,0,device.sector_bytes);
    if(disk_write(0,work,0u,1u)!=RES_OK ||
       disk_write(0,work,1u,1u)!=RES_OK ||
       disk_write(0,work,2u,1u)!=RES_OK ||
       disk_ioctl(0,CTRL_SYNC,NULL)!=RES_OK)goto done;
    if(bad){format_boot_target=boot_image;format_boot_captured=0;}
    NativeStatus formatted=fat12_mkfs("0:",&options,work,sizeof work);
    format_boot_target=NULL;
    if(formatted!=FR_OK)goto done;
    if(bad){
        if(!format_boot_captured || memcmp(boot_image+11,preview_boot+11,25u)){
            result=IFS_FS_CORRUPT;goto done;
        }
        if(bad_count){result=format_mark_bad(h,bad,clusters);if(result!=IFS_FS_OK)goto done;}
        result=IFS_FS_IO_ERROR;
        if(disk_write(0,boot_image,0,1)!=RES_OK || disk_ioctl(0,CTRL_SYNC,NULL)!=RES_OK)goto done;
    }
    /* Confirm that the completed on-media result is the named variant. */
    if (fat12_mount(&volume,"0:",1)!=FR_OK || volume.fs_type!=REQUIRED_FS ||
        volume.n_fatent<3u || !mounted_bounds_valid())
        goto done;
    if (label && label[0] && fat12_setlabel(label)!=FR_OK) goto done;
    result=IFS_FS_OK;
done:
    format_preview=0;format_boot_target=NULL;format_boot_captured=0;
    if(bad)h->release(h->context,bad);
    (void)fat12_mount(0,"0:",0);
    bound=0;
    return result;
}
static int set_attributes(const char *path,uint8_t attributes,uint8_t mask)
{
    const uint8_t valid=AM_RDO|AM_HID|AM_SYS|AM_ARC;
    return selected && path && mask && !(mask & (uint8_t)~valid) &&
           !(attributes & (uint8_t)~valid) &&
           fat12_chmod(path,attributes,mask)==FR_OK?0:-1;
}
static int set_modified_time(const char *path,uint16_t date,uint16_t time)
{
    NativeInfo info={0};
    unsigned year=1980u+(date>>9),month=(date>>5)&15u,day=date&31u;
    unsigned hour=time>>11,minute=(time>>5)&63u,second=time&31u;
    static const uint8_t days[]={0u,31u,28u,31u,30u,31u,30u,31u,31u,30u,31u,30u,31u};
    unsigned max_day;
    if (!selected || !path || month<1u || month>12u || !day ||
        hour>23u || minute>59u || second>29u) return -1;
    max_day=days[month];
    if (month==2u && (year%4u==0u && (year%100u!=0u || year%400u==0u))) ++max_day;
    if (day>max_day) return -1;
    info.fdate=date; info.ftime=time;
    return fat12_utime(path,&info)==FR_OK?0:-1;
}
static int volume_space(uint64_t *total,uint64_t *free_bytes)
{
    NativeVolume *fs=0;
    DWORD free_clusters=0;
    if (!selected || !total || !free_bytes ||
        fat12_getfree("0:",&free_clusters,&fs)!=FR_OK || fs!=&volume ||
        volume.n_fatent<2u || free_clusters>volume.n_fatent-2u) return -1;
    *total=(uint64_t)(volume.n_fatent-2u)*volume.csize*device.sector_bytes;
    *free_bytes=(uint64_t)free_clusters*volume.csize*device.sector_bytes;
    return 0;
}
static int get_modified_time(const char *path,uint16_t *date,uint16_t *time)
{
    NativeInfo info;
    if (!selected || !path || !date || !time || fat12_stat(path,&info)!=FR_OK)
        return -1;
    *date=info.fdate;
    *time=info.ftime;
    return 0;
}
/* Common V2 is the only exported FAT12 filesystem interface.
 * The FAT12 integrity scanner validates geometry; one FAT12 engine owns
 * all mounts, file operations and formatting. No legacy API tables. */
/* Format probes also issue short byte reads, so every engine request must
 * pass through the bounded sector adapter required by the Common V2 host. */
static int common_read(void *context, uint64_t offset,
                       void *destination, uint32_t bytes);
/* Track host failures separately from malformed or foreign media. */
typedef struct {
    const IfsFsHostRuntimeV2 *host;
    int error;
} IfsFatV2ProbeIo;
static int common_probe_read(void *context, uint64_t at,
                             void *destination, uint32_t bytes)
{
    IfsFatV2ProbeIo *io=(IfsFatV2ProbeIo *)context;
    const int rc=ifs_fs_host_read_bytes_v2(io->host,at,destination,bytes);
    if(rc!=IFS_FS_OK)
        io->error=rc==IFS_FS_INVALID?IFS_FS_CORRUPT:rc;
    return rc==IFS_FS_OK?0:-1;
}
static int common_probe(const IfsFsHostRuntimeV2 *host,
                        uint32_t *detected_variant)
{
    IfsClassicFatIo input;
    IfsClassicFatVolume geometry;
    IfsFatV2ProbeIo probe_io={host,IFS_FS_OK};
    if (!detected_variant)
        return IFS_FS_INVALID;
    *detected_variant = 0u;
    if (!ifs_fs_host_v2_valid(host) || host->volume_bytes < 512u)
        return IFS_FS_INVALID;
    input.read_at = common_probe_read;
    input.context = &probe_io;
    input.device_bytes = host->volume_bytes;
    if (ifs_classic_fat_probe(&input, &geometry) != 0)
        return probe_io.error==IFS_FS_OK?IFS_FS_NOT_FOUND:probe_io.error;
    *detected_variant = 12u;
    return IFS_FS_OK;
}
static int guarded_common_probe(const IfsFsHostRuntimeV2 *host,
                        uint32_t *detected_variant)
{
    if (detected_variant) *detected_variant=0u;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(common_probe(host,detected_variant));
}

/* FAT12 converts media failures into NativeStatus; retain their originating V2
 * error so STAT never disguises a failed firmware read as a missing file. */

static int common_read(void *context, uint64_t offset,
                       void *destination, uint32_t bytes)
{
    const IfsFsHostRuntimeV2 *host = (const IfsFsHostRuntimeV2 *)context;
    const int result=ifs_fs_host_read_bytes_v2(host, offset, destination, bytes);
    if (result!=IFS_FS_OK && common_read_failure==IFS_FS_OK)
        common_read_failure=result==IFS_FS_INVALID?IFS_FS_CORRUPT:result;
    return result==IFS_FS_OK?0:-1;
}
static int common_write(void *context, uint64_t offset,
                        const void *source, uint32_t bytes)
{
    const IfsFsHostRuntimeV2 *host = (const IfsFsHostRuntimeV2 *)context;
    listing_valid=0;fat_read_ahead_count=0;allocation_verified=0;
    return ifs_fs_host_write_bytes_v2(host, offset, source, bytes)==IFS_FS_OK ? 0 : -1;
}
static int common_flush(void *context)
{
    const IfsFsHostRuntimeV2 *host = (const IfsFsHostRuntimeV2 *)context;
    return host->flush(host->context);
}
/* FAT stores civil time without a timezone. Common V2 provides Unix
 * epoch nanoseconds; the optional mount policy defines civil minus UTC.
 * Clamp to FAT's representable years and floor to its two-second tick.
 * Older hosts without a clock retain the documented 1980 fallback. */
static uint32_t common_timestamp(void *context)
{
    const IfsFsHostRuntimeV2 *host=context;
    const uint32_t epoch=(1u<<21)|(1u<<16);
    if (!host || !(host->capabilities&IFS_FS_HOST_CLOCK) || !host->realtime_ns)
        return epoch;
    const int64_t seconds=(int64_t)(host->realtime_ns(host->context)/UINT64_C(1000000000))+
        (int64_t)fat_civil_offset_minutes*60;
    if (seconds<INT64_C(315532800)) return epoch;
    if (seconds>=INT64_C(4354819200))
        return (127u<<25)|(12u<<21)|(31u<<16)|(23u<<11)|(59u<<5)|29u;
    uint32_t days=(uint32_t)(seconds/86400u);
    uint32_t year=1970u, month=1u, day_seconds=(uint32_t)(seconds%86400u);
    for (;;) {
        const uint32_t leap=(year%4u==0u && (year%100u!=0u || year%400u==0u));
        const uint32_t length=365u+leap;
        if (days<length) break;
        days-=length; ++year;
    }
    static const uint8_t month_days[]={31,28,31,30,31,30,31,31,30,31,30,31};
    for (;;) {
        const uint32_t leap=(year%4u==0u && (year%100u!=0u || year%400u==0u));
        const uint32_t length=month_days[month-1u]+(month==2u?leap:0u);
        if (days<length) break;
        days-=length; ++month;
    }
    return ((year-1980u)<<25)|(month<<21)|((days+1u)<<16)|
           ((day_seconds/3600u)<<11)|(((day_seconds/60u)%60u)<<5)|
           ((day_seconds%60u)/2u);
}
/* FAT does not store its OEM codepage. Select it from the optional
 * Common V2 host suffix, with CP437 as the documented legacy default.
 * No selection survives into a subsequent unrelated mount. */
static int common_select_codepage(const IfsFsHostRuntimeV2 *host,uint32_t *format_geometry)
{
    /* Canonical Common V2 provider options: four native-endian 32-bit
     * words (version 1, signed UTC offset minutes, 1-based repair FAT
     * copy or 0 for automatic, reserved zero). Copy the values; never
     * keep a borrowed options pointer as mutable provider state. */
    const void *data=NULL;uint32_t bytes=0,options[7]={0};
    int rc=ifs_fs_host_options_v2(host,FS_ID,&data,&bytes);
    int32_t offset=0;uint32_t copy=0,names=0;
    if(rc==IFS_FS_OK){
        if(bytes!=16u && (!format_geometry || bytes!=sizeof options))return IFS_FS_INVALID;
        memcpy(options,data,bytes);
        memcpy(&offset,&options[1],sizeof offset);copy=options[2];
        if((options[0]!=3u && (options[0]!=(bytes==16u?1u:2u) || options[3])) ||
           (options[0]==3u && (options[3]&~1u)) || offset< -1440 || offset>1440 || copy>4u)
            return IFS_FS_INVALID;
        names=options[0]==3u?options[3]:0u;
        if(bytes==sizeof options){
            /* Format-only configuration is validated against actual BPB
             * geometry before the first destructive write. Zero selects
             * the native default rather than silently rewriting a choice. */
            uint32_t unit=options[4],roots=options[5],copies=options[6];
            uint32_t sector=host->logical_sector_bytes;
            if((unit && (unit<sector || unit>65536u || (unit&(unit-1u)))) ||
               (roots && (roots>32768u || roots%(sector/32u))) || copies>4u)
                return IFS_FS_INVALID;
            format_geometry[0]=unit;format_geometry[1]=roots;format_geometry[2]=copies;
        }
    }else if(rc!=IFS_FS_NOT_FOUND)return rc;
    uint32_t page=ifs_fs_host_legacy_codepage_v2(host);
    if(!page)page=437u;
    if(page>UINT16_MAX || fat12_setcp((WORD)page)!=FR_OK)return IFS_FS_UNSUPPORTED;
    short_codepage=(uint16_t)page;
    fat_civil_offset_minutes=offset;fat_repair_copy=copy;fat_allow_vfat=names;
    return IFS_FS_OK;
}
static int common_format(const IfsFsHostRuntimeV2 *host, uint32_t variant,
                         const char *volume_label, uint32_t flags)
{
    IfsFat12Io io;
    if (!ifs_fs_host_v2_valid(host) || host->volume_bytes < 512u)
        return IFS_FS_INVALID;
    if ((host->capabilities & IFS_FS_HOST_READ_ONLY) ||
        !(host->capabilities & IFS_FS_HOST_EXCLUSIVE) ||
        !host->write_at || !host->flush)
        return IFS_FS_ACCESS;
    if (selected || bound) return IFS_FS_BUSY;
    if (flags&~IFS_FS_FORMAT_SCAN_BAD_UNITS) return IFS_FS_UNSUPPORTED;
    if (variant != 12u) return IFS_FS_UNSUPPORTED;
    uint32_t format_geometry[3]={0};
    int cp_rc=common_select_codepage(host,format_geometry);if(cp_rc!=IFS_FS_OK)return cp_rc;
    if (volume_label && volume_label[0]) {
        unsigned n=0u;
        while(n<=44u && volume_label[n]) ++n;
        if(n>44u) return IFS_FS_INVALID;
        if(fat12_ifs_validate_label(volume_label)!=FR_OK) return IFS_FS_INVALID;
    }
    /* Verified logical geometry is mandatory; never guess blank-media size. */
    const uint32_t sector_bytes=host->logical_sector_bytes;
    if (sector_bytes!=512u && sector_bytes!=1024u &&
        sector_bytes!=2048u && sector_bytes!=4096u)
        return IFS_FS_INVALID;
    io.user = (void *)host;
    io.partition_bytes = host->volume_bytes;
    io.sector_bytes = sector_bytes;
    io.read_at = common_read;
    io.write_at = common_write;
    io.flush = common_flush;
    io.fat_timestamp = common_timestamp;
    int format_rc=format_volume(&io,format_geometry[0],volume_label,format_geometry[1],format_geometry[2],flags);
    if(format_rc!=IFS_FS_OK)return format_rc;
    IfsClassicFatVolume geometry;
    IfsFatV2ProbeIo probe_io={host,IFS_FS_OK};
    IfsClassicFatIo input={common_probe_read,&probe_io,host->volume_bytes};
    if(ifs_classic_fat_probe(&input,&geometry)!=0)return IFS_FS_CORRUPT;
    return fat12_meta_validate_native_format(host,&geometry);
}
static int guarded_common_format(const IfsFsHostRuntimeV2 *host, uint32_t variant,
                         const char *volume_label, uint32_t flags)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(common_format(host,variant,volume_label,flags));
}

/* A Common session uses the one FAT12 engine directly.
 * Its media context is exclusive. Each active lease has its own saved
 * engine state and host I/O, selected by an opaque generation token. */
static struct {
    IfsFsHostRuntimeV2 host;
    uintptr_t serial;       /* Never recycle opaque Common mount handles. */
    uintptr_t active_handle;
    int mounted;
    int header_quarantine,repair_scope;
    int mutation_fault,boot_status_active;
    void *reloc_plan;
    uintptr_t reloc_token;
} common_session;
static void fat_reloc_discard(void);
static unsigned handle_count,dir_handle_count;

static int common_handle_writable(void)
{
    return common_session.mounted && !common_session.mutation_fault &&
           (!common_session.header_quarantine || common_session.repair_scope) &&
           !common_session.reloc_plan &&
           !(common_session.host.capabilities & IFS_FS_HOST_READ_ONLY) &&
           (common_session.host.capabilities & IFS_FS_HOST_EXCLUSIVE) &&
           common_session.host.write_at && common_session.host.flush;
}
static int common_writable(void)
{return !handle_count && common_handle_writable();}
static int common_guarded_write(void *context, uint64_t at,
                                const void *data, uint32_t length)
{
    const IfsFsHostRuntimeV2 *host = (const IfsFsHostRuntimeV2 *)context;
    if ((host->capabilities & IFS_FS_HOST_READ_ONLY) ||
        !(host->capabilities & IFS_FS_HOST_EXCLUSIVE) || !host->write_at ||
        (common_session.mounted && common_session.mutation_fault))
        return -1;
    int rc=common_write(context,at,data,length);
    if(rc && common_session.mounted)common_session.mutation_fault=1;
    return rc;
}
static int common_guarded_flush(void *context)
{
    const IfsFsHostRuntimeV2 *host = (const IfsFsHostRuntimeV2 *)context;
    if ((host->capabilities & IFS_FS_HOST_READ_ONLY) ||
        !(host->capabilities & IFS_FS_HOST_EXCLUSIVE))
        return 0;
    if(common_session.mounted && common_session.mutation_fault)return -1;
    int rc=host->flush?host->flush(host->context):-1;
    if(rc && common_session.mounted)common_session.mutation_fault=1;
    return rc;
}
static int common_session_valid(void *context)
{
    return common_session.mounted && !common_session.mutation_fault &&
           (!common_session.header_quarantine || common_session.repair_scope) &&
           common_session.active_handle != 0u &&
           (uintptr_t)context == common_session.active_handle;
}
/* Enforce volume-relative absolute paths, without traversal or FAT12 drive
 * prefixes. Reject malformed and overflowing names before filesystem I/O. */
static int common_path(const char *path, char translated[4096])
{
    unsigned i=0;
    if (!path || path[0]!='/') return IFS_FS_INVALID;
    translated[0]='0'; translated[1]=':';
    while (i<4093u && path[i]) {
        const unsigned char c=(unsigned char)path[i];
        if (c<32u || c==127u || c==':' || c=='\\')
            return IFS_FS_INVALID;
        if (c=='/' && i>0u && path[i-1u]=='/')
            return IFS_FS_INVALID;
        if (c=='.' && (i==1u || path[i-1u]=='/') &&
            (path[i+1u]=='/' || path[i+1u]=='\0' ||
             (path[i+1u]=='.' && (path[i+2u]=='/' ||
                                   path[i+2u]=='\0'))))
            return IFS_FS_INVALID;
        translated[i+2u]=(char)c;
        ++i;
    }
    if (path[i]) return IFS_FS_INVALID;
    translated[i+2u]='\0';
    return IFS_FS_OK;
}
/* Linux-compatible classic FAT boot status. Only use the reserved state
 * byte when an extended BPB explicitly identifies it. Preserve every
 * unrelated bit, and never update a read-only or nondurable lease. */
static int fat_boot_state(const IfsFsHostRuntimeV2 *h,int dirty)
{
    uint8_t bpb[2],b[3];
    int rc=ifs_fs_host_read_bytes_v2(h,11u,bpb,sizeof bpb);
    if(rc!=IFS_FS_OK)return rc;
    if(!bpb[0] && !bpb[1])return IFS_FS_OK; /* DOS 1.x bootstrap code */
    rc=ifs_fs_host_read_bytes_v2(h,36u,b,sizeof b);
    if(rc!=IFS_FS_OK)return rc;
    if(b[2]!=0x28u && b[2]!=0x29u)return IFS_FS_OK;
    uint8_t state=dirty?(uint8_t)(b[1]|1u):(uint8_t)(b[1]&~1u);
    if(state==b[1])return IFS_FS_OK;
    rc=ifs_fs_host_write_bytes_v2(h,37u,&state,1u);
    if(rc!=IFS_FS_OK)return rc;
    return h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK;
}

static int common_v2_check(void *context,uint32_t flags,uint64_t *errors);
/* Damaged primary headers must not turn a repairable filesystem into an
 * unrecognised volume. Quarantine ordinary operations until an explicit
 * repair completes and the caller remounts. Do not select data from a
 * secondary table merely because its header looks valid. */
static int primary_header_status(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,int *bad)
{
    uint8_t boot[512],raw[4];
    int rc=ifs_fs_host_read_bytes_v2(h,0,boot,sizeof boot);if(rc!=IFS_FS_OK)return rc;
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,raw,sizeof raw);if(rc!=IFS_FS_OK)return rc;
    uint8_t media=boot[21];
    if(!fat12_meta_u16(boot+11)){
        switch(g->total_sectors){
        case 320u:media=0xfeu;break;
        case 360u:media=0xfcu;break;
        case 640u:media=0xffu;break;
        case 720u:media=0xfdu;break;
        default:return IFS_FS_CORRUPT;
        }
    }
    *bad=raw[0]!=media || (raw[1]&15u)!=15u ||
         (((unsigned)raw[1]>>4)|((unsigned)raw[2]<<4))<0xff8u;
    return IFS_FS_OK;
}
static int common_mount(const IfsFsHostRuntimeV2 *host, void **context,
                        IfsFsVolumeInfoV2 *info)
{
    IfsClassicFatIo input;
    IfsClassicFatVolume geometry;
    IfsFatV2ProbeIo probe_io={host,IFS_FS_OK};
    IfsFat12Io io;
    uint64_t total=0, available=0;
    if (!ifs_fs_host_v2_valid(host) || !context || !info ||
        info->structure_bytes<sizeof(*info) || host->volume_bytes<512u)
        return IFS_FS_INVALID;
    *context=0;
    if (common_session.mounted || selected || bound ||
        common_session.serial == UINTPTR_MAX) return IFS_FS_BUSY;
    input.read_at=common_probe_read;
    input.context=&probe_io;
    input.device_bytes=host->volume_bytes;
    if (ifs_classic_fat_probe(&input,&geometry)!=0)
        return probe_io.error==IFS_FS_OK?IFS_FS_NOT_FOUND:probe_io.error;
    int cp_rc=common_select_codepage(host,NULL);if(cp_rc!=IFS_FS_OK)return cp_rc;
    int bad=0,header_rc=primary_header_status(host,&geometry,&bad);
    if(header_rc!=IFS_FS_OK)return header_rc;
    common_session.header_quarantine=bad;common_session.repair_scope=0;
    /* Common V2 hosts can omit later optional fields. Never read beyond
     * the caller's declared prefix; retain only bytes this session owns. */
    size_t host_bytes=host->structure_bytes<sizeof(common_session.host) ?
        host->structure_bytes : sizeof(common_session.host);
    memset(&common_session.host,0,sizeof(common_session.host));
    memcpy(&common_session.host,host,host_bytes);
    common_session.host.structure_bytes=(uint32_t)host_bytes;
    io.user=&common_session.host;
    io.partition_bytes=host->volume_bytes;
    io.sector_bytes=geometry.bytes_per_sector;
    io.read_at=common_read;
    io.write_at=common_guarded_write;
    io.flush=common_guarded_flush;
    io.fat_timestamp=common_timestamp;
    common_read_failure=IFS_FS_OK;
    if (attach(&io)!=0)
        return common_read_failure!=IFS_FS_OK ?
            common_read_failure:IFS_FS_CORRUPT;
    if (volume_space(&total,&available)!=0) {
        (void)detach();
        return common_read_failure!=IFS_FS_OK ?
            common_read_failure:IFS_FS_IO_ERROR;
    }
    common_session.boot_status_active=0;
    if(!bad && !(host->capabilities&IFS_FS_HOST_READ_ONLY) &&
       (host->capabilities&IFS_FS_HOST_EXCLUSIVE) &&
       (host->capabilities&IFS_FS_HOST_DURABLE) && host->write_at && host->flush){
        if(detach()!=0)return IFS_FS_IO_ERROR;
        int sr=fat_boot_state(&common_session.host,1);
        if(sr!=IFS_FS_OK || attach(&io)!=0)return sr!=IFS_FS_OK?sr:IFS_FS_IO_ERROR;
        common_session.boot_status_active=1;
    }
    common_session.active_handle=++common_session.serial;
    common_session.mounted=1;
    common_session.mutation_fault=0;
    info->variant=12u;
    info->max_name_bytes=765u; /* FAT LFN: 255 UTF-16 units, max 3 UTF-8 bytes each. */
    info->block_bytes=geometry.cluster_bytes;
    info->total_bytes=total;
    info->free_bytes=available;
    /* Opaque non-dereferenceable generation token. A stale caller must
     * never gain access to a subsequent volume, even if it remounts in the
     * same shared object. The single-session API remains non-concurrent. */
    *context=(void *)common_session.active_handle;
    return IFS_FS_OK;
}
static int guarded_common_mount(const IfsFsHostRuntimeV2 *host, void **context,
                        IfsFsVolumeInfoV2 *info)
{
    if (context) *context=NULL;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    int rc=fat_begin_mount(host);
    return v2_leave_operation(rc==IFS_FS_OK?common_mount(host,context,info):rc);
}

static int common_unmount(void *context)
{
    if(!common_session.mounted || !context ||
       (uintptr_t)context!=common_session.active_handle)return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    int fault=common_session.mutation_fault,clean=0;
    fat_reloc_discard();
    if(common_session.boot_status_active && !fault && selected){
        uint64_t errors=0;
        int rc=common_v2_check(context,0u,&errors);
        if(rc==IFS_FS_OK && !errors)clean=1;
        else if(rc==IFS_FS_IO_ERROR)fault=1;
        if(clean && common_guarded_flush(&common_session.host)!=0){clean=0;fault=1;}
    }
    if(selected && detach()!=0){clean=0;fault=1;}
    if(common_session.boot_status_active && clean && !fault &&
       fat_boot_state(&common_session.host,0)!=IFS_FS_OK)fault=1;
    common_session.boot_status_active=0;
    common_session.mounted=0;common_session.active_handle=0u;
    common_session.mutation_fault=0;
    return fault?IFS_FS_IO_ERROR:IFS_FS_OK;
}
static int guarded_common_unmount(void *context)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_unmount(context));
}

static int common_entry(IfsFsEntryV2 *out, const IfsFat12Entry *file_info,
                        int root)
{
    const char *source=root?"/":file_info->name;
    uint32_t length=0;
    if (!out || out->structure_bytes<sizeof(*out) || !out->name ||
        !out->name_capacity) return IFS_FS_INVALID;
    out->name_bytes=0u;
    while (source[length]) {
        if (length+1u>=out->name_capacity) return IFS_FS_NO_SPACE;
        ++length;
    }
    for (uint32_t i=0;i<=length;++i) out->name[i]=source[i];
    out->name_bytes=length;
    out->attributes=root?0u:file_info->attributes;
    out->size_bytes=root?0u:file_info->bytes;
    out->type=(root || (file_info->attributes & AM_DIR)) ?
              IFS_FS_ENTRY_DIRECTORY : IFS_FS_ENTRY_FILE;
    return IFS_FS_OK;
}
static int common_stat(void *context, const char *path, IfsFsEntryV2 *out)
{
    char p[4096];
    IfsFat12Entry entry;
    int rc;
    if (!common_session_valid(context)) return IFS_FS_INVALID;
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    if (p[2]=='/' && !p[3]) return common_entry(out, &entry, 1);
    common_read_failure=IFS_FS_OK;
    if (stat_path(p,&entry)!=0)
        return common_read_failure!=IFS_FS_OK ?
            common_read_failure:IFS_FS_NOT_FOUND;
    return common_entry(out,&entry,0);
}
static int guarded_common_stat(void *context, const char *path, IfsFsEntryV2 *out)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_stat(context,path,out));
}

static int common_directory_entry(void *context, const char *path,
                                  uint32_t index, IfsFsEntryV2 *out)
{
    char p[4096];
    IfsFat12Entry entry;
    int rc;
    if (!common_session_valid(context)) return IFS_FS_INVALID;
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    common_read_failure=IFS_FS_OK;
    rc=nth_dir_entry(p,index,&entry);
    if (rc==1) return IFS_FS_END;
    if (rc!=0) return common_read_failure!=IFS_FS_OK ?
        common_read_failure:IFS_FS_IO_ERROR;
    return common_entry(out,&entry,0);
}
static int guarded_common_directory_entry(void *context, const char *path,
                                  uint32_t index, IfsFsEntryV2 *out)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_directory_entry(context,path,index,out));
}

/* FAT stores access dates at day resolution. A successful data read on
 * an exclusive writable mount may update that date, but firmware,
 * read-only hosts, active relocation plans and hosts lacking a valid
 * clock must never acquire an implicit write side effect. */
static int fat_meta_encode(int64_t ns,WORD *date,WORD *time,BYTE *fraction);
static int common_record_access(const char *path)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    if (!common_handle_writable() || !(h->capabilities&IFS_FS_HOST_CLOCK) || !h->realtime_ns)
        return IFS_FS_OK;
    const uint64_t now=h->realtime_ns(h->context);
    WORD date=0,time=0; BYTE fraction=0;
    if (now>INT64_MAX || fat_meta_encode((int64_t)now,&date,&time,&fraction)!=IFS_FS_OK)
        return IFS_FS_OK;
    NativeInfo info={0};
    NativeStatus fr=fat12_stat(path,&info);
    if (fr!=FR_OK) return fat_status(fr);
    if (info.adate==date) return IFS_FS_OK;
    info.adate=date;
    return fat_status(fat12_ifs_utime(path,&info,4u));
}
static int common_file_read(void *context, const char *path, uint64_t offset,
                            void *destination, uint32_t length)
{
    char p[4096];
    int rc;
    if (!common_session_valid(context) || (!destination && length))
        return IFS_FS_INVALID;
    if (offset>UINT32_MAX || length>UINT32_MAX-offset)
        return IFS_FS_UNSUPPORTED; /* FAT12 on-media file offsets are 32-bit. */
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    common_read_failure=IFS_FS_OK;
    rc=file_read(p,(uint32_t)offset,destination,length);
    if (rc==IFS_FS_OK && length) rc=common_record_access(p);
    return rc!=IFS_FS_OK && common_read_failure!=IFS_FS_OK?
        common_read_failure:rc;
}
static int guarded_common_file_read(void *context, const char *path, uint64_t offset,
                            void *destination, uint32_t length)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_file_read(context,path,offset,destination,length));
}

static int common_file_write(void *context, const char *path, uint64_t offset,
                             const void *source, uint32_t length)
{
    char p[4096];
    int rc;
    if (!common_session_valid(context) || (!source && length))
        return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    if (!common_writable()) return IFS_FS_ACCESS;
    if (offset>UINT32_MAX || length>UINT32_MAX-offset)
        return IFS_FS_UNSUPPORTED;
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    common_read_failure=IFS_FS_OK;
    rc=file_write(p,(uint32_t)offset,source,length);
    return rc!=IFS_FS_OK && common_read_failure!=IFS_FS_OK?
        common_read_failure:rc;
}
static int guarded_common_file_write(void *context, const char *path, uint64_t offset,
                             const void *source, uint32_t length)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_file_write(context,path,offset,source,length));
}

static int common_create(void *context, const char *path, uint32_t type)
{
    char p[4096];
    int rc;
    if (!common_session_valid(context)) return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    if (!common_writable()) return IFS_FS_ACCESS;
    if (type!=IFS_FS_ENTRY_FILE && type!=IFS_FS_ENTRY_DIRECTORY)
        return IFS_FS_UNSUPPORTED;
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    if (!p[3]) return IFS_FS_INVALID; /* Never create the volume root. */
    common_read_failure=IFS_FS_OK;
    rc=type==IFS_FS_ENTRY_FILE?create_file(p):make_dir(p);
    return rc!=IFS_FS_OK && common_read_failure!=IFS_FS_OK?
        common_read_failure:rc;
}
static int guarded_common_create(void *context, const char *path, uint32_t type)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_create(context,path,type));
}

static int common_remove(void *context, const char *path)
{
    char p[4096];
    int rc;
    if (!common_session_valid(context)) return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    if (!common_writable()) return IFS_FS_ACCESS;
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    if (!p[3]) return IFS_FS_INVALID;
    common_read_failure=IFS_FS_OK;
    listing_reset();
    rc=remove_path(p);
    return rc!=IFS_FS_OK && common_read_failure!=IFS_FS_OK?
        common_read_failure:rc;
}
static int guarded_common_remove(void *context, const char *path)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_remove(context,path));
}

static int common_rename(void *context, const char *old_path,
                         const char *new_path)
{
    char old_p[4096],new_p[4096];
    int rc;
    if (!common_session_valid(context)) return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    if (!common_writable()) return IFS_FS_ACCESS;
    if ((rc=common_path(old_path,old_p))!=IFS_FS_OK) return rc;
    if ((rc=common_path(new_path,new_p))!=IFS_FS_OK) return rc;
    if (!old_p[3] || !new_p[3]) return IFS_FS_INVALID;
    common_read_failure=IFS_FS_OK;
    listing_reset();
    rc=rename_path(old_p,new_p);
    return rc!=IFS_FS_OK && common_read_failure!=IFS_FS_OK?
        common_read_failure:rc;
}
static int guarded_common_rename(void *context, const char *old_path,
                         const char *new_path)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_rename(context,old_path,new_path));
}

static int common_truncate(void *context, const char *path, uint64_t length)
{
    char p[4096];
    int rc;
    if (!common_session_valid(context)) return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    if (!common_writable()) return IFS_FS_ACCESS;
    if (length>UINT32_MAX) return IFS_FS_UNSUPPORTED;
    if ((rc=common_path(path,p))!=IFS_FS_OK) return rc;
    common_read_failure=IFS_FS_OK;
    rc=file_truncate(p,(uint32_t)length);
    return rc!=IFS_FS_OK && common_read_failure!=IFS_FS_OK?
        common_read_failure:rc;
}
static int guarded_common_truncate(void *context, const char *path, uint64_t length)
{
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_truncate(context,path,length));
}



#include "fat12_namespace.h"
static int common_check(void *context,uint32_t *errors)
{
    IfsClassicFatIo io;
    IfsClassicFatVolume geometry;
    if(!common_session_valid(context) || !errors) return IFS_FS_INVALID;
    io.read_at=common_read;
    io.context=&common_session.host;
    io.device_bytes=common_session.host.volume_bytes;
    if(ifs_classic_fat_probe(&io,&geometry)!=0)
        return IFS_FS_CORRUPT;
    return ifs_classic_fat_check(&io,&geometry,errors)==0 ?
           IFS_FS_OK:IFS_FS_IO_ERROR;
}


static int common_recover(void *context,uint32_t *repaired)
{
    IfsClassicFatIo io;
    IfsClassicFatVolume geometry;
    int result;
    if(!common_session_valid(context) || !repaired) return IFS_FS_INVALID;
    if(handle_count)return IFS_FS_BUSY;
    if(!common_writable()) return IFS_FS_ACCESS;
    io.read_at=common_read;
    io.context=&common_session.host;
    io.device_bytes=common_session.host.volume_bytes;
    if(ifs_classic_fat_probe(&io,&geometry)!=0)
        return IFS_FS_CORRUPT;
    if(fat_repair_copy>geometry.fat_copies)return IFS_FS_INVALID;
    IfsFat12Io transport=device;
    if(detach()!=0)return IFS_FS_IO_ERROR;
    result=ifs_classic_fat_repair_mirrors(
        &io,&geometry,common_write,
        common_flush,repaired,fat_repair_copy);
    if(result<0 || attach(&transport)!=0){
        common_session.mutation_fault=1;
        return IFS_FS_IO_ERROR;
    }
    return result==0 ? IFS_FS_OK :
           result==1 ? IFS_FS_CORRUPT :
           result==2 ? IFS_FS_UNSUPPORTED : IFS_FS_IO_ERROR;
}

/* Every public filesystem operation is now a direct Common V2 callback.
 * All original FAT12 operations and allocation checks are retained. */
/* Expose only independently qualified mounted-volume operations. */
/* Reuse the mounted FAT12 engine's authoritative allocation accounting.
 * Do not infer free space from the partition size or parse the FAT again. */
static int v2_query_volume(void *mounted, IfsFsVolumeInfoV2 *info)
{
    uint64_t total = 0u, free_bytes = 0u;
    if (!common_session_valid(mounted) || !info ||
        info->structure_bytes < sizeof(*info)) return IFS_FS_INVALID;
    if (volume_space(&total, &free_bytes) != 0) return IFS_FS_IO_ERROR;
    info->variant = 12u;
    info->max_name_bytes = 765u;
    info->block_bytes = (uint32_t)volume.csize * device.sector_bytes;
    info->total_bytes = total;
    info->free_bytes = free_bytes;
    return IFS_FS_OK;
}
static int guarded_v2_query_volume(void *mounted, IfsFsVolumeInfoV2 *info)
{
    if (!v2_enter_volume(mounted)) return IFS_FS_BUSY;
    return v2_leave_operation(v2_query_volume(mounted,info));
}

static int common_v2_sync(void *volume)
{
    if (!common_session_valid(volume)) return IFS_FS_INVALID;
    if (!common_session.host.flush) return IFS_FS_OK; /* read-only */
    return common_session.host.flush(common_session.host.context) == 0 ?
           IFS_FS_OK : IFS_FS_IO_ERROR;
}
static int guarded_common_v2_sync(void *volume)
{
    if (!v2_enter_volume(volume)) return IFS_FS_BUSY;
    return v2_leave_operation(common_v2_sync(volume));
}

static int common_v2_check(void *volume, uint32_t flags, uint64_t *errors)
{
    uint32_t count = 0;
    int status;
    if (!errors) return IFS_FS_INVALID;
    if (flags) return IFS_FS_UNSUPPORTED;
    status = common_check(volume, &count);
    if(status!=IFS_FS_OK)return status;
    *errors=count;
    return count?IFS_FS_OK:ns_scan(volume,0,errors);
}
static int guarded_common_v2_check(void *volume, uint32_t flags, uint64_t *errors)
{
    if (errors) *errors=0u;
    if (!v2_enter_volume(volume)) return IFS_FS_BUSY;
    common_session.repair_scope=1;
    int rc=common_v2_check(volume,flags,errors);
    common_session.repair_scope=0;
    return v2_leave_operation(rc);
}

static int common_v2_repair(void *volume, uint32_t flags, uint64_t *repaired)
{
    uint32_t count = 0;
    int status;
    if (!repaired) return IFS_FS_INVALID;
    *repaired=0u;
    if (flags) return IFS_FS_UNSUPPORTED;
    status = common_recover(volume, &count);
    if (status == IFS_FS_OK) *repaired = count;
    return status;
}
static int fr_repair_chains(void *context,uint64_t *repaired);
static int fr_recover_foreign(void *context,const IfsClassicFatVolume *g,uint64_t *repaired);
static int fr_geometry(const IfsFsHostRuntimeV2 *h,IfsClassicFatVolume *g);
static int guarded_common_v2_repair(void *volume, uint32_t flags, uint64_t *repaired)
{
    if (repaired) *repaired=0u;
    if (!v2_enter_volume(volume)) return IFS_FS_BUSY;
    common_session.repair_scope=1;
    int rc=common_v2_repair(volume,flags,repaired);
    if(!flags && !fat_repair_copy && repaired && common_session_valid(volume) && common_writable() &&
       (rc==IFS_FS_CORRUPT || rc==IFS_FS_UNSUPPORTED))
        rc=fr_repair_chains(volume,repaired);
    if(rc==IFS_FS_OK && !flags && repaired){
        uint64_t fixed=0,remaining=0;
        rc=ns_scan(volume,1,&fixed);
        if(rc==IFS_FS_OK){*repaired+=fixed;rc=common_v2_check(volume,0,&remaining);}
        if(rc==IFS_FS_OK && remaining){
            IfsClassicFatVolume g;uint64_t salvaged=0u;
            rc=fr_geometry(&common_session.host,&g);
            if(rc==IFS_FS_OK)rc=fr_recover_foreign(volume,&g,&salvaged);
            if(rc==IFS_FS_OK){*repaired+=salvaged;rc=common_v2_check(volume,0,&remaining);}
            if(rc==IFS_FS_OK && remaining)rc=IFS_FS_CORRUPT;
        }
    }
    common_session.repair_scope=0;
    return v2_leave_operation(rc);
}

static int v2_label(void *mounted, char *out, uint32_t capacity, uint32_t *bytes)
{
    if (!common_session_valid(mounted) || !out || !capacity || !bytes)
        return IFS_FS_INVALID;

    /* FAT12 converts the FAT label to UTF-8. Eleven characters fit even
     * when every character requires the maximum UTF-8 width. */
    char label[64] = {0};
    if (fat12_getlabel("0:", label, NULL) != FR_OK)
        return IFS_FS_IO_ERROR;
    const size_t length = strlen(label);
    if (length >= capacity)
        return IFS_FS_NO_SPACE;
    memcpy(out, label, length + 1);
    *bytes = (uint32_t)length;
    return IFS_FS_OK;
}
static int guarded_v2_label(void *mounted, char *out, uint32_t capacity, uint32_t *bytes)
{
    if (bytes) *bytes=0u;
    if (!v2_enter_volume(mounted)) return IFS_FS_BUSY;
    return v2_leave_operation(v2_label(mounted,out,capacity,bytes));
}

/* FAT volume labels occupy an OEM-encoded, 11-byte root-directory entry.
 * Let the existing native engine perform conversion, case folding and
 * allocation. Reject controls and drive prefixes before it can parse a
 * truncated name or switch logical drives. The engine synchronises the extended BPB when present. */
static int v2_set_label(void *mounted,const char *label)
{
    if (!v2_enter_volume(mounted)) return IFS_FS_BUSY;
    if (!common_session_valid(mounted) || !label)
        return v2_leave_operation(IFS_FS_INVALID);
    if(handle_count)return v2_leave_operation(IFS_FS_BUSY);
    if (!common_writable()) return v2_leave_operation(IFS_FS_ACCESS);
    uint32_t n=0u;
    while (n<=44u && label[n]) {
        unsigned char c=(unsigned char)label[n++];
        if (c<32u || c==127u || c==':')
            return v2_leave_operation(IFS_FS_INVALID);
    }
    if (n>44u) return v2_leave_operation(IFS_FS_INVALID);
    NativeStatus rc=fat12_setlabel(label);
    if (rc==FR_OK) return v2_leave_operation(IFS_FS_OK);
    if (rc==FR_INVALID_NAME || rc==FR_INVALID_PARAMETER)
        return v2_leave_operation(IFS_FS_INVALID);
    if (rc==FR_DENIED) return v2_leave_operation(IFS_FS_NO_SPACE);
    if (rc==FR_WRITE_PROTECTED) return v2_leave_operation(IFS_FS_ACCESS);
    if (rc==FR_INT_ERR) return v2_leave_operation(IFS_FS_CORRUPT);
    return v2_leave_operation(IFS_FS_IO_ERROR);
}

__attribute__((used,section(".ifsmeta")))
static const char common_v2_identity[]="IFS-MODULE:fat12:common2";
static int guarded_fr_resize(void *context,uint64_t bytes,uint32_t flags);
static int guarded_fr_trim(void *context,uint64_t at,uint64_t length);
static int guarded_fr_scrub(void *context,uint32_t flags,uint64_t *errors);
static int guarded_fr_retire(const IfsFsMediaTargetV2 *target,uint64_t at,uint64_t length);
static int guarded_du_next(void *,const char *,uint64_t,IfsFsDeletedEntryV2 *);
static int guarded_du_restore(void *,const char *,uint64_t,uint32_t,const char *,uint32_t,uint64_t *);
static const IfsFsDeletedRecoveryOpsV2 common_v2_volume={
    .inodes.names.identity.media={
    .volume={.header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsDeletedRecoveryOpsV2),
             IFS_FS_GROUP_VOLUME,0u,
             IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_LABEL_GET|IFS_FS_VOLUME_LABEL_SET|IFS_FS_VOLUME_SYNC|IFS_FS_VOLUME_CHECK|
             IFS_FS_VOLUME_REPAIR|IFS_FS_VOLUME_SCRUB|IFS_FS_VOLUME_TRIM|IFS_FS_VOLUME_RESIZE|IFS_FS_VOLUME_FORMAT},
    .label=guarded_v2_label,.set_label=v2_set_label,
    .query=guarded_v2_query_volume,
    .sync=guarded_common_v2_sync,
    .check=guarded_common_v2_check,
    .repair=guarded_common_v2_repair,
    .scrub=guarded_fr_scrub,.trim=guarded_fr_trim,.resize=guarded_fr_resize,
    .format=guarded_common_format},
    .media_abi=IFS_FS_GROUP_ABI_V2,.media_capabilities=IFS_FS_MEDIA_RETIRE,
    .retire=guarded_fr_retire},
    .deleted_abi=IFS_FS_GROUP_ABI_V2,.next=guarded_du_next,.restore=guarded_du_restore
};
/* One native FAT12 CORE engine implements both the on-media file namespace
 * and mounted volume lifetime. There is no historic ABI pointer or fallback. */
#include "filesystem_identity_v2.h"

/* The data cluster count determines the width. A printable FAT label is not
 * evidence. */
static int identify_format_v2(const IfsFsHostRuntimeV2 *h)
{
    uint8_t b[512];
    int rc = ifs_id_read(h, 0u, b, sizeof b);
    if (rc) return rc;
    /* DOS 1.x has no BPB. Require the bootstrap, exact floppy size and
     * reserved FAT entries. Leave the rest of either copy to validation. */
    if (!ifs_id_le16(b+11) && (b[0] == 0xe9 || (b[0] == 0xeb && b[2] == 0x90))) {
        for (unsigned i = 11; i < 28; ++i) if (b[i]) return IFS_FS_NOT_FOUND;
        static const struct { uint16_t sectors; uint8_t media, span; } disks[] = {
            {320, 0xfe, 1}, {360, 0xfc, 2}, {640, 0xff, 1}, {720, 0xfd, 2}
        };
        for (unsigned i = 0; i < 4; ++i) {
            if (h->volume_bytes != 512u*disks[i].sectors) continue;
            for (unsigned j = 0; j < 2; ++j) {
                rc = ifs_id_read(h, 512u*(1u+j*disks[i].span), b, 3);
                if (rc) return rc;
                if (b[0] == disks[i].media && (b[1] & 15u) == 15u &&
                    (ifs_id_le16(b+1) >> 4) >= 0xff8u) return IFS_FS_OK;
            }
        }
        return IFS_FS_NOT_FOUND;
    }
    if (b[510] != 0x55 || b[511] != 0xaa || (b[21] != 0xf0 && b[21] < 0xf8) ||
        ifs_id_bytes(b+3, "NTFS    ", 8) || ifs_id_bytes(b+3, "EXFAT   ", 8))
        return IFS_FS_NOT_FOUND;
    const uint32_t bytes = ifs_id_le16(b+11), sectors = b[13], reserved = ifs_id_le16(b+14);
    const uint32_t copies = b[16], roots = ifs_id_le16(b+17), small_fat = ifs_id_le16(b+22);
    if (bytes < 512 || bytes > 4096 || (bytes & (bytes-1)) || !sectors ||
        (sectors & (sectors-1)) || !reserved || !copies) return IFS_FS_NOT_FOUND;
    const uint64_t total = ifs_id_le16(b+19) ? ifs_id_le16(b+19) : ifs_id_le32(b+32);
    const uint64_t fat = small_fat ? small_fat : ifs_id_le32(b+36);
    const uint64_t meta = reserved + copies * fat + (roots*32u + bytes-1u)/bytes;
    if (!fat || total <= meta) return IFS_FS_NOT_FOUND;
    const uint64_t clusters = (total - meta) / sectors;
    if (!clusters) return IFS_FS_NOT_FOUND;
    return roots && small_fat && clusters < 4085u ? IFS_FS_OK : IFS_FS_NOT_FOUND;
}

static const IfsFsIdentityCoreV2 common_v2_core = {
    {
        .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsIdentityCoreV2),
                 IFS_FS_GROUP_CORE,0u,
                 IFS_FS_CORE_PROBE|IFS_FS_CORE_MOUNT|IFS_FS_CORE_STAT|
                 IFS_FS_CORE_LIST|IFS_FS_CORE_READ|IFS_FS_CORE_WRITE|
                 IFS_FS_CORE_CREATE|IFS_FS_CORE_REMOVE|IFS_FS_CORE_RENAME|
                 IFS_FS_CORE_TRUNCATE},
        .probe=guarded_common_probe,
        .mount=guarded_common_mount,
        .unmount=guarded_common_unmount,
        .stat=guarded_common_stat,
        .directory_entry=guarded_common_directory_entry,
        .read=guarded_common_file_read,
        .write=guarded_common_file_write,
        .create=guarded_common_create,
        .remove=guarded_common_remove,
        .rename=guarded_common_rename,
        .truncate=guarded_common_truncate
    },
    IFS_FS_IDENTITY_TAG_V2, identify_format_v2
};
/* Common V2 read-only DEFRAG MAP. A native FAT12 NativeFile determines the
 * authoritative first cluster; its own get_fat() follows allocated blocks.
 * Validate the complete chain before accepting a map, including clusters
 * outside a requested page, and never return success on a broken FAT chain.
 */
/* Directory sizes are not stored in FAT directory entries. Open the
 * directory with FAT12 and walk the native cluster chain to EOC; do not
 * guess its allocation from its entry count. "/" retains the existing
 * whole-volume allocation-map contract. Every non-root directory map is
 * validated through the terminal FAT link even when the caller's page
 * fills early, so loops and truncated chains cannot yield a short pass. */
static int common_v2_directory_map(const char *path,uint64_t first,
                                    IfsFsExtentV2 *out,uint32_t capacity,
                                    uint32_t *written)
{
    NativeDirectory dir;
    NativeStatus opened=fat12_opendir(&dir,path);
    if(opened!=FR_OK)return fat_status(opened);
    NativeFile table={0};
    table.obj.fs=&volume;
    DWORD cluster=dir.obj.sclust,previous=0u;
    const uint64_t unit=(uint64_t)volume.csize*device.sector_bytes;
    uint64_t seen=0u;
    uint32_t count=0u;
    int result=IFS_FS_CORRUPT;
    if(!unit || volume.n_fatent<3u)goto done;
    for(uint32_t i=0u;i<volume.n_fatent-2u;++i) {
        if(common_session.host.cancelled &&
           common_session.host.cancelled(common_session.host.context)){
            result=IFS_FS_BUSY;goto done;
        }
        if(cluster<2u || cluster>=volume.n_fatent)
            goto done;
        const uint64_t physical=((uint64_t)volume.database+
            (uint64_t)(cluster-2u)*volume.csize)*device.sector_bytes;
        if(physical>device.partition_bytes ||
           unit>device.partition_bytes-physical)goto done;
        if(!i || cluster!=previous+1u){
            if(seen>=first && count<capacity){
                out[count++]=(IfsFsExtentV2){
                    .logical_offset=(uint64_t)i*unit,
                    .physical_offset=physical,.length=unit};
            }
            ++seen;
        }else if(seen>first && seen-first<=count)out[count-1u].length+=unit;
        previous=cluster;
        DWORD next=fat12_next_cluster(&table,cluster);
        if(next==UINT32_MAX){result=IFS_FS_IO_ERROR;goto done;}
        if(next>=0xff8u && next<=0xfffu){
            result=count?IFS_FS_OK:IFS_FS_END;goto done;
        }
        if(next<2u || next>=volume.n_fatent)goto done;
        cluster=next;
    }
done:
    if(fat12_closedir(&dir)!=FR_OK)result=IFS_FS_IO_ERROR;
    *written=result==IFS_FS_OK?count:0u;
    return result;
}

static int common_v2_extent_map(void *context,const char *path,
                                uint64_t first_extent,IfsFsExtentV2 *out,
                                uint32_t capacity,uint32_t *written)
{
    char native_path[4096];
    NativeFile file;
    uint64_t file_size,unit,clusters,extents_seen=0u;
    uint32_t count=0u;
    DWORD current,next,previous=0u;
    int result;
    NativeStatus opened;
    if(!written || !out || !capacity || !common_session_valid(context))
        return IFS_FS_INVALID;
    *written=0u;
    result=common_path(path,native_path);
    if(result!=IFS_FS_OK)return result;
    if(native_path[2]=='/' && !native_path[3]){
        /* "/" requests the volume's allocated-data run map, not a file
         * chain. The native FAT walker supplies authoritative allocations. */
        NativeFile table={0};
        table.obj.fs=&volume;
        uint64_t seen=0u, begin=0u, bytes=0u;
        uint32_t mapped=0u;
        const uint64_t allocation_unit=
            (uint64_t)volume.csize*device.sector_bytes;
        if(!allocation_unit || volume.n_fatent<3u)return IFS_FS_CORRUPT;
        for(uint32_t cluster=2u;cluster<volume.n_fatent;++cluster){
            const DWORD value=fat12_next_cluster(&table,cluster);
            if(value==UINT32_MAX || value==1u){
                *written=0u;
                return value==UINT32_MAX?IFS_FS_IO_ERROR:IFS_FS_CORRUPT;
            }
            if(value && !bytes)
                begin=(uint64_t)(cluster-2u)*allocation_unit;
            if(value)
                bytes+=allocation_unit;
            if((!value || cluster+1u==volume.n_fatent) && bytes){
                if(seen>=first_extent && mapped<capacity){
                    const uint64_t physical=
                        (uint64_t)volume.database*device.sector_bytes+begin;
                    if(physical>device.partition_bytes ||
                       bytes>device.partition_bytes-physical){
                        *written=0u;
                        return IFS_FS_CORRUPT;
                    }
                    out[mapped++]=(IfsFsExtentV2){
                        .logical_offset=begin,.physical_offset=physical,
                        .length=bytes,.flags=0u,.reserved=0u};
                }
                ++seen;
                bytes=0u;
                if(mapped==capacity)break;
            }
        }
        *written=mapped;
        return mapped?IFS_FS_OK:IFS_FS_END;
    }
    opened=fat12_open(&file,native_path,FA_READ);
    if(opened==FR_NO_FILE || opened==FR_NO_PATH || opened==FR_DENIED)
        return common_v2_directory_map(native_path,first_extent,out,capacity,written);
    if(opened==FR_INVALID_NAME)return IFS_FS_INVALID;
    if(opened!=FR_OK)return IFS_FS_IO_ERROR;
    result=IFS_FS_OK;
    unit=(uint64_t)volume.csize*device.sector_bytes;
    file_size=(uint64_t)fat12_size(&file);
    if(!unit || !volume.csize || file_size>UINT32_MAX ||
       volume.n_fatent<3u){result=IFS_FS_CORRUPT;goto done;}
    if(!file_size){
        result=file.obj.sclust?IFS_FS_CORRUPT:IFS_FS_END;
        goto done;
    }
    clusters=(file_size+unit-1u)/unit;
    current=file.obj.sclust;
    if(clusters>volume.n_fatent-2u || current<2u ||
       current>=volume.n_fatent){result=IFS_FS_CORRUPT;goto done;}
    for(uint64_t i=0u;i<clusters;++i){
        const uint64_t logical=i*unit;
        const uint64_t length=file_size-logical<unit?
            file_size-logical:unit;
        const uint64_t sector=(uint64_t)volume.database+
            (uint64_t)(current-2u)*volume.csize;
        const uint64_t physical=sector*device.sector_bytes;
        if(sector>=device.partition_bytes/device.sector_bytes ||
           physical>device.partition_bytes ||
           length>device.partition_bytes-physical){
            result=IFS_FS_CORRUPT;goto done;
        }
        if(!i || current!=previous+1u){
            /* Extent indices, not allocation-cluster indices. */
            if(extents_seen>=first_extent && count<capacity){
                out[count]=(IfsFsExtentV2){
                    .logical_offset=logical,.physical_offset=physical,
                    .length=length,.flags=0u,.reserved=0u
                };
                ++count;
            }
            ++extents_seen;
        }else if(extents_seen>first_extent &&
                  extents_seen-first_extent<=count){
            out[count-1u].length+=length;
        }
        previous=current;
        next=fat12_next_cluster(&file,current);
        if(next==UINT32_MAX){result=IFS_FS_IO_ERROR;goto done;}
        if(i+1u<clusters){
            if(next<2u || next>=volume.n_fatent || next>=0xff8u){
                result=IFS_FS_CORRUPT;goto done;
            }
            current=next;
        }else if(next<0xff8u || next>0xfffu){
            result=IFS_FS_CORRUPT;goto done;
        }
    }
    result=count?IFS_FS_OK:IFS_FS_END;
done:
    if(fat12_close(&file)!=FR_OK)result=IFS_FS_IO_ERROR;
    if(result!=IFS_FS_OK)count=0u;
    *written=count;
    return result;
}
static int guarded_common_v2_extent_map(void *context,const char *path,
                                uint64_t first_extent,IfsFsExtentV2 *out,
                                uint32_t capacity,uint32_t *written)
{
    if (written) *written=0u;
    if (!v2_enter_volume(context)) return IFS_FS_BUSY;
    return v2_leave_operation(common_v2_extent_map(context,path,first_extent,out,capacity,written));
}

/* Partition-wide allocation map: native FAT entries are authoritative;
 * reserved sectors and geometry tail are not free clusters. Check the
 * volume before publishing any page and reject invalid cluster links.
 * No allocation map is inferred from the root directory or file extents.
 */
static int common_allocation_map(void *context,uint64_t first,
                                 IfsFsAllocationRangeV2 *out,uint32_t capacity,
                                 uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0u;
    if(!common_session_valid(context)||!out||!capacity||capacity>64u)
        return IFS_FS_INVALID;
    const uint64_t limit=common_session.host.volume_bytes;
    if(first>limit)return IFS_FS_INVALID;
    const uint64_t unit=(uint64_t)volume.csize*device.sector_bytes;
    const uint64_t base=(uint64_t)volume.database*device.sector_bytes;
    if(!unit||volume.n_fatent<3u||base>limit||
       (uint64_t)(volume.n_fatent-2u)>(limit-base)/unit)
        return IFS_FS_CORRUPT;
    const uint64_t data_end=base+(uint64_t)(volume.n_fatent-2u)*unit;
    if(!first || !allocation_verified || !(common_session.host.capabilities&IFS_FS_HOST_EXCLUSIVE)){
        uint64_t errors=0u;
        int rc=common_v2_check(context,0u,&errors);
        if(rc!=IFS_FS_OK){allocation_verified=0;return rc;}
        if(errors){allocation_verified=0;return IFS_FS_CORRUPT;}
        allocation_verified=1;
    }
    if(first==limit)return IFS_FS_END;
    NativeFile table={0};table.obj.fs=&volume;
    IfsFsAllocationRangeV2 page[64]={{0}};
    uint64_t at=first;
    uint32_t count=0u,scanned=0u;
    while(at<limit && scanned<65536u) {
        if(common_session.host.cancelled &&
           common_session.host.cancelled(common_session.host.context))
            return IFS_FS_BUSY;
        uint64_t end;uint32_t state;
        if(at<base) {
            end=base;state=IFS_FS_SPACE_RESERVED;
        } else if(at>=data_end) {
            end=limit;state=IFS_FS_SPACE_RESERVED;
        } else {
            uint32_t cluster=2u+(uint32_t)((at-base)/unit);
            DWORD value=fat12_next_cluster(&table,cluster);
            if(value==UINT32_MAX)return IFS_FS_IO_ERROR;
            if(value==1u || (value>=volume.n_fatent && value<0xff0u))
                return IFS_FS_CORRUPT;
            state=!value?IFS_FS_SPACE_FREE:
                value>=volume.n_fatent && value>=0xff0u && value<=0xff7u?IFS_FS_SPACE_RESERVED:
                IFS_FS_SPACE_ALLOCATED;
            end=base+(uint64_t)(cluster-1u)*unit;
        }
        if(count && page[count-1u].state==state)page[count-1u].length+=end-at;
        else {
            if(count==capacity)break;
            page[count++]=(IfsFsAllocationRangeV2){
                .physical_offset=at,.length=end-at,.state=state};
        }
        at=end;++scanned;
    }
    memcpy(out,page,count*sizeof(*page));
    *written=count;return IFS_FS_OK;
}
static int guarded_common_allocation_map(void *context,uint64_t first,
                                 IfsFsAllocationRangeV2 *out,uint32_t capacity,
                                 uint32_t *written)
{
    if(written)*written=0u;
    if(!v2_enter_volume(context))return IFS_FS_BUSY;
    return v2_leave_operation(common_allocation_map(context,first,out,capacity,written));
}
static const IfsFsAllocationOpsV2 common_allocation={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsAllocationOpsV2),
             IFS_FS_GROUP_ALLOCATION,0u,IFS_FS_ALLOCATION_MAP},
    .map=guarded_common_allocation_map
};

#include "fat12_relocation.h"
#include "fat12_repair.h"
#include "fat12_resize.h"
#include "fat12_deleted.h"
static const IfsFsDefragOpsV2 common_v2_defrag={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsDefragOpsV2),
             IFS_FS_GROUP_DEFRAG,0u,IFS_FS_DEFRAG_ALL},
    .map=guarded_common_v2_extent_map,
    .plan=guarded_fr_plan,.execute=guarded_fr_execute,.verify=guarded_fr_verify,
    .recover=guarded_fr_recover,.release_plan=guarded_fr_release
};

/* FAT12 supports power-of-two allocation units through 64 KiB. The
 * Common V2 profile advertises the largest whole-MiB default volume below
 * the 4085-cluster boundary; the native format preview checks exact BPB
 * geometry including reserved sectors, FAT copies and root directory. */
static int default_format_profile(IfsFsFormatProfileV2 *p)
{
    if(!p || p->structure_bytes<sizeof(*p))return IFS_FS_INVALID;
    *p=(IfsFsFormatProfileV2){
        .structure_bytes=sizeof(*p), .flags=IFS_FS_FORMAT_REQUIRE_CHECK|IFS_FS_FORMAT_ACCEPTS_LABEL,
        .format_variant=12u, .probe_variant=12u,
        .layout=IFS_FS_LAYOUT_MULTI_EXTENT,
        .minimum_bytes=131ull*512u, /* 33 clusters, default root and reserved region */
        .recommended_bytes=1474560u, /* original 1.44 MiB floppy */
        .maximum_bytes=255ull*1024u*1024u
    };
    return IFS_FS_OK;
}
static int fat_format_choice(uint32_t index,IfsFsFormatChoiceV2 *choice)
{
    if(!choice || choice->structure_bytes<sizeof(*choice))return IFS_FS_INVALID;
    if(index)return IFS_FS_END;
    *choice=(IfsFsFormatChoiceV2){.structure_bytes=sizeof(*choice),
        .supported_format_flags=IFS_FS_FORMAT_SCAN_BAD_UNITS,
        .alternate_probe_variant=12u,.profile={.structure_bytes=sizeof(IfsFsFormatProfileV2)}};
    int rc=default_format_profile(&choice->profile);
    if(rc==IFS_FS_OK)memcpy(choice->name,"FAT12 native geometry",sizeof("FAT12 native geometry"));
    return rc;
}
static const IfsFsFormatChoicesOpsV2 format_profile_ops={
    .base={.header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsFormatChoicesOpsV2),
             IFS_FS_GROUP_FORMAT_PROFILE,0u,IFS_FS_FORMAT_PROFILE_DEFAULT},
    .get_default=default_format_profile},.get_choice=fat_format_choice
};
/* Classic FAT stores civil timestamps, not POSIX ownership or change time.
 * Apply the same civil-time offset as common_timestamp; zero marks an absent
 * creation/access date. DOS attributes are returned without fabricated mode,
 * uid or gid. Creation precision is 10 ms, modification 2 s, access one day. */
static int fat_meta_leap(unsigned y)
{
    return y%4u==0u && (y%100u!=0u || y%400u==0u);
}
static unsigned fat_meta_month_days(unsigned y,unsigned m)
{
    static const unsigned days[]={31,28,31,30,31,30,31,31,30,31,30,31};
    return days[m-1u]+(m==2u && fat_meta_leap(y));
}
static int64_t fat_meta_decode(WORD date,WORD time,BYTE fraction)
{
    unsigned y=1980u+(date>>9),m=(date>>5)&15u,d=date&31u;
    unsigned h=time>>11,min=(time>>5)&63u,s=(time&31u)*2u;
    if(!date || !m || m>12u || !d || d>fat_meta_month_days(y,m) ||
       h>23u || min>59u || s>58u || fraction>199u) return 0;
    uint64_t days=0;
    for(unsigned i=1970u;i<y;++i)days+=365u+fat_meta_leap(i);
    for(unsigned i=1u;i<m;++i)days+=fat_meta_month_days(y,i);
    days+=d-1u;
    return (int64_t)((days*86400u+h*3600u+min*60u+s)*UINT64_C(1000000000)
                      +(uint64_t)fraction*UINT64_C(10000000))-
        (int64_t)fat_civil_offset_minutes*INT64_C(60000000000);
}
static int fat_meta_encode(int64_t ns,WORD *date,WORD *time,BYTE *fraction)
{
    const int64_t delta=(int64_t)fat_civil_offset_minutes*INT64_C(60000000000);
    if(ns<INT64_C(315532800000000000)-delta || ns>=INT64_C(4354819200000000000)-delta)
        return IFS_FS_INVALID;
    ns+=delta;
    uint64_t sec=(uint64_t)ns/UINT64_C(1000000000);
    unsigned days=(unsigned)(sec/86400u),tod=(unsigned)(sec%86400u);
    unsigned y=1970u,m=1u;
    while(days>=365u+(unsigned)fat_meta_leap(y))
        {days-=365u+(unsigned)fat_meta_leap(y);++y;}
    while(days>=fat_meta_month_days(y,m))
        {days-=fat_meta_month_days(y,m);++m;}
    *date=(WORD)(((y-1980u)<<9)|(m<<5)|(days+1u));
    *time=(WORD)(((tod/3600u)<<11)|(((tod/60u)%60u)<<5)|((tod%60u)/2u));
    *fraction=(BYTE)((tod%2u)*100u+((uint64_t)ns%UINT64_C(1000000000))/UINT64_C(10000000));
    return IFS_FS_OK;
}
static int fat_metadata_get(void *ctx,const char *path,IfsFsMetadataV2 *out)
{
    char p[4096];NativeInfo info={0};int rc;
    if(!out || out->structure_bytes<sizeof(*out))return IFS_FS_INVALID;
    if(!v2_enter_volume(ctx))return IFS_FS_BUSY;
    if(!common_session_valid(ctx))return v2_leave_operation(IFS_FS_INVALID);
    if((rc=common_path(path,p))!=IFS_FS_OK)return v2_leave_operation(rc);
    if(!p[3])return v2_leave_operation(IFS_FS_UNSUPPORTED);
    common_read_failure=IFS_FS_OK;
    NativeStatus fr=fat12_stat(p,&info);
    if(fr!=FR_OK)return v2_leave_operation(common_read_failure!=IFS_FS_OK?
        common_read_failure:fat_status(fr));
    IfsFsMetadataV2 result={.structure_bytes=sizeof(result),
        .mask=IFS_FS_METADATA_ATTRIBUTES,
        .attributes=info.fattrib,
        .created_ns=fat_meta_decode(info.crdate,info.crtime,info.crtime10),
        .modified_ns=fat_meta_decode(info.fdate,info.ftime,0u),
        .accessed_ns=fat_meta_decode(info.adate,0u,0u)};
    if(result.created_ns)result.mask|=IFS_FS_METADATA_CREATED;
    if(result.modified_ns)result.mask|=IFS_FS_METADATA_MODIFIED;
    if(result.accessed_ns)result.mask|=IFS_FS_METADATA_ACCESSED;
    *out=result;
    return v2_leave_operation(IFS_FS_OK);
}
static int fat_metadata_set(void *ctx,const char *path,const IfsFsMetadataV2 *in)
{
    char p[4096];NativeInfo info={0};int rc;BYTE fraction=0,mask=0;WORD unused=0;
    const uint32_t supported=IFS_FS_METADATA_CREATED|IFS_FS_METADATA_MODIFIED|
        IFS_FS_METADATA_ACCESSED|IFS_FS_METADATA_ATTRIBUTES;
    if(!in || in->structure_bytes<sizeof(*in) || !in->mask)return IFS_FS_INVALID;
    if(in->mask&~supported)return IFS_FS_UNSUPPORTED;
    if(!v2_enter_volume(ctx))return IFS_FS_BUSY;
    if(!common_session_valid(ctx))return v2_leave_operation(IFS_FS_INVALID);
    if(handle_count)return v2_leave_operation(IFS_FS_BUSY);
    if(!common_writable())return v2_leave_operation(IFS_FS_ACCESS);
    if((rc=common_path(path,p))!=IFS_FS_OK)return v2_leave_operation(rc);
    if(!p[3])return v2_leave_operation(IFS_FS_UNSUPPORTED);
    /* Validate every selected field before any native mutation. FAT
     * creation and access dates may be absent; modification is mandatory.
     * Nonselected fields must survive unchanged, including DOS flags. */
    if(in->mask&IFS_FS_METADATA_CREATED){
        if(in->created_ns && (rc=fat_meta_encode(in->created_ns,&info.crdate,
            &info.crtime,&info.crtime10))!=IFS_FS_OK)return v2_leave_operation(rc);
        mask|=1u;
    }
    if(in->mask&IFS_FS_METADATA_MODIFIED){
        if((rc=fat_meta_encode(in->modified_ns,&info.fdate,&info.ftime,&fraction))
            !=IFS_FS_OK)return v2_leave_operation(rc);
        mask|=2u;
    }
    if(in->mask&IFS_FS_METADATA_ACCESSED){
        if(in->accessed_ns && (rc=fat_meta_encode(in->accessed_ns,&info.adate,
            &unused,&fraction))!=IFS_FS_OK)return v2_leave_operation(rc);
        mask|=4u;
    }
    if(in->mask&IFS_FS_METADATA_ATTRIBUTES){
        const uint32_t mutable=AM_RDO|AM_HID|AM_SYS|AM_ARC;
        if(in->attributes&~(mutable|AM_DIR))return v2_leave_operation(IFS_FS_INVALID);
        info.fattrib=(BYTE)in->attributes;mask|=8u;
    }
    /* The native engine updates the one short directory entry and syncs
     * it once, even when times and DOS flags are selected together. */
    common_read_failure=IFS_FS_OK;
    NativeStatus fr=fat12_ifs_setmeta(p,&info,mask);
    return v2_leave_operation(common_read_failure!=IFS_FS_OK?
        common_read_failure:fat_status(fr));
}
static const IfsFsMetadataOpsV2 fat_metadata_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsMetadataOpsV2),IFS_FS_GROUP_METADATA,0u,
        IFS_FS_META_GET_TIMES|IFS_FS_META_SET_TIMES|IFS_FS_META_GET_MODE|IFS_FS_META_SET_MODE},
    .get=fat_metadata_get,.set=fat_metadata_set
};

#include "fat12_handles.h"

/* Every active media lease owns its complete engine state. The working
 * engine addresses remain fixed (FAT12 objects contain pointers to volume
 * and host). The gate makes copying the inactive snapshots atomic with
 * respect to all native operations, including reentrant host callbacks.
 * Generations remain global and are never restored from a snapshot. */
#define FAT_VOLUME_LIMIT 8u
typedef struct {
    __typeof__(device) saved_device;
    __typeof__(volume) saved_volume;
    __typeof__(selected) saved_selected;
    __typeof__(bound) saved_bound;
    __typeof__(short_codepage) saved_short_codepage;
    __typeof__(fat_civil_offset_minutes) saved_fat_civil_offset_minutes;
    __typeof__(fat_repair_copy) saved_fat_repair_copy;
    uint32_t saved_fat_allow_vfat;
    __typeof__(format_preview) saved_format_preview;
    __typeof__(preview_boot_seen) saved_preview_boot_seen;
    __typeof__(preview_boot) saved_preview_boot;
    __typeof__(listing_dir) saved_listing_dir;
    __typeof__(listing_path) saved_listing_path;
    __typeof__(listing_entry) saved_listing_entry;
    __typeof__(listing_index) saved_listing_index;
    __typeof__(listing_open) saved_listing_open;
    __typeof__(listing_valid) saved_listing_valid;
    __typeof__(listing_have_entry) saved_listing_have_entry;
    __typeof__(listing_end) saved_listing_end;
    __typeof__(common_read_failure) saved_common_read_failure;
    __typeof__(common_session) saved_common_session;
    __typeof__(handle_count) saved_handle_count;
    __typeof__(dir_handle_count) saved_dir_handle_count;
    __typeof__(fat_handles) saved_fat_handles;
    int saved_allocation_verified;
} FatLease;
static FatLease fat_leases[FAT_VOLUME_LIMIT];
static FatLease *fat_current;
static void fat_load_lease(FatLease *slot)
{
    fat_read_ahead_count=0;allocation_verified=slot?slot->saved_allocation_verified:0;
    uintptr_t generation=common_session.serial;
    if(slot){
        memcpy(&device,&slot->saved_device,sizeof device);
        memcpy(&volume,&slot->saved_volume,sizeof volume);
        memcpy(&selected,&slot->saved_selected,sizeof selected);
        memcpy(&bound,&slot->saved_bound,sizeof bound);
        memcpy(&short_codepage,&slot->saved_short_codepage,sizeof short_codepage);
        memcpy(&fat_civil_offset_minutes,&slot->saved_fat_civil_offset_minutes,sizeof fat_civil_offset_minutes);
        memcpy(&fat_repair_copy,&slot->saved_fat_repair_copy,sizeof fat_repair_copy);
        fat_allow_vfat=slot->saved_fat_allow_vfat;
        memcpy(&format_preview,&slot->saved_format_preview,sizeof format_preview);
        memcpy(&preview_boot_seen,&slot->saved_preview_boot_seen,sizeof preview_boot_seen);
        memcpy(&preview_boot,&slot->saved_preview_boot,sizeof preview_boot);
        memcpy(&listing_dir,&slot->saved_listing_dir,sizeof listing_dir);
        memcpy(&listing_path,&slot->saved_listing_path,sizeof listing_path);
        memcpy(&listing_entry,&slot->saved_listing_entry,sizeof listing_entry);
        memcpy(&listing_index,&slot->saved_listing_index,sizeof listing_index);
        memcpy(&listing_open,&slot->saved_listing_open,sizeof listing_open);
        memcpy(&listing_valid,&slot->saved_listing_valid,sizeof listing_valid);
        memcpy(&listing_have_entry,&slot->saved_listing_have_entry,sizeof listing_have_entry);
        memcpy(&listing_end,&slot->saved_listing_end,sizeof listing_end);
        memcpy(&common_read_failure,&slot->saved_common_read_failure,sizeof common_read_failure);
        memcpy(&common_session,&slot->saved_common_session,sizeof common_session);
        memcpy(&handle_count,&slot->saved_handle_count,sizeof handle_count);
        memcpy(&dir_handle_count,&slot->saved_dir_handle_count,sizeof dir_handle_count);
        memcpy(&fat_handles,&slot->saved_fat_handles,sizeof fat_handles);
    }else{
        memset(&device,0,sizeof device);
        memset(&volume,0,sizeof volume);
        memset(&selected,0,sizeof selected);
        memset(&bound,0,sizeof bound);
        memset(&short_codepage,0,sizeof short_codepage);
        memset(&fat_civil_offset_minutes,0,sizeof fat_civil_offset_minutes);
        memset(&fat_repair_copy,0,sizeof fat_repair_copy);
        fat_allow_vfat=0u;
        memset(&format_preview,0,sizeof format_preview);
        memset(&preview_boot_seen,0,sizeof preview_boot_seen);
        memset(&preview_boot,0,sizeof preview_boot);
        memset(&listing_dir,0,sizeof listing_dir);
        memset(&listing_path,0,sizeof listing_path);
        memset(&listing_entry,0,sizeof listing_entry);
        memset(&listing_index,0,sizeof listing_index);
        memset(&listing_open,0,sizeof listing_open);
        memset(&listing_valid,0,sizeof listing_valid);
        memset(&listing_have_entry,0,sizeof listing_have_entry);
        memset(&listing_end,0,sizeof listing_end);
        memset(&common_read_failure,0,sizeof common_read_failure);
        memset(&common_session,0,sizeof common_session);
        memset(&handle_count,0,sizeof handle_count);
        memset(&dir_handle_count,0,sizeof dir_handle_count);
        memset(&fat_handles,0,sizeof fat_handles);
        short_codepage=437u;
    }
    common_session.serial=generation;
    fat_current=slot;
}
static void fat_load_default(void)
{
    for(unsigned i=0;i<FAT_VOLUME_LIMIT;++i)
        if(fat_leases[i].saved_common_session.mounted){fat_load_lease(&fat_leases[i]);return;}
    fat_load_lease(NULL);
}
static void fat_load_volume(void *token)
{
    for(unsigned i=0;i<FAT_VOLUME_LIMIT;++i)
        if(fat_leases[i].saved_common_session.mounted &&
           fat_leases[i].saved_common_session.active_handle==(uintptr_t)token){
            fat_load_lease(&fat_leases[i]);return;
        }
    fat_load_lease(NULL);
}
static int fat_begin_mount(const IfsFsHostRuntimeV2 *host)
{
    if(!ifs_fs_host_v2_valid(host))return IFS_FS_INVALID;
    FatLease *free_slot=NULL;
    for(unsigned i=0;i<FAT_VOLUME_LIMIT;++i){
        FatLease *slot=&fat_leases[i];
        if(slot->saved_common_session.mounted){
            const IfsFsHostRuntimeV2 *other=&slot->saved_common_session.host;
            /* The privileged host must still enforce exclusive ownership
             * across distinct opaque media identities. Reject duplicates
             * of the same callback/context even on read-only leases. */
            if(other->context==host->context && other->read_at==host->read_at)
                return IFS_FS_BUSY;
        }else if(!free_slot)free_slot=slot;
    }
    if(!free_slot)return IFS_FS_BUSY;
    fat_load_lease(NULL);fat_current=free_slot;return IFS_FS_OK;
}
static void fat_save_current(void)
{
    if(!fat_current)return;
    if(!common_session.mounted){
        memset(fat_current,0,sizeof *fat_current);fat_current=NULL;return;
    }
    FatLease *slot=fat_current;
    memcpy(&slot->saved_device,&device,sizeof device);
    memcpy(&slot->saved_volume,&volume,sizeof volume);
    memcpy(&slot->saved_selected,&selected,sizeof selected);
    memcpy(&slot->saved_bound,&bound,sizeof bound);
    memcpy(&slot->saved_short_codepage,&short_codepage,sizeof short_codepage);
    memcpy(&slot->saved_fat_civil_offset_minutes,&fat_civil_offset_minutes,sizeof fat_civil_offset_minutes);
    memcpy(&slot->saved_fat_repair_copy,&fat_repair_copy,sizeof fat_repair_copy);
    slot->saved_fat_allow_vfat=fat_allow_vfat;
    memcpy(&slot->saved_format_preview,&format_preview,sizeof format_preview);
    memcpy(&slot->saved_preview_boot_seen,&preview_boot_seen,sizeof preview_boot_seen);
    memcpy(&slot->saved_preview_boot,&preview_boot,sizeof preview_boot);
    memcpy(&slot->saved_listing_dir,&listing_dir,sizeof listing_dir);
    memcpy(&slot->saved_listing_path,&listing_path,sizeof listing_path);
    memcpy(&slot->saved_listing_entry,&listing_entry,sizeof listing_entry);
    memcpy(&slot->saved_listing_index,&listing_index,sizeof listing_index);
    memcpy(&slot->saved_listing_open,&listing_open,sizeof listing_open);
    memcpy(&slot->saved_listing_valid,&listing_valid,sizeof listing_valid);
    memcpy(&slot->saved_listing_have_entry,&listing_have_entry,sizeof listing_have_entry);
    memcpy(&slot->saved_listing_end,&listing_end,sizeof listing_end);
    memcpy(&slot->saved_common_read_failure,&common_read_failure,sizeof common_read_failure);
    memcpy(&slot->saved_common_session,&common_session,sizeof common_session);
    memcpy(&slot->saved_handle_count,&handle_count,sizeof handle_count);
    memcpy(&slot->saved_dir_handle_count,&dir_handle_count,sizeof dir_handle_count);
    memcpy(&slot->saved_fat_handles,&fat_handles,sizeof fat_handles);
    slot->saved_allocation_verified=allocation_verified;
}


static const IfsFsGroupHeaderV2 *common_v2_query(
    uint32_t id, uint32_t minimum, uint32_t maximum)
{
    if (minimum>IFS_FS_GROUP_ABI_V2 || maximum<IFS_FS_GROUP_ABI_V2)
        return NULL;
    if (id==IFS_FS_GROUP_HANDLES) return &fat_handles_ops.handles.header;
    if (id==IFS_FS_GROUP_METADATA) return &fat_metadata_ops.header;
    if (id==IFS_FS_GROUP_CORE) return &common_v2_core.base.header;
    if (id==IFS_FS_GROUP_VOLUME) return &common_v2_volume.inodes.names.identity.media.volume.header;
    if (id==IFS_FS_GROUP_DEFRAG) return &common_v2_defrag.header;
    if(id==IFS_FS_GROUP_ALLOCATION)return &common_allocation.header;
    if(id==IFS_FS_GROUP_FORMAT_PROFILE)return &format_profile_ops.base.header;
    return NULL;
}
static const IfsPartitionModuleV2 common_v2_api = {
    {
    IFS_FS_COMMON_ABI_V2,sizeof(IfsPartitionModuleV2),"fat12",
    IFS_FS_PROFILE_HOSTED|IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE,
    IFS_FS_GROUP_BIT(IFS_FS_GROUP_HANDLES)|IFS_FS_GROUP_BIT(IFS_FS_GROUP_METADATA)|
    IFS_FS_GROUP_BIT(IFS_FS_GROUP_CORE)|IFS_FS_GROUP_BIT(IFS_FS_GROUP_VOLUME)|
    IFS_FS_GROUP_BIT(IFS_FS_GROUP_DEFRAG)|IFS_FS_GROUP_BIT(IFS_FS_GROUP_ALLOCATION)|
    IFS_FS_GROUP_BIT(IFS_FS_GROUP_FORMAT_PROFILE),
    common_v2_query
},
    IFS_PARTITION_PROVIDER_V2
};
__attribute__((visibility("default")))
const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void)
{
    return &common_v2_api.base;
}

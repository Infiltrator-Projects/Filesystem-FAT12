/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native fixed-layout resize. FAT and root offsets remain invariant; only
 * the managed end of the volume changes. A caller can shrink a volume
 * after moving live data below the desired boundary or grow into a host
 * extent already reserved for that volume. Never rewrite a partition table.
 */
static int fr_resize(void *context,uint64_t bytes,uint32_t flags)
{
    if(!common_session_valid(context) || !bytes)return IFS_FS_INVALID;
    if(flags)return IFS_FS_UNSUPPORTED;
    if(handle_count || common_session.reloc_plan)return IFS_FS_BUSY;
    if(!common_writable())return IFS_FS_ACCESS;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsClassicFatVolume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    if(!fat12_meta_media_writable(h,&g))return IFS_FS_ACCESS;
    const uint32_t sector=g.bytes_per_sector;
    if(bytes==g.volume_bytes)return IFS_FS_OK;
    if(bytes>h->volume_bytes || bytes%sector || bytes/sector>UINT32_MAX ||
       bytes<=g.data_offset)return IFS_FS_INVALID;
    uint64_t clusters=(bytes-g.data_offset)/g.cluster_bytes;
#if IFS_FATFS_ONLY == 12
    if(clusters<=32u || clusters>=4085u)return IFS_FS_UNSUPPORTED;
#else
    if(clusters<4087u || clusters>=65525u)return IFS_FS_UNSUPPORTED;
#endif
    const uint32_t old_limit=g.cluster_count+2u,new_limit=(uint32_t)clusters+2u;
    const uint32_t table_bytes=fat12_meta_live_span(&g,old_limit>new_limit?old_limit:new_limit);
#if IFS_FATFS_ONLY == 12
    uint64_t required=(uint64_t)(new_limit-1u)+(new_limit-1u)/2u+2u;
#else
    uint64_t required=(uint64_t)new_limit*2u;
#endif
    if(required>fat12_meta_table_span(&g) || table_bytes>fat12_meta_table_span(&g))return IFS_FS_NO_SPACE;
    /* A clean, fully accounted volume is mandatory before changing its
     * allocation domain. No allocated or retired cluster may be hidden. */
    uint64_t errors=0;
    rc=common_v2_check(context,0,&errors);
    if(rc!=IFS_FS_OK || errors)return rc==IFS_FS_OK?IFS_FS_CORRUPT:rc;
    uint8_t boot[4096],verify[4096];
    rc=fat12_meta_read(h,&g,0,boot);if(rc!=IFS_FS_OK)return rc;
    if(fat12_meta_u16(boot+11)!=sector || boot[21]!=0xf8u)
        return IFS_FS_UNSUPPORTED; /* fixed historical floppy geometry */
    uint8_t *fat=h->allocate(h->context,table_bytes);
    uint8_t *after=h->allocate(h->context,table_bytes);
    if(!fat || !after){rc=IFS_FS_NO_MEMORY;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,table_bytes);if(rc!=IFS_FS_OK)goto done;
    if(new_limit<old_limit){
        for(uint32_t c=new_limit;c<old_limit;++c){
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            if(fr_entry(fat,c)){rc=IFS_FS_NO_SPACE;goto done;}
        }
    }
    if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
    IfsClassicFatVolume next=g;
    next.total_sectors=(uint32_t)(bytes/sector);
    next.cluster_count=(uint32_t)clusters;next.volume_bytes=bytes;
    fat12_meta_p16(boot+19,next.total_sectors<65536u?next.total_sectors:0u);
    fat12_meta_p32(boot+32,next.total_sectors<65536u?0u:next.total_sectors);
    IfsFatfsIo transport=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    /* Growth initializes only newly exposed FAT entries. Preserve every
     * existing entry, including the neighbour nibble on packed FAT12.
     * FAT padding is not live metadata and may differ between copies. */
    if(new_limit>old_limit){
        for(uint32_t copy=0;copy<g.fat_copies;++copy){
            uint64_t base=g.fat_offset+(uint64_t)copy*fat12_meta_table_span(&g);
            rc=ifs_fs_host_read_bytes_v2(h,base,fat,table_bytes);if(rc!=IFS_FS_OK)goto fault;
            memcpy(after,fat,table_bytes);
            for(uint32_t c=old_limit;c<new_limit;++c)fr_set(after,c,0);
            for(uint32_t off=0;off<table_bytes;off+=sector){
                if(!memcmp(fat+off,after+off,sector))continue;
                rc=ifs_fs_host_write_bytes_v2(h,base+off,after+off,sector);
                if(rc!=IFS_FS_OK)goto fault;
                rc=ifs_fs_host_read_bytes_v2(h,base+off,verify,sector);
                if(rc!=IFS_FS_OK)goto fault;
                if(memcmp(verify,after+off,sector)){rc=IFS_FS_IO_ERROR;goto fault;}
            }
        }
        rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)goto fault;
    }
    /* Publish the native BPB only after the allocation changes are durable. */
    rc=fat12_meta_write(h,&g,0,boot);if(rc!=IFS_FS_OK)goto fault;
    rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)goto fault;
    rc=fat12_meta_read(h,&next,0,verify);if(rc!=IFS_FS_OK)goto fault;
    if(memcmp(boot,verify,sector)){rc=IFS_FS_IO_ERROR;goto fault;}
#if IFS_FATFS_ONLY == 16
    common_session.status_geometry=next;
#endif
    allocation_verified=0;fat_read_ahead_count=0;listing_valid=0;
    if(attach(&transport)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    errors=0;rc=common_v2_check(context,0,&errors);
    if(rc!=IFS_FS_OK || errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto fault;}
    goto done;
fault:
    common_session.mutation_fault=1;
done:
    if(after)h->release(h->context,after);
    if(fat)h->release(h->context,fat);
    return rc;
}
static int guarded_fr_resize(void *v,uint64_t bytes,uint32_t flags)
{
    if(!v2_enter_volume(v))return IFS_FS_BUSY;
    return v2_leave_operation(fr_resize(v,bytes,flags));
}

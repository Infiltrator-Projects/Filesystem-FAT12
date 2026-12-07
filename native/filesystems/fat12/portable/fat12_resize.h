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
    if(!fj_media_writable(h,&g))return IFS_FS_ACCESS;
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
    const uint32_t table_bytes=fj_live_span(&g,old_limit>new_limit?old_limit:new_limit);
#if IFS_FATFS_ONLY == 12
    uint64_t required=(uint64_t)(new_limit-1u)+(new_limit-1u)/2u+2u;
#else
    uint64_t required=(uint64_t)new_limit*2u;
#endif
    if(required>fj_table_span(&g) || table_bytes>fj_table_span(&g))return IFS_FS_NO_SPACE;
    /* A clean, fully accounted volume is mandatory before changing its
     * allocation domain. No allocated or retired cluster may be hidden. */
    uint64_t errors=0;
    rc=common_v2_check(context,0,&errors);
    if(rc!=IFS_FS_OK || errors)return rc==IFS_FS_OK?IFS_FS_CORRUPT:rc;
    uint8_t boot[4096],header[4096],verify[4096];uint32_t old_identity=0;
    rc=fj_read(h,&g,0,boot);if(rc!=IFS_FS_OK)return rc;
    if(fj_u16(boot+11)!=sector || boot[21]!=0xf8u)
        return IFS_FS_UNSUPPORTED; /* fixed historical floppy geometry */
    if(common_session.journal_present){
        /* Keep one valid old/new identity throughout publication. On
         * mixed physical sectors the legacy pair is not independent. */
        if(!fj_writable(h,&g))return IFS_FS_UNSUPPORTED;
        rc=fj_identity(h,&g,&old_identity);if(rc!=IFS_FS_OK)return rc;
        rc=fj_select(h,&g,old_identity,header);if(rc!=IFS_FS_OK)return rc;
        if(fj_u32(header+12))return IFS_FS_BUSY;
    }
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
    fj_p16(boot+19,next.total_sectors<65536u?next.total_sectors:0u);
    fj_p32(boot+32,next.total_sectors<65536u?0u:next.total_sectors);
    if(common_session.journal_present){
        uint8_t saved=boot[37];boot[37]&=(uint8_t)~1u;
        uint32_t identity=fj_crc(boot+11,32u);boot[37]=saved;
        fj_make_header(header,&next,identity,NULL,0u);
    }
    IfsFatfsIo transport=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    /* Growth initializes only newly exposed FAT entries. Preserve every
     * existing entry, including the neighbour nibble on packed FAT12.
     * FAT padding is not live metadata and may differ between copies. */
    if(new_limit>old_limit){
        for(uint32_t copy=0;copy<g.fat_copies;++copy){
            uint64_t base=g.fat_offset+(uint64_t)copy*fj_table_span(&g);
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
        rc=fj_flush(h);if(rc!=IFS_FS_OK)goto fault;
    }
    /* Commit the new identity to the secondary record, then the BPB,
     * then its primary record. An interruption between durable stages
     * leaves at least one header matching the committed BPB. */
    if(common_session.journal_present){
        /* Restore both old identity records first: a previously torn
         * primary must not make replacing the secondary unsafe. */
        rc=fj_clear(h,&g,old_identity);if(rc!=IFS_FS_OK)goto fault;
        rc=fj_write(h,&g,2,header);if(rc!=IFS_FS_OK)goto fault;
        rc=fj_flush(h);if(rc!=IFS_FS_OK)goto fault;
    }
    rc=fj_write(h,&g,0,boot);if(rc!=IFS_FS_OK)goto fault;
    rc=fj_flush(h);if(rc!=IFS_FS_OK)goto fault;
    rc=fj_read(h,&next,0,verify);if(rc!=IFS_FS_OK)goto fault;
    if(memcmp(boot,verify,sector)){rc=IFS_FS_IO_ERROR;goto fault;}
    if(common_session.journal_present){
        rc=fj_write(h,&next,1,header);if(rc!=IFS_FS_OK)goto fault;
        rc=fj_flush(h);if(rc!=IFS_FS_OK)goto fault;
    }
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

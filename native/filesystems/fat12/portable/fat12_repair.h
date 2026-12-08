/* SPDX-License-Identifier: GPL-3.0-or-later
 * Staged native FAT12 regular-file chain repair.
 *
 * Analyze every directory and both allocation mirrors before writing.
 * Directory allocations have priority and remain unchanged. Repair
 * unambiguous circular and short chains, inconsistent file lengths and
 * invalid regular-file pointers. Cross-linked regular files receive
 * independent copies of their readable shared allocation. Never select
 * between competing directory owners or discard orphan allocation.
 * Only a fully accounted allocation graph may reach the commit stage.
 */
#ifndef IFS_FAT12_REPAIR_H
#define IFS_FAT12_REPAIR_H
typedef struct FrRepairEntry {
    struct FrRepairEntry *next;
    uint32_t sector,offset;
    uint8_t before[32],after[32];
} FrRepairEntry;
typedef struct {
    const IfsFsHostRuntimeV2 *host;
    const IfsClassicFatVolume *g;
    const uint8_t *original;
    uint8_t *after;
    uint32_t *owner,*seen,*clone_source;
    uint32_t file_id,changes,free_cursor;
    int directories;
    FrRepairEntry *patches;
} FrRepair;
static int fr_repair_valid(const FrRepair *p,uint32_t c)
{return c>=2u && c<p->g->cluster_count+2u;}
/* Reserve originally free space only. Never overwrite existing data
 * or use a cluster merely because another repair might free it. */
static uint32_t fr_repair_clone(FrRepair *p,uint32_t source,uint32_t id)
{
    while(fr_repair_valid(p,p->free_cursor)){
        uint32_t c=p->free_cursor++;
        if(!fr_entry(p->original,c) && !p->owner[c]){
            p->owner[c]=id;p->clone_source[c]=source;
            fr_set(p->after,c,0xfffu);++p->changes;
            return c;
        }
    }
    return 0u;
}
static int fr_repair_entry(void *context,const uint8_t *e,uint32_t sector,uint32_t offset)
{
    FrRepair *p=context;
    if(fr_cancel(p->host))return IFS_FS_BUSY;
    uint32_t c=fat12_meta_u16(e+26);
    if(e[11]&0x10u){
        if(!p->directories)return IFS_FS_OK;
        /* Directory size is not stored in classic FAT. Stage the
         * correction only after the ordinary ownership walk can prove
         * that this is a unique, valid directory chain. */
        if(fat12_meta_u32(e+28) || fat12_meta_u16(e+20)){
            FrRepairEntry *patch=p->host->allocate(p->host->context,sizeof(*patch));
            if(!patch)return IFS_FS_NO_MEMORY;
            patch->sector=sector;patch->offset=offset;
            memcpy(patch->before,e,32);memcpy(patch->after,e,32);
            fat12_meta_p16(patch->after+20,0);fat12_meta_p32(patch->after+28,0);
            patch->next=p->patches;p->patches=patch;++p->changes;
        }
        /* Repair only a chain whose directory owner is established.
         * A loop within this directory, or an invalid outgoing link,
         * can be terminated without discarding any reachable records.
         * A link into another directory remains ambiguous: never clone
         * a hierarchy or guess which parent owns its descendants. */
        if(p->file_id==UINT32_MAX-1u)return IFS_FS_UNSUPPORTED;
        const uint32_t id=++p->file_id;
        if(!fr_repair_valid(p,c))return IFS_FS_CORRUPT;
        for(;;){
            if(fr_cancel(p->host))return IFS_FS_BUSY;
            if(p->owner[c])return IFS_FS_CORRUPT;
            p->owner[c]=UINT32_MAX;p->seen[c]=id;
            uint32_t next=fr_entry(p->original,c);
            if(next>=0xff8u)return IFS_FS_OK;
            if(next==0xff7u)return IFS_FS_CORRUPT;
            if(!fr_repair_valid(p,next) || p->seen[next]==id){
                fr_set(p->after,c,0xfffu);++p->changes;
                return IFS_FS_OK;
            }
            /* Never make a previously retired allocation usable. The
             * preceding good cluster can terminate the directory chain;
             * the bad cluster remains reserved for media maintenance. */
            if(fr_entry(p->original,next)==0xff7u){
                fr_set(p->after,c,0xfffu);++p->changes;
                return IFS_FS_OK;
            }
            c=next;
        }
    }
    if(p->directories)return IFS_FS_OK;
    if(p->file_id==UINT32_MAX-1u)return IFS_FS_UNSUPPORTED;
    const uint32_t id=++p->file_id,size=fat12_meta_u32(e+28),unit=p->g->cluster_bytes;
    const uint32_t needed=size/unit+(size%unit!=0u);
    uint32_t count=0u,previous=0u,first=c;
    /* A repeated source cluster is a loop. A shared regular-file
     * cluster is cloned, not silently assigned to the first file.
     * A directory cluster cannot be reinterpreted as file payload. */
    while(count<needed && fr_repair_valid(p,c)){
        if(fr_cancel(p->host))return IFS_FS_BUSY;
        const uint32_t next=fr_entry(p->original,c);
        if(!next || (next>=p->g->cluster_count+2u && next>=0xff0u && next<0xff8u))break;
        if(p->seen[c]==id)break;
        p->seen[c]=id;
        if(p->owner[c]==UINT32_MAX)return IFS_FS_CORRUPT;
        uint32_t target=c;
        if(p->owner[c]){
            target=fr_repair_clone(p,c,id);
            if(!target)return IFS_FS_NO_SPACE;
        }else p->owner[c]=id;
        if(!count)first=target;
        if(previous && fr_entry(p->after,previous)!=target){
            fr_set(p->after,previous,(uint16_t)target);++p->changes;
        }
        previous=target;++count;
        if(next>=0xff8u)break;
        c=next;
    }
    if(previous && fr_entry(p->after,previous)<0xff8u){
        fr_set(p->after,previous,0xfffu);++p->changes;
    }
    uint32_t bytes=size;
    if(count<needed)bytes=count*unit;
    if(!count)first=0u;
    if(first!=fat12_meta_u16(e+26) || bytes!=size || fat12_meta_u16(e+20)){
        FrRepairEntry *patch=p->host->allocate(p->host->context,sizeof(*patch));
        if(!patch)return IFS_FS_NO_MEMORY;
        patch->sector=sector;patch->offset=offset;
        memcpy(patch->before,e,32u);memcpy(patch->after,e,32u);
        fat12_meta_p16(patch->after+20u,0u);
        fat12_meta_p16(patch->after+26u,(uint16_t)first);
        fat12_meta_p32(patch->after+28u,bytes);
        patch->next=p->patches;p->patches=patch;++p->changes;
    }
    return IFS_FS_OK;
}
static int fr_repair_chains(void *context,uint64_t *repaired)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsClassicFatVolume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    if(!fat12_meta_media_writable(h,&g))return IFS_FS_ACCESS;
    uint32_t bytes=fat12_meta_live_span(&g,g.cluster_count+2u);
    uint32_t limit=g.cluster_count+2u;
    uint8_t *fat=h->allocate(h->context,bytes),*after=h->allocate(h->context,bytes);
    uint32_t *owners=h->allocate(h->context,(size_t)limit*sizeof(*owners));
    uint32_t *seen=h->allocate(h->context,(size_t)limit*sizeof(*seen));
    uint32_t *clones=h->allocate(h->context,(size_t)limit*sizeof(*clones));
    uint8_t *payload=h->allocate(h->context,g.cluster_bytes);
    uint8_t *readback=h->allocate(h->context,g.cluster_bytes);
    FrRepair p={.host=h,.g=&g,.original=fat,.after=after,.owner=owners,
        .seen=seen,.clone_source=clones,.free_cursor=2u,.directories=1};
    rc=IFS_FS_NO_MEMORY;
    if(!fat || !after || !owners || !seen || !clones || !payload || !readback)goto done;
    memset(owners,0,(size_t)limit*sizeof(*owners));
    memset(seen,0,(size_t)limit*sizeof(*seen));
    memset(clones,0,(size_t)limit*sizeof(*clones));
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,bytes);if(rc!=IFS_FS_OK)goto done;
    for(uint32_t copy=1u;copy<g.fat_copies;++copy){
        rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset+(uint64_t)copy*fat12_meta_table_span(&g),after,bytes);
        if(rc!=IFS_FS_OK)goto done;
        for(uint32_t c=0u;c<limit;++c)
            if(fr_entry(fat,c)!=fr_entry(after,c)){rc=IFS_FS_CORRUPT;goto done;}
    }
    memcpy(after,fat,bytes);
    rc=fat12_meta_walk_directories_mode(h,&g,after,fr_repair_entry,&p,1);if(rc!=IFS_FS_OK)goto done;
    p.directories=0;
    rc=fat12_meta_walk_directories_mode(h,&g,after,fr_repair_entry,&p,1);if(rc!=IFS_FS_OK)goto done;
    /* Do not discard unowned allocation. Leave it intact for the
     * orphan graph pass after the live namespace has been corrected. */
    if(!p.changes){rc=IFS_FS_OK;goto done;}
    /* Validate all planned directory preimages before starting writes.
     * No caller operation can interleave with this exclusive lease. */
    uint8_t block[4096],verify[4096];
    for(FrRepairEntry *q=p.patches;q;q=q->next){
        rc=fat12_meta_read(h,&g,q->sector,block);if(rc!=IFS_FS_OK)goto done;
        if(memcmp(block+q->offset,q->before,32u)){rc=IFS_FS_CORRUPT;goto done;}
    }
    if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
    IfsFatfsIo transport=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    /* Copy and verify all shared payload into originally free clusters
     * before publishing any allocation or directory change. The source
     * payload remains untouched even if this stage is interrupted. */
    int copied=0;
    for(uint32_t c=2u;c<limit;++c){
        if(!clones[c])continue;
        rc=ifs_fs_host_read_bytes_v2(h,fr_offset(&g,clones[c]),payload,g.cluster_bytes);
        if(rc!=IFS_FS_OK)goto fault;
        rc=ifs_fs_host_write_bytes_v2(h,fr_offset(&g,c),payload,g.cluster_bytes);
        if(rc!=IFS_FS_OK)goto fault;
        rc=ifs_fs_host_read_bytes_v2(h,fr_offset(&g,c),readback,g.cluster_bytes);
        if(rc!=IFS_FS_OK)goto fault;
        if(memcmp(payload,readback,g.cluster_bytes)){rc=IFS_FS_IO_ERROR;goto fault;}
        copied=1;
    }
    if(copied){rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)goto fault;}
    /* Publish allocation corrections before matching directory records.
     * Interrupted publication can leave recoverable orphan allocation.
     * Existing payload, filenames and unselected metadata are preserved. */
    rc=fr_foreign_fat(h,&g,fat,after);if(rc!=IFS_FS_OK)goto fault;
    for(FrRepairEntry *q=p.patches;q;q=q->next){
        rc=fat12_meta_read(h,&g,q->sector,block);if(rc!=IFS_FS_OK)goto fault;
        if(memcmp(block+q->offset,q->before,32u)){rc=IFS_FS_CORRUPT;goto fault;}
        memcpy(block+q->offset,q->after,32u);
        rc=fat12_meta_write(h,&g,q->sector,block);if(rc!=IFS_FS_OK)goto fault;
        rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)goto fault;
        rc=fat12_meta_read(h,&g,q->sector,verify);if(rc!=IFS_FS_OK)goto fault;
        if(memcmp(block,verify,g.bytes_per_sector)){rc=IFS_FS_IO_ERROR;goto fault;}
    }
    if(attach(&transport)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    uint32_t errors=0u;rc=common_check(context,&errors);
    if(rc!=IFS_FS_OK)goto fault;
    /* Outstanding orphan and namespace errors are handled by the next
     * explicit repair phases. Only I/O uncertainty faults the lease. */
    *repaired=p.changes;
    goto done;
fault:
    common_session.mutation_fault=1;
done:
    while(p.patches){FrRepairEntry *q=p.patches;p.patches=q->next;h->release(h->context,q);}
    if(readback)h->release(h->context,readback);
    if(payload)h->release(h->context,payload);
    if(clones)h->release(h->context,clones);
    if(seen)h->release(h->context,seen);
    if(owners)h->release(h->context,owners);
    if(after)h->release(h->context,after);
    if(fat)h->release(h->context,fat);
    return rc;
}
/* A complete allocation check is a prerequisite to discard. Reject
 * an entire request if even one intersected cluster is allocated or
 * reserved; no partial trimming of an invalid range. */
static int fr_trim(void *context,uint64_t at,uint64_t length)
{
    if(!common_session_valid(context) || !length)return IFS_FS_INVALID;
    if(handle_count || common_session.reloc_plan)return IFS_FS_BUSY;
    if(!common_writable())return IFS_FS_ACCESS;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    if(!(h->capabilities&IFS_FS_HOST_DISCARD) || !h->discard ||
       !(h->capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_UNSUPPORTED;
    IfsClassicFatVolume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    const uint64_t end=g.data_offset+(uint64_t)g.cluster_count*g.cluster_bytes;
    if(at<g.data_offset || at>end || length>end-at ||
       at%h->physical_sector_bytes || length%h->physical_sector_bytes)return IFS_FS_INVALID;
    uint64_t errors=0u;
    rc=common_v2_check(context,0u,&errors);if(rc!=IFS_FS_OK)return rc;
    if(errors)return IFS_FS_CORRUPT;
    uint32_t first=2u+(uint32_t)((at-g.data_offset)/g.cluster_bytes);
    uint32_t last=2u+(uint32_t)((at+length-1u-g.data_offset)/g.cluster_bytes);
    FIL table={0};table.obj.fs=&volume;
    for(uint32_t c=first;c<=last;++c){
        if(fr_cancel(h))return IFS_FS_BUSY;
        DWORD next=ifs_fatfs_native_next_cluster(&table,c);
        if(next==UINT32_MAX)return IFS_FS_IO_ERROR;
        if(next)return IFS_FS_ACCESS;
    }
    if(fr_cancel(h))return IFS_FS_BUSY;
    if(h->discard(h->context,at,length)!=0)return IFS_FS_IO_ERROR;
    return h->flush(h->context)==0?IFS_FS_OK:IFS_FS_IO_ERROR;
}
static int guarded_fr_trim(void *context,uint64_t at,uint64_t length)
{
    if(!v2_enter_volume(context))return IFS_FS_BUSY;
    return v2_leave_operation(fr_trim(context,at,length));
}
/* A scrub validates metadata first, then reads every data cluster,
 * including free space, so latent medium failures are visible.
 * Count unreadable clusters once each. Never modify storage here;
 * retirement is a separately authorized operation. */
static int fr_scrub(void *context,uint32_t flags,uint64_t *errors)
{
    if(!errors)return IFS_FS_INVALID;
    *errors=0u;
    if(!common_session_valid(context) || flags)return IFS_FS_INVALID;
    if(handle_count || common_session.reloc_plan)return IFS_FS_BUSY;
    uint64_t found=0u;
    int rc=common_v2_check(context,0u,&found);if(rc!=IFS_FS_OK)return rc;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsClassicFatVolume g;
    rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    uint8_t *block=h->allocate(h->context,g.cluster_bytes);
    if(!block)return IFS_FS_NO_MEMORY;
    for(uint32_t c=2u;c<g.cluster_count+2u;++c){
        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
        int r=ifs_fs_host_read_bytes_v2(h,fr_offset(&g,c),block,g.cluster_bytes);
        if(r==IFS_FS_IO_ERROR)++found;
        else if(r!=IFS_FS_OK){rc=r;goto done;}
    }
    *errors=found;rc=IFS_FS_OK;
done:
    h->release(h->context,block);return rc;
}
static int guarded_fr_scrub(void *context,uint32_t flags,uint64_t *errors)
{
    if(errors)*errors=0u;
    if(!v2_enter_volume(context))return IFS_FS_BUSY;
    return v2_leave_operation(fr_scrub(context,flags,errors));
}
/* Offline retirement is an explicit Common V2 media operation.
 * Prove namespace ownership using a read-only internal mount, then
 * retire only free clusters (or already retired clusters). Refuse
 * allocated data, metadata, and an active mount; no implicit relocation
 * or destruction of live file contents is permitted. */
static int fr_retire(const IfsFsMediaTargetV2 *target,uint64_t at,uint64_t length)
{
    if(!target || !ifs_fs_host_v2_valid(target->host) || !length)return IFS_FS_INVALID;
    if(target->variant && target->variant!=12u)return IFS_FS_UNSUPPORTED;
    if(common_session.mounted || bound || selected)return IFS_FS_BUSY;
    const IfsFsHostRuntimeV2 *h=target->host;
    if((h->capabilities&IFS_FS_HOST_READ_ONLY) ||
       !(h->capabilities&IFS_FS_HOST_EXCLUSIVE) || !h->write_at || !h->flush)
        return IFS_FS_ACCESS;
    IfsClassicFatVolume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    if(!fat12_meta_media_writable(h,&g))return IFS_FS_ACCESS;
    const uint64_t end=g.data_offset+(uint64_t)g.cluster_count*g.cluster_bytes;
    if(at<g.data_offset || at>end || length>end-at ||
       at%h->physical_sector_bytes || length%h->physical_sector_bytes)return IFS_FS_INVALID;
    IfsFsHostRuntimeV2 ro={0};
    size_t copy=h->structure_bytes<sizeof ro?h->structure_bytes:sizeof ro;
    memcpy(&ro,h,copy);ro.structure_bytes=(uint32_t)copy;
    ro.capabilities&=~(IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE|IFS_FS_HOST_DISCARD);
    ro.capabilities|=IFS_FS_HOST_READ_ONLY;
    ro.write_at=NULL;ro.flush=NULL;ro.discard=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof info};void *v=NULL;
    rc=common_mount(&ro,&v,&info);if(rc!=IFS_FS_OK)return rc;
    uint64_t errors=0;
    rc=common_v2_check(v,0u,&errors);
    int closed=common_unmount(v);
    if(rc!=IFS_FS_OK)return rc;
    if(closed!=IFS_FS_OK)return closed;
    if(errors)return IFS_FS_CORRUPT;
    uint32_t bytes=fat12_meta_live_span(&g,g.cluster_count+2u);
    uint8_t *fat=h->allocate(h->context,bytes),*after=h->allocate(h->context,bytes);
    rc=IFS_FS_NO_MEMORY;
    if(!fat || !after)goto done;
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,bytes);if(rc!=IFS_FS_OK)goto done;
    memcpy(after,fat,bytes);
    uint32_t first=2u+(uint32_t)((at-g.data_offset)/g.cluster_bytes);
    uint32_t last=2u+(uint32_t)((at+length-1u-g.data_offset)/g.cluster_bytes);
    uint32_t changed=0u;
    for(uint32_t c=first;c<=last;++c){
        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
        uint32_t next=fr_entry(fat,c);
        if(next && next!=0xff7u){rc=IFS_FS_ACCESS;goto done;}
        if(!next){fr_set(after,c,0xff7u);++changed;}
    }
    if(!changed){rc=IFS_FS_OK;goto done;}
    if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
    rc=fr_foreign_fat(h,&g,fat,after);if(rc!=IFS_FS_OK)goto fault;
    /* Revalidate using the production namespace checker; bad markers
     * must be excluded from available capacity and every mirror agree. */
    v=NULL;
    rc=common_mount(&ro,&v,&info);if(rc!=IFS_FS_OK)goto fault;
    errors=0u;rc=common_v2_check(v,0u,&errors);closed=common_unmount(v);
    if(rc!=IFS_FS_OK || errors || closed!=IFS_FS_OK){
        if(rc==IFS_FS_OK)rc=errors?IFS_FS_CORRUPT:closed;
        goto fault;
    }
    rc=IFS_FS_OK;goto done;
fault:
    /* No success is reported after a partial allocation update. */
done:
    if(after)h->release(h->context,after);
    if(fat)h->release(h->context,fat);
    return rc;
}
static int guarded_fr_retire(const IfsFsMediaTargetV2 *target,uint64_t at,uint64_t length)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(fr_retire(target,at,length));
}
#endif

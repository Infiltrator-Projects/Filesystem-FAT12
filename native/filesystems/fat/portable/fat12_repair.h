/* SPDX-License-Identifier: GPL-3.0-or-later
 * Staged native FAT12 regular-file chain repair.
 *
 * Analyze every directory and both allocation mirrors before writing.
 * Directory allocations have priority and remain unchanged. Repair
 * unambiguous circular and short chains, inconsistent file lengths and
 * invalid regular-file pointers. Do not select between cross-linked
 * files, discard orphan allocations or guess about damaged directories.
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
    uint32_t *owner;
    uint32_t file_id,changes;
    int directories;
    FrRepairEntry *patches;
} FrRepair;
static int fr_repair_valid(const FrRepair *p,uint32_t c)
{return c>=2u && c<p->g->cluster_count+2u && c<0xff0u;}
static int fr_repair_entry(void *context,const uint8_t *e,uint32_t sector,uint32_t offset)
{
    FrRepair *p=context;
    if(fr_cancel(p->host))return IFS_FS_BUSY;
    uint32_t c=fj_u16(e+26);
    if(e[11]&0x10u){
        if(!p->directories)return IFS_FS_OK;
        if(fj_u32(e+28))return IFS_FS_CORRUPT;
        for(;;){
            if(!fr_repair_valid(p,c) || p->owner[c])return IFS_FS_CORRUPT;
            p->owner[c]=UINT32_MAX;
            uint32_t next=fr_entry(p->original,c);
            if(next>=0xff8u)return IFS_FS_OK;
            c=next;
        }
    }
    if(p->directories)return IFS_FS_OK;
    if(p->file_id==UINT32_MAX-1u)return IFS_FS_UNSUPPORTED;
    const uint32_t id=++p->file_id,size=fj_u32(e+28),unit=p->g->cluster_bytes;
    const uint32_t needed=size/unit+(size%unit!=0u);
    uint32_t count=0u,previous=0u,first=c;
    /* A free/bad/reserved entry is never a readable file cluster.
     * A repeated cluster of this file is a loop, not another payload
     * extent. Ownership belonging to a different file is ambiguous. */
    while(count<needed && fr_repair_valid(p,c)){
        if(fr_cancel(p->host))return IFS_FS_BUSY;
        if(p->owner[c]){
            if(p->owner[c]!=id)return IFS_FS_CORRUPT;
            break;
        }
        const uint32_t next=fr_entry(p->original,c);
        if(!next || (next>=0xff0u && next<0xff8u))break;
        p->owner[c]=id;
        previous=c;++count;
        if(next>=0xff8u)break;
        c=next;
    }
    if(previous && fr_entry(p->after,previous)<0xff8u){
        fr_set(p->after,previous,0xfffu);
        ++p->changes;
    }
    uint32_t bytes=size;
    if(count<needed)bytes=count*unit;
    if(!count)first=0u;
    if(first!=fj_u16(e+26) || bytes!=size || fj_u16(e+20)){
        FrRepairEntry *patch=p->host->allocate(p->host->context,sizeof(*patch));
        if(!patch)return IFS_FS_NO_MEMORY;
        patch->sector=sector;patch->offset=offset;
        memcpy(patch->before,e,32u);memcpy(patch->after,e,32u);
        fj_p16(patch->after+20u,0u);
        fj_p16(patch->after+26u,(uint16_t)first);
        fj_p32(patch->after+28u,bytes);
        patch->next=p->patches;p->patches=patch;++p->changes;
    }
    return IFS_FS_OK;
}
static int fr_repair_chains(void *context,uint64_t *repaired)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsClassicFatVolume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    if(!fj_writable(h,&g))return IFS_FS_ACCESS;
    uint32_t bytes=(uint32_t)g.sectors_per_fat*g.bytes_per_sector;
    uint32_t limit=g.cluster_count+2u;
    uint8_t *fat=h->allocate(h->context,bytes),*after=h->allocate(h->context,bytes);
    uint32_t *owners=h->allocate(h->context,(size_t)limit*sizeof(*owners));
    FrRepair p={.host=h,.g=&g,.original=fat,.after=after,.owner=owners,.directories=1};
    rc=IFS_FS_NO_MEMORY;
    if(!fat || !after || !owners)goto done;
    memset(owners,0,(size_t)limit*sizeof(*owners));
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,bytes);if(rc!=IFS_FS_OK)goto done;
    for(uint32_t copy=1u;copy<g.fat_copies;++copy){
        rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset+(uint64_t)copy*bytes,after,bytes);
        if(rc!=IFS_FS_OK)goto done;
        for(uint32_t c=0u;c<limit;++c)
            if(fr_entry(fat,c)!=fr_entry(after,c)){rc=IFS_FS_CORRUPT;goto done;}
    }
    memcpy(after,fat,bytes);
    rc=fj_walk_directories(h,&g,fat,fr_repair_entry,&p);if(rc!=IFS_FS_OK)goto done;
    p.directories=0;
    rc=fj_walk_directories(h,&g,fat,fr_repair_entry,&p);if(rc!=IFS_FS_OK)goto done;
    for(uint32_t c=2u;c<limit;++c){
        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
        uint32_t next=fr_entry(after,c);
        if(next && !(next>=0xff0u && next<0xff8u) && !owners[c]){
            rc=IFS_FS_CORRUPT;goto done;
        }
    }
    if(!p.changes){rc=IFS_FS_CORRUPT;goto done;}
    /* Validate all planned directory preimages before starting writes.
     * No caller operation can interleave with this exclusive lease. */
    uint8_t block[4096],verify[4096];
    for(FrRepairEntry *q=p.patches;q;q=q->next){
        rc=fj_read(h,&g,q->sector,block);if(rc!=IFS_FS_OK)goto done;
        if(memcmp(block+q->offset,q->before,32u)){rc=IFS_FS_CORRUPT;goto done;}
    }
    if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
    IfsFatfsIo transport=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    /* Publish allocation corrections before the matching logical lengths.
     * If interrupted, a repeat repair can finish the remaining entries.
     * No payload sectors, filenames or unselected metadata are modified. */
    rc=fr_foreign_fat(h,&g,fat,after);if(rc!=IFS_FS_OK)goto fault;
    for(FrRepairEntry *q=p.patches;q;q=q->next){
        rc=fj_read(h,&g,q->sector,block);if(rc!=IFS_FS_OK)goto fault;
        if(memcmp(block+q->offset,q->before,32u)){rc=IFS_FS_CORRUPT;goto fault;}
        memcpy(block+q->offset,q->after,32u);
        rc=fj_write(h,&g,q->sector,block);if(rc!=IFS_FS_OK)goto fault;
        rc=fj_flush(h);if(rc!=IFS_FS_OK)goto fault;
        rc=fj_read(h,&g,q->sector,verify);if(rc!=IFS_FS_OK)goto fault;
        if(memcmp(block,verify,g.bytes_per_sector)){rc=IFS_FS_IO_ERROR;goto fault;}
    }
    if(attach(&transport)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    uint32_t errors=0u;rc=common_check(context,&errors);
    if(rc!=IFS_FS_OK || errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto fault;}
    *repaired=p.changes;
    goto done;
fault:
    common_session.mutation_fault=1;
done:
    while(p.patches){FrRepairEntry *q=p.patches;p.patches=q->next;h->release(h->context,q);}
    if(owners)h->release(h->context,owners);
    if(after)h->release(h->context,after);
    if(fat)h->release(h->context,fat);
    return rc;
}
#endif

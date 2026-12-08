/* SPDX-License-Identifier: GPL-3.0-or-later
 * Standard FAT12 native relocation. Dependency paths move directly into
 * free targets; a cycle uses reusable scratch. Directory chains stay pinned.
 * Copy/verify, publish replacement, switch live pointer, reclaim old space.
 * No new proprietary journal records. Ordinary FAT is not atomic across
 * arbitrary torn sector writes.
 */
#ifndef IFS_FAT12_NATIVE_RELOCATION_H
#define IFS_FAT12_NATIVE_RELOCATION_H
#define FR_SLOTS 4086u
#define FR_FILES FR_SLOTS
#define FR_PIN UINT16_MAX
typedef struct {
    uint32_t directory_sector,size;
    uint16_t directory_offset,first,count,target,reserve;
} FatRelocFile;
typedef struct {
    uint16_t cluster,file;
    uint64_t digest;
} FatRelocSlot;
typedef struct {
    IfsClassicFatVolume geometry;
    uint32_t file_count,slot_count,free_count,policy;
    uint64_t fat_digest;
    int executed;
    FatRelocFile files[FR_FILES];
    FatRelocSlot slots[FR_SLOTS];
    uint16_t owner[FR_SLOTS];
} FatRelocPlan;
static uintptr_t fat_reloc_generation;
static uint64_t fr_hash(const void *data,uint32_t n)
{
    const uint8_t *p=data;
    uint64_t h=UINT64_C(14695981039346656037);
    for(uint32_t i=0u;i<n;++i)h=(h^p[i])*UINT64_C(1099511628211);
    return h;
}
static uint16_t fr_entry(const uint8_t *fat,uint32_t c)
{
    const uint32_t off=c+c/2u;
    const uint16_t v=(uint16_t)fat12_meta_u16(fat+off);
    return (uint16_t)((c&1u)?v>>4:v&0xfffu);
}
static void fr_set(uint8_t *fat,uint32_t c,uint16_t n)
{
    const uint32_t off=c+c/2u;
    uint16_t v=(uint16_t)fat12_meta_u16(fat+off);
    v=(uint16_t)((c&1u)?((v&0x000fu)|(n<<4)):((v&0xf000u)|n));
    fat12_meta_p16(fat+off,v);
}
static int fr_cancel(const IfsFsHostRuntimeV2 *h)
{return h->cancelled && h->cancelled(h->context);}
static int fr_geometry(const IfsFsHostRuntimeV2 *h,IfsClassicFatVolume *g)
{
    IfsFatV2ProbeIo probe={h,IFS_FS_OK};
    IfsClassicFatIo io={common_probe_read,&probe,h->volume_bytes};
    if(ifs_classic_fat_probe(&io,g)!=0)
        return probe.error==IFS_FS_OK?IFS_FS_CORRUPT:probe.error;
    if(g->cluster_count+2u>FR_SLOTS || !g->cluster_bytes ||
       g->cluster_bytes>128u*4096u ||
       !g->fat_copies || g->fat_copies>4u ||
       h->logical_sector_bytes!=g->bytes_per_sector)
        return IFS_FS_UNSUPPORTED;
    const uint32_t bytes=fat12_meta_live_span(g,g->cluster_count+2u);
    if(!bytes || bytes>fat12_meta_table_span(g))return IFS_FS_CORRUPT;
    return IFS_FS_OK;
}
static uint64_t fr_offset(const IfsClassicFatVolume *g,uint32_t cluster)
{return g->data_offset+(uint64_t)(cluster-2u)*g->cluster_bytes;}
static void fat_reloc_discard(void)
{
    if(common_session.reloc_plan)
        common_session.host.release(common_session.host.context,common_session.reloc_plan);
    common_session.reloc_plan=NULL;common_session.reloc_token=0u;
}
/* Pin every directory cluster before allocation planning. Regular-file
 * directory coordinates then remain stable throughout the transaction,
 * including all ancestors and both dot entries. Empty files need no
 * relocation slots and do not exhaust a fixed root-entry-sized table. */
typedef struct {FatRelocPlan *plan;const IfsFsHostRuntimeV2 *host;
                const uint8_t *fat;uint8_t *data;} FrWalk;
static int fr_record(void *context,const uint8_t *e,uint32_t ds,uint32_t off)
{
    FrWalk *w=context;FatRelocPlan *p=w->plan;
    const IfsClassicFatVolume *g=&p->geometry;
    const uint32_t limit=g->cluster_count+2u,unit=g->cluster_bytes;
    uint32_t cluster=fat12_meta_u16(e+26);
    if(fr_cancel(w->host))return IFS_FS_BUSY;
    if(e[11]&0x10u){
        for(uint32_t steps=0u;steps<limit;++steps){
            if(cluster<2u || cluster>=limit || p->owner[cluster])
                return IFS_FS_CORRUPT;
            p->owner[cluster]=FR_PIN;
            uint32_t next=fr_entry(w->fat,cluster);
            if(next>=0xff8u)return IFS_FS_OK;
            cluster=next;
        }
        return IFS_FS_CORRUPT;
    }
    const uint32_t size=fat12_meta_u32(e+28),blocks=size/unit+(size%unit!=0u);
    if(fat12_meta_u16(e+20) || blocks>limit-2u || blocks>FR_SLOTS-p->slot_count)
        return IFS_FS_CORRUPT;
    if(!blocks)return cluster?IFS_FS_CORRUPT:IFS_FS_OK;
    if(p->file_count>=FR_FILES)return IFS_FS_CORRUPT;
    FatRelocFile *f=&p->files[p->file_count];
    f->directory_sector=ds;f->directory_offset=(uint16_t)off;
    f->size=size;f->first=(uint16_t)p->slot_count;f->count=(uint16_t)blocks;
    for(uint32_t n=0u;n<blocks;++n){
        if(fr_cancel(w->host))return IFS_FS_BUSY;
        if(cluster<2u || cluster>=limit || p->owner[cluster])
            return IFS_FS_CORRUPT;
        uint32_t next=fr_entry(w->fat,cluster);
        if((n+1u==blocks && next<0xff8u) ||
           (n+1u<blocks && (next<2u || next>=limit)))
            return IFS_FS_CORRUPT;
        int rc=ifs_fs_host_read_bytes_v2(w->host,fr_offset(g,cluster),w->data,unit);
        if(rc!=IFS_FS_OK)return rc;
        p->slots[p->slot_count]=(FatRelocSlot){
            (uint16_t)cluster,(uint16_t)p->file_count,fr_hash(w->data,unit)};
        p->owner[cluster]=(uint16_t)(++p->slot_count);
        cluster=next;
    }
    ++p->file_count;
    return IFS_FS_OK;
}
/* The same scratch scheduler is dry-run before any mutation and executed
 * later against the validated allocation snapshot. */
static int fr_schedule(FatRelocPlan *,const IfsFsHostRuntimeV2 *,
                       uint8_t *,uint8_t *,uint8_t *,uint64_t *);
static int fr_plan(void *context,const char *path,uint32_t policy,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!common_session_valid(context) || !path)return IFS_FS_INVALID;
    if(path[0]!='/' || path[1] || (policy!=0u && policy!=10u))
        return IFS_FS_UNSUPPORTED;
    if(handle_count || common_session.reloc_plan || fat_reloc_generation==UINTPTR_MAX)return IFS_FS_BUSY;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsClassicFatVolume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    uint64_t errors=0u;
    rc=common_v2_check(context,0u,&errors);if(rc!=IFS_FS_OK)return rc;
    if(errors)return IFS_FS_CORRUPT;
    const uint32_t unit=g.cluster_bytes;
    const uint32_t fat_bytes=fat12_meta_live_span(&g,g.cluster_count+2u);
    const uint32_t limit=g.cluster_count+2u;
    FatRelocPlan *p=h->allocate(h->context,sizeof(*p));
    uint8_t *fat=h->allocate(h->context,fat_bytes);
    uint8_t *data=h->allocate(h->context,unit);
    if(!p || !fat || !data){rc=IFS_FS_NO_MEMORY;goto done;}
    memset(p,0,sizeof(*p));p->geometry=g;p->policy=policy;
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,fat_bytes);
    if(rc!=IFS_FS_OK)goto done;
    p->fat_digest=fr_hash(fat,fat_bytes);
    FrWalk walk={p,h,fat,data};
    rc=fat12_meta_walk_directories(h,&g,fat,fr_record,&walk);
    if(rc!=IFS_FS_OK)goto done;
    for(uint32_t c=2u;c<limit;++c){
        const uint16_t value=fr_entry(fat,c);
        if(!value){
            if(p->owner[c]){rc=IFS_FS_CORRUPT;goto done;}
            ++p->free_count;
        }else if(!p->owner[c]){
            if(value<limit || value<0xff0u || value>0xff7u){rc=IFS_FS_CORRUPT;goto done;}
            p->owner[c]=FR_PIN;
        }
    }
    /* Unlike an allocate-new-file strategy, the goal may occupy existing
     * movable file clusters. Execution resolves these overlaps through a
     * single free scratch cluster. Reserved and bad clusters remain pinned. */
    uint32_t cursor=2u;
    for(uint32_t i=0u;i<p->file_count;++i){
        FatRelocFile *f=&p->files[i];
        if(!f->count)continue;
        f->reserve=policy?(uint16_t)((f->count+9u)/10u):0u;
        const uint32_t need=(uint32_t)f->count+f->reserve;
        uint32_t run=0u;
        for(;cursor<limit;++cursor){
            run=p->owner[cursor]==FR_PIN?0u:run+1u;
            if(run==need)break;
        }
        if(cursor==limit){rc=IFS_FS_NO_SPACE;goto done;}
        f->target=(uint16_t)(cursor+1u-need);++cursor;
    }
    if(!p->free_count){
        for(uint32_t i=0u;i<p->file_count;++i){
            const FatRelocFile *f=&p->files[i];
            for(uint32_t j=0u;j<f->count;++j)
                if(p->slots[f->first+j].cluster!=f->target+j){
                    rc=IFS_FS_NO_SPACE;goto done;
                }
        }
    }
    /* Prove the exact schedule, including any temporary safe predecessor
     * required by a sector-straddling FAT12 link, before accepting a plan. */
    FatRelocPlan *trial=h->allocate(h->context,sizeof(*trial));
    if(!trial){rc=IFS_FS_NO_MEMORY;goto done;}
    memcpy(trial,p,sizeof(*trial));
    uint64_t ignored=0u;
    rc=fr_schedule(trial,h,NULL,NULL,NULL,&ignored);
    h->release(h->context,trial);
    if(rc!=IFS_FS_OK)goto done;
    common_session.reloc_plan=p;common_session.reloc_token=++fat_reloc_generation;
    *out=(void *)common_session.reloc_token;p=NULL;rc=IFS_FS_OK;
done:
    if(data)h->release(h->context,data);
    if(fat)h->release(h->context,fat);
    if(p)h->release(h->context,p);
    return rc;
}
static FatRelocPlan *fr_token(void *context,void *token)
{
    if(!common_session_valid(context) || !token ||
       (uintptr_t)token!=common_session.reloc_token)return NULL;
    return common_session.reloc_plan;
}
/* Update exactly the native allocation entry's bits, preserving every
 * adjacent packed entry and all mirror padding. FAT12 may span two sectors; only orphan allocation/reclamation can do so. */
static int fr_link(FatRelocPlan *p,uint8_t *fat,uint32_t cluster,uint16_t next)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsClassicFatVolume *g=&p->geometry;
    const uint32_t sector=g->bytes_per_sector,off=cluster+cluster/2u;
    const uint32_t base=(uint32_t)(g->fat_offset/sector);
    const uint16_t mask=(cluster&1u)?0xfff0u:0x0fffu;
    const uint16_t old=(uint16_t)((cluster&1u)?fr_entry(fat,cluster)<<4:fr_entry(fat,cluster));
    const uint16_t value=(uint16_t)((cluster&1u)?next<<4:next);
    uint8_t block[4096],verify[4096];
    for(uint32_t copy=g->fat_copies;copy>0u;--copy){
        for(uint32_t n=off/sector;n<=(off+1u)/sector;++n){
            const uint32_t target=base+(copy-1u)*g->sectors_per_fat+n;
            int rc=fat12_meta_read(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
            for(unsigned k=0u;k<2u;++k){
                if((off+k)/sector!=n)continue;
                const uint32_t at=(off+k)%sector;
                const uint8_t m=(uint8_t)(mask>>(8u*k)),o=(uint8_t)(old>>(8u*k)),v=(uint8_t)(value>>(8u*k));
                if((block[at]&m)!=(o&m))return IFS_FS_CORRUPT;
                block[at]=(uint8_t)((block[at]&~m)|(v&m));
            }
            rc=fat12_meta_write(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
            rc=fat12_meta_read(h,g,target,verify);if(rc!=IFS_FS_OK)return rc;
            if(memcmp(block,verify,sector))return IFS_FS_IO_ERROR;
        }
    }
    int rc=fat12_meta_flush(h);if(rc==IFS_FS_OK)fr_set(fat,cluster,next);
    return rc;
}
static int fr_split_entry(const IfsClassicFatVolume *g,uint32_t cluster)
{return (cluster+cluster/2u)%g->bytes_per_sector==g->bytes_per_sector-1u;}
static int fr_move(FatRelocPlan *p,uint32_t slot,uint32_t dest,
                   uint8_t *fat,uint8_t *data,uint8_t *copy,
                   uint64_t *moved)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsClassicFatVolume *g=&p->geometry;
    const uint32_t sector=g->bytes_per_sector,unit=g->cluster_bytes;
    if(slot>=p->slot_count || dest<2u || dest>=g->cluster_count+2u ||
       p->owner[dest] || fr_entry(fat,dest))
        return IFS_FS_CORRUPT;
    FatRelocSlot *s=&p->slots[slot];
    FatRelocFile *f=&p->files[s->file];
    const uint32_t src=s->cluster,logical=slot-f->first;
    if(src<2u || src>=g->cluster_count+2u || logical>=f->count ||
       p->owner[src]!=slot+1u)return IFS_FS_CORRUPT;
    const uint16_t next=fr_entry(fat,src);
    if((logical+1u<f->count && next!=p->slots[slot+1u].cluster) ||
       (logical+1u==f->count && next<0xff8u))return IFS_FS_CORRUPT;
    if(logical && fr_split_entry(g,p->slots[slot-1u].cluster))
        return IFS_FS_CORRUPT; /* the scheduler must move this predecessor first */
    if(fr_cancel(h))return IFS_FS_BUSY;
    uint8_t dir[4096];
    if(!logical){
        int rc=fat12_meta_read(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)return rc;
        uint8_t *e=dir+f->directory_offset;
        if(!e[0] || e[0]==0xe5u || (e[11]&0x18u) ||
           fat12_meta_u16(e+20) || fat12_meta_u16(e+26)!=src || fat12_meta_u32(e+28)!=f->size)
            return IFS_FS_CORRUPT;
        fat12_meta_p16(e+26,dest);
    }else if(fr_entry(fat,p->slots[slot-1u].cluster)!=src)
        return IFS_FS_CORRUPT;
    int rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,src),data,unit);
    if(rc!=IFS_FS_OK)return rc;
    if(fr_hash(data,unit)!=s->digest)return IFS_FS_CORRUPT;
    rc=ifs_fs_host_write_bytes_v2(h,fr_offset(g,dest),data,unit);
    if(rc!=IFS_FS_OK)return rc;
    rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
    rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,dest),copy,unit);
    if(rc!=IFS_FS_OK)return rc;
    if(memcmp(data,copy,unit))return IFS_FS_IO_ERROR;
    rc=fr_link(p,fat,dest,next);if(rc!=IFS_FS_OK)return rc;
    if(logical){
        rc=fr_link(p,fat,p->slots[slot-1u].cluster,(uint16_t)dest);if(rc!=IFS_FS_OK)return rc;
    }else{
        rc=fat12_meta_write(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)return rc;
        rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
        uint8_t verified[4096];
        rc=fat12_meta_read(h,g,f->directory_sector,verified);if(rc!=IFS_FS_OK)return rc;
        if(memcmp(dir,verified,sector))return IFS_FS_IO_ERROR;
    }
    rc=fr_link(p,fat,src,0u);if(rc!=IFS_FS_OK)return rc;
    p->owner[src]=0u;p->owner[dest]=(uint16_t)(slot+1u);
    s->cluster=(uint16_t)dest;
    const uint64_t remaining=f->size-(uint64_t)logical*unit;
    *moved+=remaining<unit?remaining:unit;
    return IFS_FS_OK;
}
/* Publish only bits changed by this stage, preserving unrelated packed
 * entries and mirror padding. Whole-sector I/O is required; all mirrors
 * reach durable storage before changing the live directory pointer. */
static int fr_foreign_fat(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                          uint8_t *fat,const uint8_t *after)
{
    uint32_t sector=g->bytes_per_sector,width=fat12_meta_live_span(g,g->cluster_count+2u)/g->bytes_per_sector;
    uint32_t base=(uint32_t)(g->fat_offset/sector);
    uint8_t block[4096],verify[4096];
    for(uint32_t copy=g->fat_copies;copy>0u;--copy){
        for(uint32_t n=0u;n<width;++n){
            const uint8_t *old=fat+(size_t)n*sector,*now=after+(size_t)n*sector;
            if(!memcmp(old,now,sector))continue;
            uint32_t target=base+(copy-1u)*g->sectors_per_fat+n;
            int rc=fat12_meta_read(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
            for(uint32_t k=0u;k<sector;++k){
                uint8_t mask=(uint8_t)(old[k]^now[k]);
                if((block[k]&mask)!=(old[k]&mask))return IFS_FS_CORRUPT;
                block[k]=(uint8_t)((block[k]&~mask)|(now[k]&mask));
            }
            rc=fat12_meta_write(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
            rc=fat12_meta_read(h,g,target,verify);if(rc!=IFS_FS_OK)return rc;
            if(memcmp(block,verify,sector))return IFS_FS_IO_ERROR;
        }
    }
    int rc=fat12_meta_flush(h);
    if(rc==IFS_FS_OK)memcpy(fat,after,(size_t)width*sector);
    return rc;
}
/* Fast path: move an entire disconnected replacement chain, not one
 * allocation entry at a time. The original chain stays reachable until
 * all replacement data and FAT mirrors are durable. Only the directory
 * head is a live splice; even FAT12 sector-straddling entries in the new
 * or retired chain are never live while being changed. */
static uint32_t fr_io_clusters(uint32_t unit)
{return unit<1048576u?1048576u/unit:1u;}
static int fr_move_file(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                        FatRelocFile *f,const uint16_t *dest,uint8_t *fat,
                        uint8_t *after,uint8_t *data,uint8_t *copy,uint64_t *moved)
{
    const IfsClassicFatVolume *g=&p->geometry;
    const uint32_t unit=g->cluster_bytes,sector=g->bytes_per_sector;
    const uint32_t fat_bytes=fat12_meta_live_span(g,g->cluster_count+2u);
    if(fr_cancel(h))return IFS_FS_BUSY;
    for(uint32_t j=0u;j<f->count;++j){
        const uint32_t slot=f->first+j,src=p->slots[slot].cluster,d=dest[j];
        if(src<2u || src>=g->cluster_count+2u || d<2u ||
           d>=g->cluster_count+2u || p->owner[src]!=slot+1u || p->owner[d])
            return IFS_FS_CORRUPT;
        if(fat && (fr_entry(fat,d) ||
           (j+1u<f->count?fr_entry(fat,src)!=p->slots[slot+1u].cluster:
                           fr_entry(fat,src)<0xff8u)))return IFS_FS_CORRUPT;
    }
    if(fat){
        uint8_t dir[4096],verified[4096];
        int rc=fat12_meta_read(h,g,f->directory_sector,dir);
        if(rc!=IFS_FS_OK)return rc;
        uint8_t *e=dir+f->directory_offset;
        if(!e[0] || e[0]==0xe5u || (e[11]&0x18u) ||
           fat12_meta_u16(e+20) ||
           fat12_meta_u16(e+26)!=p->slots[f->first].cluster ||
           fat12_meta_u32(e+28)!=f->size)return IFS_FS_CORRUPT;
        /* Gather fragmented sources into bounded contiguous target writes. */
        const uint32_t limit=fr_io_clusters(unit);
        for(uint32_t j=0u;j<f->count;){
            if(fr_cancel(h))return IFS_FS_BUSY;
            uint32_t n=1u;
            while(n<limit && j+n<f->count && dest[j+n]==dest[j]+n)++n;
            for(uint32_t k=0u;k<n;){
                const uint32_t src=p->slots[f->first+j+k].cluster;
                uint32_t run=1u;
                while(k+run<n && p->slots[f->first+j+k+run].cluster==src+run)++run;
                rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,src),data+(size_t)k*unit,run*unit);
                if(rc!=IFS_FS_OK)return rc;
                for(uint32_t x=0u;x<run;++x)
                    if(fr_hash(data+(size_t)(k+x)*unit,unit)!=p->slots[f->first+j+k+x].digest)
                        return IFS_FS_CORRUPT;
                k+=run;
            }
            rc=ifs_fs_host_write_bytes_v2(h,fr_offset(g,dest[j]),data,n*unit);
            if(rc!=IFS_FS_OK)return rc;
            j+=n;
        }
        rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
        for(uint32_t j=0u;j<f->count;){
            if(fr_cancel(h))return IFS_FS_BUSY;
            uint32_t n=1u;
            while(n<limit && j+n<f->count && dest[j+n]==dest[j]+n)++n;
            rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,dest[j]),copy,n*unit);
            if(rc!=IFS_FS_OK)return rc;
            for(uint32_t k=0u;k<n;++k)
                if(fr_hash(copy+(size_t)k*unit,unit)!=p->slots[f->first+j+k].digest)
                    return IFS_FS_IO_ERROR;
            j+=n;
        }
        /* Stage every new link together, including the original EOC value. */
        memcpy(after,fat,fat_bytes);
        const uint16_t end=fr_entry(fat,p->slots[f->first+f->count-1u].cluster);
        for(uint32_t j=0u;j<f->count;++j)
            fr_set(after,dest[j],j+1u<f->count?dest[j+1u]:end);
        rc=fr_foreign_fat(h,g,fat,after);if(rc!=IFS_FS_OK)return rc;
        /* This single native pointer switch publishes the replacement. */
        fat12_meta_p16(e+26,dest[0]);
        rc=fat12_meta_write(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)return rc;
        rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
        rc=fat12_meta_read(h,g,f->directory_sector,verified);if(rc!=IFS_FS_OK)return rc;
        if(memcmp(dir,verified,sector))return IFS_FS_IO_ERROR;
        /* Old chain is now disconnected; retire it in one FAT update. */
        memcpy(after,fat,fat_bytes);
        for(uint32_t j=0u;j<f->count;++j)fr_set(after,p->slots[f->first+j].cluster,0u);
        rc=fr_foreign_fat(h,g,fat,after);if(rc!=IFS_FS_OK)return rc;
        *moved+=f->size;
    }
    for(uint32_t j=0u;j<f->count;++j){
        const uint32_t slot=f->first+j;
        p->owner[p->slots[slot].cluster]=0u;
        p->owner[dest[j]]=(uint16_t)(slot+1u);
        p->slots[slot].cluster=dest[j];
    }
    return IFS_FS_OK;
}
/* Use whole-file splices whenever available space permits. Evacuate
 * obstructing files into free clusters outside all final allocations and
 * growth gaps, then place files directly. Near-full volumes still use
 * the existing dependency solver; both paths are simulated before writes. */
static int fr_bulk_schedule(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                            const uint16_t *goal,uint8_t *fat,uint8_t *data,
                            uint8_t *copy,uint64_t *moved)
{
    const uint32_t end=p->geometry.cluster_count+2u;
    uint16_t *dest=h->allocate(h->context,(size_t)end*sizeof(*dest));
    uint8_t *protected=h->allocate(h->context,end);
    uint8_t *after=fat?h->allocate(h->context,fat12_meta_live_span(&p->geometry,end)):NULL;
    int rc=IFS_FS_NO_MEMORY;
    if(!dest || !protected || (fat && !after))goto done;
    memset(protected,0,end);
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        for(uint32_t j=0u;j<(uint32_t)f->count+f->reserve;++j)protected[f->target+j]=1u;
    }
    for(unsigned pass=0u;pass<2u;++pass){
        for(uint32_t i=0u;i<p->file_count;++i){
            FatRelocFile *f=&p->files[i];
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            if(!f->count)continue;
            int placed=1,free=1,obstructs=0;
            for(uint32_t j=0u;j<f->count;++j){
                const uint32_t src=p->slots[f->first+j].cluster,target=f->target+j;
                if(src!=target)placed=0;
                if(p->owner[target])free=0;
                if(protected[src])obstructs=1;
                dest[j]=(uint16_t)target;
            }
            if(placed)continue;
            if(!free){
                if(pass || !obstructs)continue;
                uint32_t n=0u;
                for(uint32_t c=2u;c<end && n<f->count;++c)
                    if(!p->owner[c] && !goal[c] && !protected[c])dest[n++]=(uint16_t)c;
                if(n!=f->count)continue;
            }
            rc=fr_move_file(p,h,f,dest,fat,after,data,copy,moved);
            if(rc!=IFS_FS_OK)goto done;
        }
    }
    rc=IFS_FS_OK;
done:
    if(after)h->release(h->context,after);
    if(protected)h->release(h->context,protected);
    if(dest)h->release(h->context,dest);
    return rc;
}
/* Temporary space is selected from the live ownership map. Do not use a
 * pending destination, a pinned cluster or an ancestor's pending scratch. */
static uint32_t fr_scratch(const FatRelocPlan *p,const uint8_t *avoid,int single_sector)
{
    for(uint32_t c=2u;c<p->geometry.cluster_count+2u;++c)
        if(!p->owner[c] && !avoid[c] &&
           (!single_sector || !fr_split_entry(&p->geometry,c)))return c;
    return 0u;
}
static int fr_step(FatRelocPlan *p,uint32_t slot,uint32_t dest,
                   uint8_t *fat,uint8_t *data,uint8_t *copy,
                   uint64_t *moved)
{
    if(fat)return fr_move(p,slot,dest,fat,data,copy,moved);
    uint32_t src=p->slots[slot].cluster;
    if(p->owner[src]!=slot+1u || p->owner[dest])return IFS_FS_CORRUPT;
    p->owner[src]=0u;p->owner[dest]=(uint16_t)(slot+1u);
    p->slots[slot].cluster=(uint16_t)dest;
    return IFS_FS_OK;
}
/* A live FAT12 predecessor that crosses a sector boundary cannot be safely
 * switched by two independent sector writes. Move that predecessor into
 * a non-straddling scratch cluster first, then restore it. Recursion only
 * walks toward the file head; at most the number of straddling FAT entries.
 * The dry-run proves scratch availability for every such temporary move. */
static int fr_place(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                    uint32_t slot,uint32_t dest,uint8_t *avoid,
                    uint8_t *fat,uint8_t *data,uint8_t *copy,
                    uint64_t *moved)
{
    if(fr_cancel(h))return IFS_FS_BUSY;
    if(slot>=p->slot_count || dest<2u || dest>=p->geometry.cluster_count+2u ||
       p->owner[dest])return IFS_FS_CORRUPT;
    const FatRelocFile *f=&p->files[p->slots[slot].file];
    uint8_t saved=avoid[dest];avoid[dest]=1u;
    int rc;
    if(slot>f->first &&
       fr_split_entry(&p->geometry,p->slots[slot-1u].cluster)){
        const uint32_t previous=p->slots[slot-1u].cluster;
        uint32_t spare=fr_scratch(p,avoid,1);
        if(!spare){rc=IFS_FS_NO_SPACE;goto done;}
        rc=fr_place(p,h,slot-1u,spare,avoid,fat,data,copy,moved);
        if(rc!=IFS_FS_OK)goto done;
        rc=fr_step(p,slot,dest,fat,data,copy,moved);
        if(rc!=IFS_FS_OK)goto done;
        rc=fr_place(p,h,slot-1u,previous,avoid,fat,data,copy,moved);
    }else rc=fr_step(p,slot,dest,fat,data,copy,moved);
done:
    avoid[dest]=saved;
    return rc;
}
/* Drain open dependency paths directly to their final destinations. Only
 * a closed permutation cycle needs an extra scratch move. The same code
 * runs against a trial ownership map before any actual disk writes. */
static int fr_drain(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                    const uint16_t *goal,uint32_t free_cluster,uint8_t *avoid,
                    uint8_t *fat,uint8_t *data,uint8_t *copy,uint64_t *moved)
{
    while(goal[free_cluster]){
        const uint32_t slot=goal[free_cluster]-1u,src=p->slots[slot].cluster;
        int rc=fr_place(p,h,slot,free_cluster,avoid,fat,data,copy,moved);
        if(rc!=IFS_FS_OK)return rc;
        free_cluster=src;
    }
    return IFS_FS_OK;
}
static int fr_schedule(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                       uint8_t *fat,uint8_t *data,uint8_t *copy,uint64_t *moved)
{
    uint8_t avoid[FR_SLOTS]={0};
    uint16_t *goal=h->allocate(h->context,(size_t)FR_SLOTS*sizeof(*goal));
    if(!goal)return IFS_FS_NO_MEMORY;
    memset(goal,0,(size_t)FR_SLOTS*sizeof(*goal));
    int rc=IFS_FS_OK;
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        for(uint32_t j=0u;j<f->count;++j)goal[f->target+j]=(uint16_t)(f->first+j+1u);
    }
    rc=fr_bulk_schedule(p,h,goal,fat,data,copy,moved);
    if(rc!=IFS_FS_OK)goto done;
    for(uint32_t c=2u;c<p->geometry.cluster_count+2u;++c){
        if(!p->owner[c] && goal[c]){
            rc=fr_drain(p,h,goal,c,avoid,fat,data,copy,moved);
            if(rc!=IFS_FS_OK)goto done;
        }
    }
    uint32_t spare=2u;
    for(uint32_t slot=0u;slot<p->slot_count;++slot){
        const FatRelocFile *f=&p->files[p->slots[slot].file];
        const uint32_t target=f->target+slot-f->first;
        if(p->slots[slot].cluster==target)continue;
        while(spare<p->geometry.cluster_count+2u && (p->owner[spare] || goal[spare]))++spare;
        if(spare==p->geometry.cluster_count+2u){rc=IFS_FS_NO_SPACE;goto done;}
        const uint32_t src=p->slots[slot].cluster;
        rc=fr_place(p,h,slot,spare,avoid,fat,data,copy,moved);if(rc!=IFS_FS_OK)goto done;
        rc=fr_drain(p,h,goal,src,avoid,fat,data,copy,moved);if(rc!=IFS_FS_OK)goto done;
    }
done:
    h->release(h->context,goal);return rc;
}
static int fr_execute(void *context,void *token,uint64_t *moved)
{
    if(!moved)return IFS_FS_INVALID;
    *moved=0u;
    FatRelocPlan *p=fr_token(context,token);
    if(!p)return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsClassicFatVolume *g=&p->geometry;
    if(!fat12_meta_media_writable(h,g))return IFS_FS_ACCESS;
    if(p->executed)return IFS_FS_BUSY;
    const uint32_t unit=g->cluster_bytes;
    const uint32_t fat_bytes=fat12_meta_live_span(g,g->cluster_count+2u);
    uint8_t *fat=h->allocate(h->context,fat_bytes);
    const uint32_t io_bytes=fr_io_clusters(unit)*unit;
    uint8_t *data=h->allocate(h->context,io_bytes),*copy=h->allocate(h->context,io_bytes);
    int rc=IFS_FS_NO_MEMORY;
    if(!fat || !data || !copy)goto done;
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,fat,fat_bytes);
    if(rc!=IFS_FS_OK)goto done;
    if(fr_hash(fat,fat_bytes)!=p->fat_digest){rc=IFS_FS_CORRUPT;goto done;}
    /* FatFs caches cannot coexist with direct provider-owned metadata
     * transactions. Close the native mount, retain its callback transport,
     * and remount it only after all checkpoints have completed. */
    IfsFatfsIo io=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto done;}
    p->executed=-1;
    rc=fr_schedule(p,h,fat,data,copy,moved);
    if(rc!=IFS_FS_OK)goto fault;
    if(attach(&io)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    p->executed=1;rc=IFS_FS_OK;goto done;
fault:
    /* Stop after a failed native update; check native allocation and mirrors. */
    common_session.mutation_fault=1;
done:
    if(copy)h->release(h->context,copy);
    if(data)h->release(h->context,data);
    if(fat)h->release(h->context,fat);
    return rc;
}
static int fr_verify(void *context,void *token)
{
    FatRelocPlan *p=fr_token(context,token);
    if(!p || p->executed!=1)return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsClassicFatVolume *g=&p->geometry;
    uint64_t errors=0u;
    int rc=common_v2_check(context,0u,&errors);if(rc!=IFS_FS_OK)return rc;
    if(errors)return IFS_FS_CORRUPT;
    uint8_t *fat=h->allocate(h->context,(size_t)fat12_meta_live_span(g,g->cluster_count+2u));
    uint8_t *data=h->allocate(h->context,g->cluster_bytes);
    if(!fat || !data){rc=IFS_FS_NO_MEMORY;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,fat,fat12_meta_live_span(g,g->cluster_count+2u));
    if(rc!=IFS_FS_OK)goto done;
    uint32_t free_count=0u;
    for(uint32_t c=2u;c<g->cluster_count+2u;++c)
        if(!fr_entry(fat,c))++free_count;
    if(free_count!=p->free_count){rc=IFS_FS_CORRUPT;goto done;}
    uint8_t dir[4096];
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        rc=fat12_meta_read(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)goto done;
        const uint8_t *e=dir+f->directory_offset;
        if(!e[0] || e[0]==0xe5u || (e[11]&0x18u) || fat12_meta_u16(e+20) ||
           fat12_meta_u16(e+26)!=(f->count?f->target:0u) || fat12_meta_u32(e+28)!=f->size){
            rc=IFS_FS_CORRUPT;goto done;
        }
        for(uint32_t j=0u;j<f->count;++j){
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            const uint32_t cluster=f->target+j,next=fr_entry(fat,cluster);
            if(p->slots[f->first+j].cluster!=cluster ||
               (j+1u<f->count && next!=cluster+1u) ||
               (j+1u==f->count && next<0xff8u)){
                rc=IFS_FS_CORRUPT;goto done;
            }
            rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,cluster),data,g->cluster_bytes);
            if(rc!=IFS_FS_OK)goto done;
            if(fr_hash(data,g->cluster_bytes)!=p->slots[f->first+j].digest){
                rc=IFS_FS_CORRUPT;goto done;
            }
        }
        for(uint32_t j=0u;j<f->reserve;++j)
            if(fr_entry(fat,f->target+f->count+j)){rc=IFS_FS_CORRUPT;goto done;}
    }
    rc=IFS_FS_OK;
done:
    if(data)h->release(h->context,data);
    if(fat)h->release(h->context,fat);
    return rc;
}
/* Recover complete, disconnected chains on a conventional FAT volume.
 * A damaged reachable chain or ambiguous mirror is refused before mutation.
 * Orphan-only cycles and shared tails are split without losing any cluster. Preserve the entire allocated extent because
 * the original logical length and filename cannot be reconstructed. */
typedef struct {uint32_t first,bytes;char path[20];} FrLost;
static int fr_lost_candidate(const FatRelocPlan *p,const uint8_t *fat,uint32_t c)
{
    uint32_t v=fr_entry(fat,c);
    return !p->owner[c] && v && !(v>=p->geometry.cluster_count+2u && v>=0xff0u && v<=0xff7u);
}
static int fr_recover_foreign(void *context,const IfsClassicFatVolume *g,uint64_t *repaired)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    if(!fat12_meta_media_writable(h,g))return IFS_FS_ACCESS;
    const uint32_t limit=g->cluster_count+2u,sector=g->bytes_per_sector;
    const uint32_t bytes=fat12_meta_live_span(g,g->cluster_count+2u);
    FatRelocPlan *p=h->allocate(h->context,sizeof(*p));
    uint8_t *fat=h->allocate(h->context,bytes),*mirror=h->allocate(h->context,bytes);
    uint8_t *data=h->allocate(h->context,g->cluster_bytes);
    uint8_t *incoming=h->allocate(h->context,limit);
    FrLost *lost=h->allocate(h->context,(size_t)limit*sizeof(*lost));
    uint32_t orphaned=0u,claimed=0u,count=0u;
    int rc=IFS_FS_NO_MEMORY;
    if(!p || !fat || !mirror || !data || !incoming || !lost)goto done;
    memset(p,0,sizeof(*p));p->geometry=*g;
    memset(incoming,0,limit);
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,fat,bytes);
    if(rc!=IFS_FS_OK)goto done;
    for(uint32_t k=1u;k<g->fat_copies;++k){
        rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset+(uint64_t)k*fat12_meta_table_span(g),mirror,bytes);
        if(rc!=IFS_FS_OK)goto done;
        for(uint32_t n=0u;n<limit;++n)
            if(fr_entry(fat,n)!=fr_entry(mirror,n)){rc=IFS_FS_CORRUPT;goto done;}
    }
    uint64_t namespace_errors=0;
    rc=ns_scan(context,0,&namespace_errors);
    if(rc!=IFS_FS_OK || namespace_errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto done;}
    FrWalk walk={p,h,fat,data};
    rc=fat12_meta_walk_directories(h,g,fat,fr_record,&walk);
    if(rc!=IFS_FS_OK)goto done;
    /* Plan the orphan graph on a separate FAT image. Preserve live
     * ownership and cut only outgoing orphan edges. A head-first pass
     * preserves maximum useful chain structure; a second pass starts
     * at the lowest numbered unclaimed cluster of each remaining cycle.
     * A shared tail is assigned once, never duplicated or freed. */
    memcpy(mirror,fat,bytes);
    for(uint32_t n=2u;n<limit;++n){
        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
        if(!fr_lost_candidate(p,fat,n))continue;
        ++orphaned;
        uint32_t next=fr_entry(fat,n);
        if(next>=0xff8u)continue;
        if(next<2u || next>=limit || !fr_lost_candidate(p,fat,next))
            fr_set(mirror,n,0xfffu);
        else incoming[next]=1u;
    }
    for(unsigned pass=0;pass<2;++pass)for(uint32_t n=2u;n<limit;++n){
        if((!pass && incoming[n]) || !fr_lost_candidate(p,fat,n))continue;
        uint32_t current=n,blocks=0u;
        for(;;){
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            if(current<2u || current>=limit || !fr_lost_candidate(p,fat,current)){
                rc=IFS_FS_CORRUPT;goto done;
            }
            p->owner[current]=FR_PIN;++blocks;++claimed;
            uint32_t next=fr_entry(mirror,current);
            if(next>=0xff8u)break;
            if(p->owner[next]){
                fr_set(mirror,current,0xfffu);break;
            }
            current=next;
        }
        uint64_t size=(uint64_t)blocks*g->cluster_bytes;
        if(size>UINT32_MAX){rc=IFS_FS_UNSUPPORTED;goto done;}
        lost[count].first=n;lost[count].bytes=(uint32_t)size;++count;
    }
    if(claimed!=orphaned){rc=IFS_FS_CORRUPT;goto done;}
    /* A fixed FAT12/16 root cannot grow. Verify all required directory
     * slots and unique 8.3 names before creating any recovered file. */
    uint8_t buf[4096];uint32_t free_slots=0u;int ended=0;
    for(uint32_t n=0u;n<g->root_entries;++n){
        uint32_t off=n*32u;
        if(!ended && !(off%sector)){
            rc=fat12_meta_read(h,g,(uint32_t)(g->root_offset/sector)+off/sector,buf);
            if(rc!=IFS_FS_OK)goto done;
        }
        if(!ended && !buf[off%sector])ended=1;
        if(ended || buf[off%sector]==0xe5u)++free_slots;
    }
    if(count>free_slots){rc=IFS_FS_NO_SPACE;goto done;}
    uint32_t id=0u;
    const char hex[]="0123456789ABCDEF";
    for(uint32_t n=0u;n<count;++n){
        for(;;){
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            if(id>g->root_entries+count){rc=IFS_FS_NO_SPACE;goto done;}
            char *path=lost[n].path;
            memcpy(path,"0:/F0000000.CHK",16u);
            uint32_t value=id++;
            for(uint32_t k=0u;k<7u;++k){path[10u-k]=hex[value&15u];value>>=4;}
            FILINFO info={0};FRESULT fr=f_stat(path,&info);
            if(fr==FR_NO_FILE)break;
            if(fr!=FR_OK){rc=fat_status(fr);goto done;}
        }
    }
    if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
    if(memcmp(fat,mirror,bytes)){
        IfsFatfsIo transport=device;
        if(detach()!=0){common_session.mutation_fault=1;rc=IFS_FS_IO_ERROR;goto done;}
        rc=fr_foreign_fat(h,g,fat,mirror);
        if(rc!=IFS_FS_OK || attach(&transport)!=0){
            common_session.mutation_fault=1;if(rc==IFS_FS_OK)rc=IFS_FS_IO_ERROR;goto done;
        }
    }
    /* Once the FAT graph is durable, publish its directory entries.
     * Interrupted publication can leave independent recoverable chains. */
    for(uint32_t n=0u;n<count;++n){
        FRESULT fr=f_ifs_link_orphan(lost[n].path,lost[n].first,lost[n].bytes);
        if(fr!=FR_OK){common_session.mutation_fault=1;rc=fat_status(fr);goto done;}
    }
    uint64_t errors=0u;rc=common_v2_check(context,0u,&errors);
    if(rc==IFS_FS_OK && errors)rc=IFS_FS_CORRUPT;
    if(rc==IFS_FS_OK)*repaired=count;
done:
    if(lost)h->release(h->context,lost);
    if(incoming)h->release(h->context,incoming);
    if(data)h->release(h->context,data);
    if(mirror)h->release(h->context,mirror);
    if(fat)h->release(h->context,fat);
    if(p)h->release(h->context,p);
    return rc;
}
static int fr_recover(void *context,uint32_t flags,uint64_t *repaired)
{
    if(!repaired)return IFS_FS_INVALID;
    *repaired=0u;
    if(!common_session_valid(context) || flags)return IFS_FS_INVALID;
    if(common_session.host.capabilities&IFS_FS_HOST_READ_ONLY)return IFS_FS_ACCESS;
    if(handle_count || common_session.reloc_plan)return IFS_FS_BUSY;
    IfsClassicFatVolume g;
    int rc=fr_geometry(&common_session.host,&g);if(rc!=IFS_FS_OK)return rc;
    return fr_recover_foreign(context,&g,repaired);
}
static int guarded_fr_plan(void *v,const char *path,uint32_t policy,void **p)
{
    if(p)*p=NULL;
    if(!v2_enter_volume(v))return IFS_FS_BUSY;
    return v2_leave_operation(fr_plan(v,path,policy,p));
}
static int guarded_fr_execute(void *v,void *p,uint64_t *moved)
{
    if(moved)*moved=0u;
    if(!v2_enter_volume(v))return IFS_FS_BUSY;
    return v2_leave_operation(fr_execute(v,p,moved));
}
static int guarded_fr_verify(void *v,void *p)
{
    if(!v2_enter_volume(v))return IFS_FS_BUSY;
    return v2_leave_operation(fr_verify(v,p));
}
static int guarded_fr_recover(void *v,uint32_t flags,uint64_t *repaired)
{
    if(repaired)*repaired=0u;
    if(!v2_enter_volume(v))return IFS_FS_BUSY;
    return v2_leave_operation(fr_recover(v,flags,repaired));
}
static void guarded_fr_release(void *v,void *p)
{
    if(!v2_enter_volume(v))return;
    if(common_session.mounted && v && (uintptr_t)v==common_session.active_handle &&
       p && (uintptr_t)p==common_session.reloc_token)fat_reloc_discard();
    (void)v2_leave_operation(IFS_FS_OK);
}
#endif

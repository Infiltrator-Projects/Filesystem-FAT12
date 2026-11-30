/* SPDX-License-Identifier: GPL-3.0-or-later
 * FAT12 provider-owned redo journal. Standard FAT data, directories and
 * allocation tables remain unchanged in format. Native formatting reserves
 * 64 sectors, identifies that reservation with an OEM tag, and initializes
 * two independent commit headers. No external journal, device pathname or
 * retired worker ABI is used. The host supplies bounded storage and durable
 * barriers only. Foreign FAT media can still use the same CORE engine.
 *
 * Protocol: write and flush every replacement metadata sector; publish
 * both checksummed commit headers; flush before checkpointing; apply all
 * replacements; flush; clear both headers. Replay is idempotent. A single
 * damaged/torn header cannot discard a valid committed transaction. Any
 * ambiguous geometry, conflicting header or invalid payload fails closed.
 * This implementation requires equal filesystem/logical/physical sector
 * sizes for mutations; cross-sector journal atomicity is not assumed.
 */
#ifndef IFS_FAT12_NATIVE_JOURNAL_H
#define IFS_FAT12_NATIVE_JOURNAL_H
#define FJ_RESERVED 64u
#define FJ_FIRST_DATA 3u
#define FJ_MAX_PATCH 60u
#define FJ_RECORD 32u
#define FJ_OEM "IFSJFAT1"
#define FJ_MAGIC "IFSJ12V1"

typedef struct {
    uint32_t sector;
    const uint8_t *data;
} FjPatch;
static uint32_t fj_u16(const uint8_t *p)
{return (uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t fj_u32(const uint8_t *p)
{return fj_u16(p)|(fj_u16(p+2)<<16);}
static void fj_p16(uint8_t *p,uint32_t n)
{p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void fj_p32(uint8_t *p,uint32_t n)
{fj_p16(p,n);fj_p16(p+2,n>>16);}
static uint32_t fj_crc(const uint8_t *p,uint32_t n)
{
    uint32_t crc=UINT32_MAX;
    for(uint32_t i=0u;i<n;++i){
        crc^=p[i];
        for(unsigned j=0u;j<8u;++j)
            crc=(crc>>1)^((crc&1u)?UINT32_C(0xedb88320):0u);
    }
    return ~crc;
}
/* Only live allocation entries are needed by native maintenance.
 * Keep the physical copy stride independent of the bounded working set. */
static uint32_t fj_table_span(const IfsClassicFatVolume *g)
{return (uint32_t)g->sectors_per_fat*g->bytes_per_sector;}
static uint32_t fj_live_span(const IfsClassicFatVolume *g,uint32_t limit)
{
    uint32_t sector=g->bytes_per_sector;
    if(limit<3u || !sector)return 0u;
#if IFS_FATFS_ONLY == 12
    uint32_t last=limit-1u,used=last+last/2u+2u;
#else
    uint32_t used=limit*2u;
#endif
    return ((used+sector-1u)/sector)*sector;
}
static int fj_read(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                   uint32_t sector,void *data)
{
    if(sector>=g->total_sectors)return IFS_FS_CORRUPT;
    return ifs_fs_host_read_bytes_v2(h,(uint64_t)sector*g->bytes_per_sector,
                                     data,g->bytes_per_sector);
}
static int fj_write(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                    uint32_t sector,const void *data)
{
    if(sector>=g->total_sectors)return IFS_FS_CORRUPT;
    return ifs_fs_host_write_bytes_v2(h,(uint64_t)sector*g->bytes_per_sector,
                                      data,g->bytes_per_sector);
}
static int fj_flush(const IfsFsHostRuntimeV2 *h)
{return h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK;}
/* Ordered conventional maintenance needs an exclusive durable logical
 * block transport, not physical-sector atomicity. The redo journal uses
 * the stricter contract below because its two headers must not share a
 * physical failure domain. */
static int fj_media_writable(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g)
{
    return ifs_fs_host_v2_valid(h) && !(h->capabilities&IFS_FS_HOST_READ_ONLY) &&
           h->logical_sector_bytes==g->bytes_per_sector;
}
static int fj_writable(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g)
{
    return fj_media_writable(h,g) && h->physical_sector_bytes==g->bytes_per_sector;
}
/* Bind headers to the BPB's stable allocation geometry and volume serial.
 * Root directory labels and ordinary file edits do not alter this identity. */
static int fj_identity(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                       uint32_t *identity)
{
    uint8_t boot[512];
    int rc=ifs_fs_host_read_bytes_v2(h,0u,boot,sizeof boot);
    if(rc!=IFS_FS_OK)return rc;
    if(memcmp(boot+3,FJ_OEM,8u))return IFS_FS_NOT_FOUND;
    if(g->fat_offset<(uint64_t)FJ_RESERVED*g->bytes_per_sector ||
       !g->fat_copies || g->fat_copies>4u || !g->root_entries ||
       g->fat_offset%g->bytes_per_sector ||
       g->root_offset%g->bytes_per_sector ||
       g->data_offset%g->bytes_per_sector)
        return IFS_FS_CORRUPT;
    /* The mutable Linux dirty bit is not volume identity. Existing clean
     * journal headers retain the identical checksum. */
    boot[37]&=(uint8_t)~1u;
    *identity=fj_crc(boot+11,32u);
    return IFS_FS_OK;
}
static void fj_make_header(uint8_t *b,const IfsClassicFatVolume *g,
                           uint32_t identity,const FjPatch *p,uint32_t count)
{
    const uint32_t sector=g->bytes_per_sector;
    memset(b,0,sector);
    memcpy(b,FJ_MAGIC,8u);fj_p32(b+8,identity);fj_p32(b+12,count);
    fj_p32(b+16,sector);
    for(uint32_t i=0u;i<count;++i){
        fj_p32(b+FJ_RECORD+i*8u,p[i].sector);
        fj_p32(b+FJ_RECORD+i*8u+4u,fj_crc(p[i].data,sector));
    }
    fj_p32(b+20,fj_crc(b,sector));
}
static int fj_header_valid(uint8_t *b,const IfsClassicFatVolume *g,uint32_t identity)
{
    const uint32_t sector=g->bytes_per_sector,count=fj_u32(b+12);
    if(memcmp(b,FJ_MAGIC,8u) || fj_u32(b+8)!=identity ||
       fj_u32(b+16)!=sector || fj_u32(b+24) || fj_u32(b+28) ||
       count>FJ_MAX_PATCH || FJ_RECORD+8u*count>sector ||
       FJ_FIRST_DATA+count>FJ_RESERVED)return 0;
    const uint32_t stored=fj_u32(b+20);
    fj_p32(b+20,0u);uint32_t calculated=fj_crc(b,sector);fj_p32(b+20,stored);
    return stored==calculated;
}
/* Prefer any valid committed header over a clean header. Both represent
 * the same transaction if both are committed; no generation guessing. */
static int fj_select(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                     uint32_t identity,uint8_t *out)
{
    uint8_t other[4096];const uint32_t sector=g->bytes_per_sector;
    int rc=fj_read(h,g,1u,out);if(rc!=IFS_FS_OK)return rc;
    rc=fj_read(h,g,2u,other);if(rc!=IFS_FS_OK)return rc;
    const int a=fj_header_valid(out,g,identity),b=fj_header_valid(other,g,identity);
    if(!a&&!b)return IFS_FS_CORRUPT;
    if(a&&b&&fj_u32(out+12)&&fj_u32(other+12)&&memcmp(out,other,sector))
        return IFS_FS_CORRUPT;
    if(!a || (b&&!fj_u32(out+12)&&fj_u32(other+12)))memcpy(out,other,sector);
    return IFS_FS_OK;
}
/* Traverse native directory allocation only, without interpreting file data
 * as directory entries. Directory clusters are pinned by the relocator,
 * so their links remain invariant even during interrupted checkpoints.
 * Use a bounded queue and reject repeated/invalid directory links. */
typedef int (*FjDirVisit)(void *,const uint8_t *,uint32_t,uint32_t);
static int fj_walk_directories_mode(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                               const uint8_t *fat,FjDirVisit visit,void *context,int repair)
{
    const uint32_t limit=g->cluster_count+2u,sector=g->bytes_per_sector;
    const uint32_t unit=g->cluster_bytes,per=unit/sector;
    const uint32_t root=(uint32_t)(g->root_offset/sector);
    const uint32_t data=(uint32_t)(g->data_offset/sector);
    uint16_t *queue=h->allocate(h->context,(size_t)limit*sizeof(*queue));
    uint8_t *seen=h->allocate(h->context,limit);
    uint8_t buf[4096];
    int rc=IFS_FS_NO_MEMORY;
    if(!queue || !seen)goto done;
    memset(seen,0,limit);
    uint32_t count=0u,head=0u,cluster=0u;
    /* Root is a synthetic directory with no FAT allocation. Subsequent
     * iterations follow one queued subdirectory chain, including sectors
     * after an end marker for allocation validation (not entry parsing). */
    for(;;){
        int ended=0;
        do {
            uint32_t base,nsectors;
            if(!cluster){base=root;nsectors=data-root;}
            else{
                if(cluster<2u || cluster>=limit || seen[cluster]){
                    rc=IFS_FS_CORRUPT;goto done;
                }
                seen[cluster]=1u;
                base=data+(cluster-2u)*per;nsectors=per;
            }
            for(uint32_t s=0u;s<nsectors && !ended;++s){
                rc=fj_read(h,g,base+s,buf);if(rc!=IFS_FS_OK)goto done;
                for(uint32_t off=0u;off<sector;off+=32u){
                    if(!cluster && ((uint64_t)s*sector+off)/32u>=g->root_entries){
                        ended=1;break;
                    }
                    const uint8_t *e=buf+off;
                    if(!e[0]){ended=1;break;}
                    if(e[0]==0xe5u || e[11]==0x0fu || (e[11]&0x08u))continue;
                    if(e[11]&0x10u){
                        if(e[0]=='.' && (e[1]==' ' || (e[1]=='.' && e[2]==' ')))continue;
                        uint32_t child=fj_u16(e+26);
                        if((!repair && fj_u16(e+20)) || child<2u || child>=limit ||
                           count>=limit){
                            rc=IFS_FS_CORRUPT;goto done;
                        }
                        queue[count++]=(uint16_t)child;
                    }
                    rc=visit(context,e,base+s,off);
                    if(rc!=IFS_FS_OK)goto done;
                }
            }
            if(!cluster)break;
            uint32_t at=cluster+cluster/2u;
            uint32_t next=fj_u16(fat+at);
            next=(cluster&1u)?next>>4:next&0xfffu;
            if(next>=0xff8u)break;
            if(next<2u || next>=limit){rc=IFS_FS_CORRUPT;goto done;}
            cluster=next;
        }while(1);
        if(head==count)break;
        cluster=queue[head++];
    }
    rc=IFS_FS_OK;
done:
    if(seen)h->release(h->context,seen);
    if(queue)h->release(h->context,queue);
    return rc;
}
static int fj_walk_directories(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                               const uint8_t *fat,FjDirVisit visit,void *context)
{return fj_walk_directories_mode(h,g,fat,visit,context,0);}
/* A directory post-image must modify only one regular file's starting
 * cluster (or already equal its checkpointed sector). Never allow the
 * journal to write arbitrary payload sectors. */
typedef struct {uint32_t sector;int found;} FjDirTarget;
static int fj_find_directory(void *context,const uint8_t *entry,uint32_t sector,uint32_t off)
{
    (void)entry;(void)off;
    FjDirTarget *target=context;
    if(sector==target->sector)target->found=1;
    return IFS_FS_OK;
}
static int fj_validate_directory_patch(const IfsFsHostRuntimeV2 *h,
                                       const IfsClassicFatVolume *g,const FjPatch *patch)
{
    uint8_t before[4096];
    int rc=fj_read(h,g,patch->sector,before);
    if(rc!=IFS_FS_OK)return rc;
    const uint32_t sector=g->bytes_per_sector;
    uint32_t changed=0u;
    for(uint32_t off=0u;off<sector;off+=32u){
        const uint8_t *a=before+off,*b=patch->data+off;
        if(!memcmp(a,b,32u))continue;
        if(++changed>1u || !a[0] || a[0]==0xe5u || (a[11]&0x18u) ||
           a[11]==0x0fu || memcmp(a,b,26u) || memcmp(a+28u,b+28u,4u) ||
           fj_u16(a+20) || fj_u16(b+26)<2u ||
           fj_u16(b+26)>=g->cluster_count+2u)return IFS_FS_CORRUPT;
    }
    if(patch->sector<g->data_offset/sector)return IFS_FS_OK;
    /* Read the current primary table. The directory links were pinned by
     * the plan, so a partially checkpointed file move cannot change them. */
    uint32_t bytes=fj_live_span(g,g->cluster_count+2u);
    if(!bytes || bytes>fj_table_span(g))return IFS_FS_CORRUPT;
    uint8_t *fat=h->allocate(h->context,bytes);
    if(!fat)return IFS_FS_NO_MEMORY;
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,fat,bytes);
    FjDirTarget target={patch->sector,0};
    if(rc==IFS_FS_OK)rc=fj_walk_directories(h,g,fat,fj_find_directory,&target);
    h->release(h->context,fat);
    return rc!=IFS_FS_OK?rc:(target.found?IFS_FS_OK:IFS_FS_CORRUPT);
}
/* A move changes corresponding FAT sectors and at most one verified
 * directory sector (fixed root or a pinned native subdirectory). */
static int fj_targets(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                      const FjPatch *p,uint32_t count)
{
    const uint32_t sector=g->bytes_per_sector;
    const uint32_t fat=(uint32_t)(g->fat_offset/sector),width=g->sectors_per_fat;
    const uint32_t root=(uint32_t)(g->root_offset/sector);
    uint32_t fats=0u,dirs=0u;
    if(!count || count>FJ_MAX_PATCH || FJ_RECORD+8u*count>sector ||
       !g->fat_copies || g->fat_copies>4u || root!=fat+(uint32_t)g->fat_copies*width)return IFS_FS_CORRUPT;
    for(uint32_t i=0u;i<count;++i){
        const uint32_t n=p[i].sector;
        if(!p[i].data || n<fat || n>=g->total_sectors)return IFS_FS_CORRUPT;
        for(uint32_t j=0u;j<i;++j)if(p[j].sector==n)return IFS_FS_CORRUPT;
        if(n>=root){
            if(++dirs>1u)return IFS_FS_CORRUPT;
            int rc=fj_validate_directory_patch(h,g,&p[i]);if(rc!=IFS_FS_OK)return rc;
            continue;
        }
        ++fats;
        const uint32_t relative=(n-fat)%width;
        if(relative>=fj_live_span(g,g->cluster_count+2u)/sector)return IFS_FS_CORRUPT;
        for(uint32_t copy=0u;copy<g->fat_copies;++copy){
            const uint32_t twin=fat+copy*width+relative;
            int found=0;
            for(uint32_t j=0u;j<count;++j)
                if(p[j].sector==twin && !memcmp(p[i].data,p[j].data,sector))found=1;
            if(!found)return IFS_FS_CORRUPT;
        }
    }
    return fats?IFS_FS_OK:IFS_FS_CORRUPT;
}
static int fj_publish(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                      const uint8_t *header)
{
    int rc=fj_write(h,g,1u,header);if(rc!=IFS_FS_OK)return rc;
    rc=fj_flush(h);if(rc!=IFS_FS_OK)return rc;
    rc=fj_write(h,g,2u,header);if(rc!=IFS_FS_OK)return rc;
    return fj_flush(h);
}
static int fj_clear(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                    uint32_t identity)
{
    uint8_t header[4096];fj_make_header(header,g,identity,NULL,0u);
    return fj_publish(h,g,header);
}
static int fj_checkpoint(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                         uint32_t identity,const FjPatch *p,uint32_t count)
{
    for(uint32_t i=0u;i<count;++i){
        int rc=fj_write(h,g,p[i].sector,p[i].data);if(rc!=IFS_FS_OK)return rc;
    }
    int rc=fj_flush(h);if(rc!=IFS_FS_OK)return rc;
    return fj_clear(h,g,identity);
}
static int fj_commit(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                     uint32_t identity,const FjPatch *p,uint32_t count)
{
    if(!fj_writable(h,g))return IFS_FS_ACCESS;
    int rc=fj_targets(h,g,p,count);if(rc!=IFS_FS_OK)return rc;
    for(uint32_t i=0u;i<count;++i){
        rc=fj_write(h,g,FJ_FIRST_DATA+i,p[i].data);if(rc!=IFS_FS_OK)return rc;
    }
    rc=fj_flush(h);if(rc!=IFS_FS_OK)return rc;
    uint8_t header[4096];fj_make_header(header,g,identity,p,count);
    rc=fj_publish(h,g,header);if(rc!=IFS_FS_OK)return rc;
    /* Cancellation is intentionally not observed after commit publication.
     * Finish checkpointing or retain a recoverable transaction. */
    return fj_checkpoint(h,g,identity,p,count);
}
static int fj_mount(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                    int *present,uint64_t *recovered)
{
    uint32_t identity=0u;*present=0;*recovered=0u;
    int rc=fj_identity(h,g,&identity);
    if(rc==IFS_FS_NOT_FOUND)return IFS_FS_OK;
    if(rc!=IFS_FS_OK)return rc;
    *present=1;
    uint8_t header[4096];
    rc=fj_select(h,g,identity,header);if(rc!=IFS_FS_OK)return rc;
    const uint32_t count=fj_u32(header+12),sector=g->bytes_per_sector;
    if(!count)return IFS_FS_OK;
    if(!fj_writable(h,g))return IFS_FS_ACCESS;
    uint8_t *data=h->allocate(h->context,(size_t)count*sector);
    if(!data)return IFS_FS_NO_MEMORY;
    FjPatch patch[FJ_MAX_PATCH];
    for(uint32_t i=0u;i<count;++i){
        uint8_t *p=data+(size_t)i*sector;
        rc=fj_read(h,g,FJ_FIRST_DATA+i,p);if(rc!=IFS_FS_OK)goto done;
        if(fj_crc(p,sector)!=fj_u32(header+FJ_RECORD+i*8u+4u)){
            rc=IFS_FS_CORRUPT;goto done;
        }
        patch[i]=(FjPatch){fj_u32(header+FJ_RECORD+i*8u),p};
    }
    rc=fj_targets(h,g,patch,count);
    if(rc==IFS_FS_OK)rc=fj_checkpoint(h,g,identity,patch,count);
    if(rc==IFS_FS_OK)*recovered=1u;
done:
    h->release(h->context,data);return rc;
}
/* Newly formatted media must use the original single-sector BPB.
 * Legacy journal detection remains solely for recovery of previously issued media. */
static int fj_validate_native_format(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g)
{
    uint8_t boot[512];
    int rc=ifs_fs_host_read_bytes_v2(h,0u,boot,sizeof boot);
    if(rc!=IFS_FS_OK)return rc;
    if(g->fat_offset!=g->bytes_per_sector || fj_u16(boot+14)!=1u ||
       !memcmp(boot+3,FJ_OEM,8u))return IFS_FS_CORRUPT;
    return IFS_FS_OK;
}
#endif

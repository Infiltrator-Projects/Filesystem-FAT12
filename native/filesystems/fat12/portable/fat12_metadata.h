/* SPDX-License-Identifier: GPL-3.0-or-later
 * FAT12 native metadata helpers. Only original on-disk structures.
 */
#ifndef IFS_FAT12_NATIVE_METADATA_H
#define IFS_FAT12_NATIVE_METADATA_H
static uint32_t fat12_meta_u16(const uint8_t *p)
{return (uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t fat12_meta_u32(const uint8_t *p)
{return fat12_meta_u16(p)|(fat12_meta_u16(p+2)<<16);}
static void fat12_meta_p16(uint8_t *p,uint32_t n)
{p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void fat12_meta_p32(uint8_t *p,uint32_t n)
{fat12_meta_p16(p,n);fat12_meta_p16(p+2,n>>16);}
static uint32_t fat12_meta_crc(const uint8_t *p,uint32_t n)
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
static uint32_t fat12_meta_table_span(const IfsClassicFatVolume *g)
{return (uint32_t)g->sectors_per_fat*g->bytes_per_sector;}
static uint32_t fat12_meta_live_span(const IfsClassicFatVolume *g,uint32_t limit)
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
static int fat12_meta_read(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                   uint32_t sector,void *data)
{
    if(sector>=g->total_sectors)return IFS_FS_CORRUPT;
    return ifs_fs_host_read_bytes_v2(h,(uint64_t)sector*g->bytes_per_sector,
                                     data,g->bytes_per_sector);
}
static int fat12_meta_write(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                    uint32_t sector,const void *data)
{
    if(sector>=g->total_sectors)return IFS_FS_CORRUPT;
    return ifs_fs_host_write_bytes_v2(h,(uint64_t)sector*g->bytes_per_sector,
                                      data,g->bytes_per_sector);
}
static int fat12_meta_flush(const IfsFsHostRuntimeV2 *h)
{return h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK;}
static int fat12_meta_media_writable(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g)
{
    return ifs_fs_host_v2_valid(h) && !(h->capabilities&IFS_FS_HOST_READ_ONLY) &&
           h->logical_sector_bytes==g->bytes_per_sector;
}
typedef int (*Fat12DirVisit)(void *,const uint8_t *,uint32_t,uint32_t);
static int fat12_meta_walk_directories_mode(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                               const uint8_t *fat,Fat12DirVisit visit,void *context,int repair)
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
                rc=fat12_meta_read(h,g,base+s,buf);if(rc!=IFS_FS_OK)goto done;
                for(uint32_t off=0u;off<sector;off+=32u){
                    if(!cluster && ((uint64_t)s*sector+off)/32u>=g->root_entries){
                        ended=1;break;
                    }
                    const uint8_t *e=buf+off;
                    if(!e[0]){ended=1;break;}
                    if(e[0]==0xe5u || e[11]==0x0fu || (e[11]&0x08u))continue;
                    if(e[11]&0x10u){
                        if(e[0]=='.' && (e[1]==' ' || (e[1]=='.' && e[2]==' ')))continue;
                        uint32_t child=fat12_meta_u16(e+26);
                        if((!repair && fat12_meta_u16(e+20)) || child<2u || child>=limit ||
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
            uint32_t next=fat12_meta_u16(fat+at);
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
static int fat12_meta_walk_directories(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g,
                               const uint8_t *fat,Fat12DirVisit visit,void *context)
{return fat12_meta_walk_directories_mode(h,g,fat,visit,context,0);}
static int fat12_meta_validate_native_format(const IfsFsHostRuntimeV2 *h,const IfsClassicFatVolume *g)
{
    uint8_t boot[512];
    int rc=ifs_fs_host_read_bytes_v2(h,0u,boot,sizeof boot);
    if(rc!=IFS_FS_OK)return rc;
    return g->fat_offset==g->bytes_per_sector && fat12_meta_u16(boot+14)==1u
        ? IFS_FS_OK:IFS_FS_CORRUPT;
}
#endif

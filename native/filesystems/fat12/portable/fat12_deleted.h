/* SPDX-License-Identifier: GPL-3.0-or-later
 * Explicit, conservative deleted regular-file recovery. FAT destroys the
 * allocation links on deletion; the surviving start cluster and length
 * identify only a contiguous hypothesis. No guessing a fragmented chain,
 * overwriting allocated data, or claiming original contents are known.
 */
#ifndef IFS_FAT_DELETED_H
#define IFS_FAT_DELETED_H
typedef struct {
    IfsClassicFatVolume g;
    const IfsFsHostRuntimeV2 *h;
    uint8_t *fat,*other;
    uint32_t bytes;
} DeletedScan;
static void du_free(DeletedScan *d)
{
    if(d->fat)d->h->release(d->h->context,d->fat);
    if(d->other)d->h->release(d->h->context,d->other);
}
static int du_prepare(DeletedScan *d)
{
    d->h=&common_session.host;
    int rc=fr_geometry(d->h,&d->g);if(rc!=IFS_FS_OK)return rc;
    d->bytes=fat12_meta_live_span(&d->g,d->g.cluster_count+2u);
    d->fat=d->h->allocate(d->h->context,d->bytes);
    d->other=d->h->allocate(d->h->context,d->bytes);
    if(!d->fat || !d->other)return IFS_FS_NO_MEMORY;
    rc=ifs_fs_host_read_bytes_v2(d->h,d->g.fat_offset,d->fat,d->bytes);
    if(rc!=IFS_FS_OK)return rc;
    for(unsigned k=1;k<d->g.fat_copies;++k){
        rc=ifs_fs_host_read_bytes_v2(d->h,d->g.fat_offset+(uint64_t)k*fat12_meta_table_span(&d->g),d->other,d->bytes);
        if(rc!=IFS_FS_OK)return rc;
        for(unsigned c=2;c<d->g.cluster_count+2u;++c)
            if(fr_entry(d->fat,c)!=fr_entry(d->other,c))return IFS_FS_CORRUPT;
    }
    return IFS_FS_OK;
}
static int du_possible(const DeletedScan *d,const uint8_t *e)
{
    uint32_t start=fat12_meta_u16(e+26),size=fat12_meta_u32(e+28),unit=d->g.cluster_bytes;
    uint32_t count=size/unit+(size%unit!=0u),limit=d->g.cluster_count+2u;
    if(fat12_meta_u16(e+20))return 0;
    if(!count)return start==0;
    if(start<2u || start>=limit || count>limit-start)return 0;
    for(uint32_t c=start;c<start+count;++c)if(fr_entry(d->fat,c))return 0;
    return 1;
}
static int du_candidate(const uint8_t *e)
{return e[0]==0xe5u && !(e[11]&0xd8u) && e[11]!=0x0fu;}
static void du_info(const DeletedScan *d,const uint8_t *e,uint64_t ordinal,IfsFsDeletedEntryV2 *out)
{
    IfsFsDeletedEntryV2 result={.structure_bytes=sizeof result,
        .flags=IFS_FS_DELETED_NAME_PARTIAL,.cookie=ordinal,.next_cookie=ordinal+1,
        .size_bytes=fat12_meta_u32(e+28),.fingerprint=fat12_meta_crc(e,32)};
    if(du_possible(d,e))result.flags|=IFS_FS_DELETED_CONTIGUOUS_POSSIBLE;
    unsigned pos=0;result.name_hint[pos++]='?';
    for(unsigned k=1;k<8 && e[k]!=' ';++k)
        result.name_hint[pos++]=(char)(e[k]>=33 && e[k]<127?e[k]:'_');
    if(e[8]!=' '){result.name_hint[pos++]='.';
        for(unsigned k=8;k<11 && e[k]!=' ';++k)
            result.name_hint[pos++]=(char)(e[k]>=33 && e[k]<127?e[k]:'_');}
    result.name_hint[pos]=0;*out=result;
}
/* Resolve a live directory through the engine, then traverse its native
 * sectors with the validated allocation snapshot. The opaque cookie is
 * a logical directory slot, not a caller-supplied physical write address. */
static int du_find(DeletedScan *d,const char *directory,uint64_t first,
                   int exact,uint64_t *at,uint8_t raw[32],IfsFsDeletedEntryV2 *out)
{
    char path[4096];int rc=common_path(directory,path);if(rc!=IFS_FS_OK)return rc;
    NativeDirectory dir;NativeStatus fr=fat12_opendir(&dir,path);if(fr!=FR_OK)return fat_status(fr);
    uint32_t cluster=dir.obj.sclust;
    fr=fat12_closedir(&dir);if(fr!=FR_OK)return fat_status(fr);
    if(!strcmp(directory,"/"))cluster=0;
    else if(cluster<2u || cluster>=d->g.cluster_count+2u)return IFS_FS_CORRUPT;
    uint64_t ordinal=0;
    uint8_t block[4096];uint32_t steps=0;
    for(;;){
        uint64_t base=cluster?fr_offset(&d->g,cluster):d->g.root_offset;
        uint32_t bytes=cluster?d->g.cluster_bytes:d->g.root_entries*32u;
        for(uint32_t off=0;off<bytes;off+=d->g.bytes_per_sector){
            if(fr_cancel(d->h))return IFS_FS_BUSY;
            uint32_t take=bytes-off<d->g.bytes_per_sector?bytes-off:d->g.bytes_per_sector;
            rc=ifs_fs_host_read_bytes_v2(d->h,base+off,block,take);if(rc!=IFS_FS_OK)return rc;
            for(uint32_t k=0;k<take;k+=32,++ordinal){
                const uint8_t *e=block+k;
                if(!e[0])return IFS_FS_END;
                if(ordinal<first)continue;
                if(du_candidate(e)){
                    if(exact && ordinal!=first)return IFS_FS_NOT_FOUND;
                    if(at)*at=base+off+k;
                    if(raw)memcpy(raw,e,32);
                    du_info(d,e,ordinal,out);return IFS_FS_OK;
                }
                if(exact)return IFS_FS_NOT_FOUND;
            }
        }
        if(!cluster)return IFS_FS_END;
        uint32_t next=fr_entry(d->fat,cluster);
        if(next>=ns_eoc())return IFS_FS_END;
        if(next<2u || next>=d->g.cluster_count+2u || ++steps>=d->g.cluster_count)
            return IFS_FS_CORRUPT;
        cluster=next;
    }
}
static int du_next(void *ctx,const char *dir,uint64_t first,IfsFsDeletedEntryV2 *out)
{
    if(!out || out->structure_bytes<sizeof *out || !dir)return IFS_FS_INVALID;
    if(!common_session_valid(ctx))return IFS_FS_INVALID;
    if(handle_count || common_session.reloc_plan)return IFS_FS_BUSY;
    DeletedScan d={0};int rc=du_prepare(&d);
    if(rc==IFS_FS_OK)rc=du_find(&d,dir,first,0,NULL,NULL,out);
    du_free(&d);return rc;
}
/* Explicit 8.3 replacement alias. Do not attach damaged/deleted LFN slots
 * or invent a lost Unicode spelling. FAT's missing first byte cannot be
 * reconstructed; the caller chooses a new basename. */
static int du_alias(const char *name,uint8_t *e,char normalized[13])
{
    if(!name || !name[0])return IFS_FS_INVALID;
    unsigned base=0,ext=0,n=0,extension=0;memset(e,' ',11);
    for(;*name;++name){
        unsigned c=(unsigned char)*name;
        if(c=='.' && base && !extension){extension=1;normalized[n++]='.';continue;}
        if(c<33u || c>=127u || c=='.')return IFS_FS_INVALID;
        if(c>='a' && c<='z')c-=32u;
        if(!extension){if(base==8u)return IFS_FS_INVALID;e[base++]=(uint8_t)c;}
        else{if(ext==3u)return IFS_FS_INVALID;e[8u+ext++]=(uint8_t)c;}
        normalized[n++]=(char)c;
    }
    normalized[n]=0;
    if(!base || (extension && !ext) || !ns_name_valid(e))return IFS_FS_INVALID;
    return IFS_FS_OK;
}
static int du_restore(void *ctx,const char *dir,uint64_t cookie,uint32_t fingerprint,
                      const char *basename,uint32_t flags,uint64_t *restored)
{
    if(!restored)return IFS_FS_INVALID;
    *restored=0;
    if(!dir || !common_session_valid(ctx) || flags!=IFS_FS_DELETED_ASSUME_CONTIGUOUS)return IFS_FS_INVALID;
    if(handle_count || common_session.reloc_plan)return IFS_FS_BUSY;
    if(!common_writable() || !(common_session.host.capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_ACCESS;
    uint8_t alias[11];char normalized[13],full[4096],path[4096];
    int rc=du_alias(basename,alias,normalized);if(rc!=IFS_FS_OK)return rc;
    size_t len=0;while(len<sizeof full && dir[len])++len;
    size_t suffix=strlen(normalized);if(!len || len+suffix+2>=sizeof full)return IFS_FS_INVALID;
    memcpy(full,dir,len);if(full[len-1]!='/')full[len++]='/';
    memcpy(full+len,normalized,suffix+1);
    rc=common_path(full,path);if(rc!=IFS_FS_OK)return rc;
    NativeInfo info;NativeStatus fr=fat12_stat(path,&info);
    if(fr==FR_OK)return IFS_FS_EXISTS;
    if(fr!=FR_NO_FILE)return fat_status(fr);
    uint64_t errors=0;rc=common_v2_check(ctx,0,&errors);
    if(rc!=IFS_FS_OK || errors)return rc==IFS_FS_OK?IFS_FS_CORRUPT:rc;
    DeletedScan d={0};rc=du_prepare(&d);
    if(rc!=IFS_FS_OK)goto done;
    uint64_t at=0;uint8_t raw[32];IfsFsDeletedEntryV2 entry={.structure_bytes=sizeof entry};
    rc=du_find(&d,dir,cookie,1,&at,raw,&entry);
    if(rc==IFS_FS_END)rc=IFS_FS_NOT_FOUND;
    if(rc!=IFS_FS_OK)goto done;
    if(entry.fingerprint!=fingerprint){rc=IFS_FS_NOT_FOUND;goto done;}
    if(!(entry.flags&IFS_FS_DELETED_CONTIGUOUS_POSSIBLE)){rc=IFS_FS_ACCESS;goto done;}
    uint32_t size=fat12_meta_u32(raw+28),unit=d.g.cluster_bytes,start=fat12_meta_u16(raw+26);
    uint32_t count=size/unit+(size%unit!=0u);
    memcpy(d.other,d.fat,d.bytes);
    for(uint32_t k=0;k<count;++k)
        fr_set(d.other,start+k,(uint16_t)(k+1u==count?ns_eoc()|7u:start+k+1u));
    uint32_t sector=(uint32_t)(at/d.g.bytes_per_sector),off=(uint32_t)(at%d.g.bytes_per_sector);
    uint8_t block[4096],verify[4096];
    rc=fat12_meta_read(d.h,&d.g,sector,block);if(rc!=IFS_FS_OK)goto done;
    if(memcmp(block+off,raw,32)){rc=IFS_FS_NOT_FOUND;goto done;}
    memcpy(block+off,alias,11);block[off+12]&=(uint8_t)~0x18u;
    if(fr_cancel(d.h)){rc=IFS_FS_BUSY;goto done;}
    IfsFat12Io transport=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    /* Preserve all data bytes. Allocate the hypothesised chain durably
     * before making the deleted entry live. An interruption can leave an
     * orphan chain, but never a live entry pointing at unallocated data. */
    rc=fr_foreign_fat(d.h,&d.g,d.fat,d.other);if(rc!=IFS_FS_OK)goto fault;
    rc=fat12_meta_write(d.h,&d.g,sector,block);if(rc!=IFS_FS_OK)goto fault;
    rc=fat12_meta_flush(d.h);if(rc!=IFS_FS_OK)goto fault;
    rc=fat12_meta_read(d.h,&d.g,sector,verify);if(rc!=IFS_FS_OK)goto fault;
    if(memcmp(block,verify,d.g.bytes_per_sector)){rc=IFS_FS_IO_ERROR;goto fault;}
    if(attach(&transport)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    rc=common_v2_check(ctx,0,&errors);
    if(rc!=IFS_FS_OK || errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto fault;}
    *restored=size;goto done;
fault:
    common_session.mutation_fault=1;
done:
    du_free(&d);return rc;
}
static int guarded_du_next(void *ctx,const char *dir,uint64_t first,IfsFsDeletedEntryV2 *out)
{
    if(!v2_enter_volume(ctx))return IFS_FS_BUSY;
    return v2_leave_operation(du_next(ctx,dir,first,out));
}
static int guarded_du_restore(void *ctx,const char *dir,uint64_t cookie,uint32_t fingerprint,
                        const char *name,uint32_t flags,uint64_t *restored)
{
    if(restored)*restored=0;
    if(!v2_enter_volume(ctx))return IFS_FS_BUSY;
    return v2_leave_operation(du_restore(ctx,dir,cookie,fingerprint,name,flags,restored));
}
#endif

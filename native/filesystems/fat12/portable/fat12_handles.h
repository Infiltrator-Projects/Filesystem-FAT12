/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native persistent Common V2 files and directory cursors. FAT12 owns
 * native open-file sharing; the provider gate serializes engine access.
 * Tokens are monotonic and are looked up, never dereferenced as pointers.
 * Namespace changes and raw maintenance are excluded while handles exist.
 */
#ifndef IFS_FAT12_HANDLES_H
#define IFS_FAT12_HANDLES_H
#define FH_MAX 16u
typedef struct FatHandle {
    struct FatHandle *next;
    uintptr_t token;
    uint32_t flags;
    int directory,pending,ended;
    DWORD *map;
    union {NativeFile file;NativeDirectory dir;} native;
    IfsFat12Entry entry;
    char path[4096];
} FatHandle;
static FatHandle *fat_handles;
static uintptr_t fat_handle_generation;

static int fh_mount_matches(void *v)
{
    return common_session.mounted && v &&
           (uintptr_t)v==common_session.active_handle;
}
static FatHandle *fh_lookup(void *v,void *token,int dir)
{
    if(!fh_mount_matches(v) || !token)return NULL;
    for(FatHandle *h=fat_handles;h;h=h->next)
        if(h->token==(uintptr_t)token && h->directory==dir)return h;
    return NULL;
}
static FatHandle *fh_allocate(void)
{
    FatHandle *h=common_session.host.allocate(common_session.host.context,sizeof(*h));
    if(h)memset(h,0,sizeof(*h));
    return h;
}
static void fh_free(FatHandle *h)
{
    const IfsFsHostRuntimeV2 *io=&common_session.host;
    if(h->map)io->release(io->context,h->map);
    io->release(io->context,h);
}
static void fh_publish(FatHandle *h,void **out)
{
    h->token=++fat_handle_generation;
    h->next=fat_handles;fat_handles=h;
    ++handle_count;if(h->directory)++dir_handle_count;
    *out=(void *)h->token;
}
static void fh_forget(FatHandle *h)
{
    FatHandle **p=&fat_handles;
    while(*p && *p!=h)p=&(*p)->next;
    if(*p){*p=h->next;--handle_count;if(h->directory)--dir_handle_count;fh_free(h);}
}
/* Construct the documented native FAT12 cluster link map for a read-only
 * handle. Limit traversal by the logical file length so corrupt loops
 * cannot hang upstream CREATE_LINKMAP. Adjacent clusters collapse into
 * one run. Allocation failure merely disables this optional accelerator. */
static void fh_dropmap(FatHandle *h)
{
    if(h->map){common_session.host.release(common_session.host.context,h->map);h->map=NULL;}
    h->native.file.cltbl=NULL;
}
static int fh_fastmap(FatHandle *h)
{
    NativeFile *f=&h->native.file;
    const IfsFsHostRuntimeV2 *io=&common_session.host;
    uint32_t unit=(uint32_t)volume.csize*device.sector_bytes;
    if(!unit)return IFS_FS_CORRUPT;
    uint32_t blocks=(uint32_t)((uint64_t)fat12_size(f)/unit+(fat12_size(f)%unit!=0u));
    if(blocks<2u)return IFS_FS_OK;
    if(blocks>volume.n_fatent-2u)return IFS_FS_CORRUPT;
    uint32_t cap=64u,used=1u,c=f->obj.sclust,prev=0u;
    DWORD *map=io->allocate(io->context,(size_t)cap*sizeof(*map));
    if(!map)return IFS_FS_OK;
    int rc=IFS_FS_OK;
    for(uint32_t n=0u;n<blocks;++n){
        if(io->cancelled && io->cancelled(io->context)){rc=IFS_FS_BUSY;goto done;}
        if(c<2u || c>=volume.n_fatent){rc=IFS_FS_CORRUPT;goto done;}
        if(n && c==prev+1u)++map[used-2u];
        else{
            if(used+2u>=cap){
                uint32_t nextcap=cap*2u;
                DWORD *larger=io->allocate(io->context,(size_t)nextcap*sizeof(*map));
                if(!larger)goto done;
                memcpy(larger,map,(size_t)used*sizeof(*map));io->release(io->context,map);
                map=larger;cap=nextcap;
            }
            map[used++]=1u;map[used++]=c;
        }
        DWORD next=fat12_next_cluster(f,c);
        if(next==UINT32_MAX){rc=IFS_FS_IO_ERROR;goto done;}
        if(n+1u==blocks){
            /* Extra allocated clusters are not used by the logical file.
             * Leave them to CHECK, and use normal native seeking. */
            if(next<0xff8u)goto done;
        }else if(next<2u || next>=volume.n_fatent){
            rc=IFS_FS_CORRUPT;goto done;
        }
        prev=c;c=next;
    }
    map[used]=0;map[0]=used+1u;
    h->map=map;f->cltbl=map;map=NULL;
done:
    if(map)io->release(io->context,map);
    return rc;
}
static int fh_open(void *v,const char *path,uint32_t flags,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!common_session_valid(v) || !ifs_fs_open_flags_valid(flags))return IFS_FS_INVALID;
    if(common_session.reloc_plan || handle_count>=FH_MAX ||
       fat_handle_generation==UINTPTR_MAX)return IFS_FS_BUSY;
    if((flags&IFS_FS_OPEN_WRITE) && !common_handle_writable())return IFS_FS_ACCESS;
    if((flags&IFS_FS_OPEN_CREATE) && dir_handle_count)return IFS_FS_BUSY;
    FatHandle *h=fh_allocate();
    if(!h)return IFS_FS_NO_MEMORY;
    int rc=common_path(path,h->path);
    if(rc!=IFS_FS_OK || !h->path[3]){fh_free(h);return IFS_FS_INVALID;}
    h->flags=flags;
    BYTE mode=0;
    if(flags&IFS_FS_OPEN_READ)mode|=FA_READ;
    if(flags&IFS_FS_OPEN_WRITE)mode|=FA_WRITE;
    if(flags&IFS_FS_OPEN_CREATE){
        if(flags&IFS_FS_OPEN_EXCLUSIVE)mode|=FA_CREATE_NEW;
        else if(flags&IFS_FS_OPEN_TRUNCATE)mode|=FA_CREATE_ALWAYS;
        else mode|=FA_OPEN_ALWAYS;
    }
    NativeStatus fr=fat12_open(&h->native.file,h->path,mode);
    if(fr!=FR_OK){fh_free(h);return fat_status(fr);}
    if((flags&IFS_FS_OPEN_TRUNCATE) && !(flags&IFS_FS_OPEN_CREATE)){
        fr=fat12_lseek(&h->native.file,0);
        if(fr==FR_OK)fr=fat12_truncate(&h->native.file);
    }
    if(fr==FR_OK && (flags&IFS_FS_OPEN_WRITE))fr=fat12_sync(&h->native.file);
    rc=fat_status(fr);
    if(rc==IFS_FS_OK && !(flags&IFS_FS_OPEN_WRITE))rc=fh_fastmap(h);
    if(rc!=IFS_FS_OK){
        NativeStatus closed=fat12_close(&h->native.file);
        if(closed!=FR_OK && (flags&IFS_FS_OPEN_WRITE))common_session.mutation_fault=1;
        fh_free(h);return rc;
    }
    fh_publish(h,out);return IFS_FS_OK;
}
static int fh_close(void *v,void *token)
{
    FatHandle *h=fh_lookup(v,token,0);
    if(!h)return IFS_FS_INVALID;
    int rc=IFS_FS_IO_ERROR;
    if(!common_session.mutation_fault){
        rc=fat_status(fat12_close(&h->native.file));
        if(rc!=IFS_FS_OK)common_session.mutation_fault=1;
    }
    fh_forget(h);return rc;
}
static int fh_read(void *v,void *token,uint64_t off,void *buf,uint32_t cap,uint32_t *got)
{
    if(!got)return IFS_FS_INVALID;
    *got=0u;
    FatHandle *h=fh_lookup(v,token,0);
    if(!h || !common_session_valid(v) || (!buf && cap))return IFS_FS_INVALID;
    if(!(h->flags&IFS_FS_OPEN_READ))return IFS_FS_ACCESS;
    NativeFile *f=&h->native.file;
    if(off>=fat12_size(f) || !cap)return IFS_FS_OK;
    if(!h->map && (h->flags&IFS_FS_OPEN_WRITE)){int mapped=fh_fastmap(h);if(mapped!=IFS_FS_OK)return mapped;}
    uint32_t n=(uint32_t)((uint64_t)fat12_size(f)-off<cap?(uint64_t)fat12_size(f)-off:cap);
    NativeStatus fr=fat12_lseek(f,(NativeLength)off);UINT actual=0;
    if(fr==FR_OK)fr=fat12_read(f,buf,n,&actual);
    *got=actual;
    if(fr!=FR_OK)return fat_status(fr);
    if(actual!=n)return IFS_FS_CORRUPT;
    return actual?common_record_access(h->path):IFS_FS_OK;
}
static int fh_write(void *v,void *token,uint64_t off,const void *buf,uint32_t len,uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0u;
    FatHandle *h=fh_lookup(v,token,0);
    if(!h || !common_session_valid(v) || (!buf && len))return IFS_FS_INVALID;
    if(!(h->flags&IFS_FS_OPEN_WRITE) || !common_handle_writable())return IFS_FS_ACCESS;
    if(off>UINT32_MAX || len>UINT32_MAX-off)return IFS_FS_UNSUPPORTED;
    if(!len)return IFS_FS_OK;
    NativeFile *f=&h->native.file;
    int capacity=growth_capacity(f,(NativeLength)off+len);if(capacity!=IFS_FS_OK)return capacity;
    fh_dropmap(h);NativeLength original=fat12_size(f);
    NativeStatus fr=prefer_contiguous(f,(NativeLength)off+len);UINT actual=0;
    if(fr==FR_OK)fr=fat12_lseek(f,(NativeLength)off);
    if(fr==FR_OK && fat12_tell(f)!=(NativeLength)off){
        fr=rollback_growth(f,original);if(fr==FR_OK)fr=fat12_sync(f);
        return fr==FR_OK?IFS_FS_NO_SPACE:fat_status(fr);
    }
    if(fr==FR_OK)fr=fat12_write(f,buf,len,&actual);
    *written=actual;
    if(fr==FR_OK && actual<len){
        NativeLength keep=original;if(actual && off+actual>keep)keep=(NativeLength)(off+actual);
        fr=rollback_growth(f,keep);
    }
    NativeStatus synced=fat12_sync(f);
    if(synced!=FR_OK){common_session.mutation_fault=1;return fat_status(synced);}
    return fr==FR_OK && actual<len?IFS_FS_NO_SPACE:fat_status(fr);
}
/* Resolve EOF under the same operation gate as the durable write. No
 * externally observable stat/write race, and retain partial byte counts. */
static int fh_append(void *v,void *token,const void *buf,uint32_t len,
                     uint64_t *offset,uint32_t *written)
{
    if(offset)*offset=0u;
    if(written)*written=0u;
    if(!offset || !written || (!buf && len))return IFS_FS_INVALID;
    FatHandle *h=fh_lookup(v,token,0);
    if(!h || !common_session_valid(v))return IFS_FS_INVALID;
    if(!(h->flags&IFS_FS_OPEN_WRITE) || !common_handle_writable())return IFS_FS_ACCESS;
    uint64_t eof=fat12_size(&h->native.file);
    int rc=fh_write(v,token,eof,buf,len,written);
    if(rc==IFS_FS_OK || *written)*offset=eof;
    return rc;
}
static int fh_resize(void *v,void *token,uint64_t size)
{
    FatHandle *h=fh_lookup(v,token,0);
    if(!h || !common_session_valid(v))return IFS_FS_INVALID;
    if(!(h->flags&IFS_FS_OPEN_WRITE) || !common_handle_writable())return IFS_FS_ACCESS;
    if(size>UINT32_MAX)return IFS_FS_UNSUPPORTED;
    NativeFile *f=&h->native.file;
    int capacity=growth_capacity(f,(NativeLength)size);if(capacity!=IFS_FS_OK)return capacity;
    fh_dropmap(h);NativeLength original=fat12_size(f);
    NativeStatus fr=prefer_contiguous(f,(NativeLength)size);
    if(fr==FR_OK)fr=fat12_lseek(f,(NativeLength)size);
    int clipped=fr==FR_OK && fat12_tell(f)!=(NativeLength)size;
    if(fr==FR_OK && !clipped)fr=fat12_truncate(f);
    if(clipped){fr=rollback_growth(f,original);if(fr!=FR_OK)clipped=0;}
    NativeStatus synced=fat12_sync(f);
    if(synced!=FR_OK){common_session.mutation_fault=1;return fat_status(synced);}
    return clipped?IFS_FS_NO_SPACE:fat_status(fr);
}
static int fh_sync(void *v,void *token,uint32_t flags)
{
    FatHandle *h=fh_lookup(v,token,0);
    if(!h || !common_session_valid(v) || (flags&~IFS_FS_SYNC_ALL))return IFS_FS_INVALID;
    if(!(h->flags&IFS_FS_OPEN_WRITE))return IFS_FS_OK;
    int rc=fat_status(fat12_sync(&h->native.file));
    if(rc!=IFS_FS_OK)common_session.mutation_fault=1;
    return rc;
}
static int fh_open_dir(void *v,const char *path,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!common_session_valid(v))return IFS_FS_INVALID;
    if(common_session.reloc_plan || handle_count>=FH_MAX ||
       fat_handle_generation==UINTPTR_MAX)return IFS_FS_BUSY;
    FatHandle *h=fh_allocate();
    if(!h)return IFS_FS_NO_MEMORY;
    int rc=common_path(path,h->path);
    if(rc!=IFS_FS_OK){fh_free(h);return rc;}
    h->directory=1;
    NativeStatus fr=fat12_opendir(&h->native.dir,h->path);
    if(fr!=FR_OK){fh_free(h);return fat_status(fr);}
    fh_publish(h,out);return IFS_FS_OK;
}
static int fh_next_dir(void *v,void *token,IfsFsEntryV2 *out)
{
    FatHandle *h=fh_lookup(v,token,1);
    if(!h || !common_session_valid(v) || !out)return IFS_FS_INVALID;
    if(h->ended)return IFS_FS_END;
    if(!h->pending){
        NativeInfo info={0};NativeStatus fr=fat12_readdir(&h->native.dir,&info);
        if(fr!=FR_OK)return fat_status(fr);
        if(!info.fname[0]){h->ended=1;return IFS_FS_END;}
        copy_name(h->entry.name,info.fname);
        h->entry.bytes=(uint32_t)info.fsize;h->entry.attributes=info.fattrib;
        h->pending=1;
    }
    int rc=common_entry(out,&h->entry,0);
    if(rc==IFS_FS_OK)h->pending=0;
    return rc;
}
static int fh_close_dir(void *v,void *token)
{
    FatHandle *h=fh_lookup(v,token,1);
    if(!h)return IFS_FS_INVALID;
    int rc=common_session.mutation_fault?IFS_FS_IO_ERROR:fat_status(fat12_closedir(&h->native.dir));
    fh_forget(h);return rc;
}
#define FH_GUARD(name,args,call) static int guarded_##name args { \
    if(!v2_enter_volume(v))return IFS_FS_BUSY; \
    common_read_failure=IFS_FS_OK; \
    return v2_leave_operation(call); }
FH_GUARD(fh_open,(void *v,const char *p,uint32_t f,void **h),fh_open(v,p,f,h))
FH_GUARD(fh_close,(void *v,void *h),fh_close(v,h))
FH_GUARD(fh_read,(void *v,void *h,uint64_t o,void *b,uint32_t n,uint32_t *g),fh_read(v,h,o,b,n,g))
FH_GUARD(fh_write,(void *v,void *h,uint64_t o,const void *b,uint32_t n,uint32_t *g),fh_write(v,h,o,b,n,g))
FH_GUARD(fh_append,(void *v,void *h,const void *b,uint32_t n,uint64_t *o,uint32_t *g),fh_append(v,h,b,n,o,g))
FH_GUARD(fh_resize,(void *v,void *h,uint64_t n),fh_resize(v,h,n))
FH_GUARD(fh_sync,(void *v,void *h,uint32_t f),fh_sync(v,h,f))
FH_GUARD(fh_open_dir,(void *v,const char *p,void **h),fh_open_dir(v,p,h))
FH_GUARD(fh_next_dir,(void *v,void *h,IfsFsEntryV2 *e),fh_next_dir(v,h,e))
FH_GUARD(fh_close_dir,(void *v,void *h),fh_close_dir(v,h))
#undef FH_GUARD
static const IfsFsHandleAppendOpsV2 fat_handles_ops={
    .handles={.header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsHandleAppendOpsV2),IFS_FS_GROUP_HANDLES,0u,IFS_FS_HANDLE_ALL},
    .open=guarded_fh_open,.close=guarded_fh_close,
    .pread=guarded_fh_read,.pwrite=guarded_fh_write,.resize=guarded_fh_resize,.sync=guarded_fh_sync,
    .open_dir=guarded_fh_open_dir,.next_dir=guarded_fh_next_dir,.close_dir=guarded_fh_close_dir},
    .append_abi=IFS_FS_GROUP_ABI_V2,.append=guarded_fh_append
};
#endif

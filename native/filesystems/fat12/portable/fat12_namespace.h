/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native classic FAT namespace integrity and conservative repair.
 * The allocation checker proves ownership independently. This pass follows
 * only validated directory chains, retaining VFAT sequence state across
 * sectors/clusters. Repairs preserve allocation, file data and timestamps.
 * A complete plan is staged and verified before the first durable write.
 */
#ifndef IFS_NATIVE_FAT_NAMESPACE_H
#define IFS_NATIVE_FAT_NAMESPACE_H
typedef struct NsPatch {
    struct NsPatch *next;
    uint64_t at;
    uint8_t before[32],after[32];
} NsPatch;
typedef struct {uint32_t self,parent;} NsDir;
typedef struct {uint64_t at;uint8_t raw[32];} NsSlot;
typedef struct {
    const IfsFsHostRuntimeV2 *h;
    IfsClassicFatVolume g;
    uint8_t *fat,*seen;
    NsDir *queue;
    uint32_t queued,queue_capacity,limit;
    uint64_t errors;
    NsPatch *patches;
    uint32_t serial;
    int repair,ambiguous;
    uint8_t root_label[11],boot[512];
    unsigned labels;
} NsScan;
typedef struct {
    NsScan *s;
    NsDir dir;
    NsSlot lfn[20];
    unsigned count,expected,checksum,broken;
    uint64_t ordinal;
    uint8_t *names;
    size_t capacity,used;
} NsState;
/* The ownership pass already validates directory chains. A compact visited
 * bitmap and a demand-sized work queue are sufficient for namespace checks;
 * reserve entries for actual directories, not every possible data cluster. */
static int ns_seen(const NsScan *s,unsigned c)
{return (s->seen[c/8u]>>(c%8u))&1u;}
static int ns_enqueue(NsScan *s,unsigned child,unsigned parent)
{
    if(s->queued>=s->limit)return IFS_FS_CORRUPT;
    if(s->queued==s->queue_capacity){
        unsigned cap=s->queue_capacity?s->queue_capacity*2u:8u;
        if(cap>s->limit)cap=s->limit;
        NsDir *next=s->h->allocate(s->h->context,(size_t)cap*sizeof(*next));
        if(!next)return IFS_FS_NO_MEMORY;
        if(s->queue){memcpy(next,s->queue,(size_t)s->queued*sizeof(*next));s->h->release(s->h->context,s->queue);}
        s->queue=next;s->queue_capacity=cap;
    }
    s->seen[child/8u]|=(uint8_t)(1u<<(child%8u));
    s->queue[s->queued++]=(NsDir){child,parent};return IFS_FS_OK;
}
static int ns_cancel(const NsScan *s)
{return s->h->cancelled && s->h->cancelled(s->h->context);}
static unsigned ns_next(const NsScan *s,unsigned c)
{
#if IFS_FATFS_ONLY == 12
    unsigned n=fat12_meta_u16(s->fat+c+c/2u);
    return c&1u?n>>4:n&0xfffu;
#else
    return fat12_meta_u16(s->fat+2u*c);
#endif
}
static unsigned ns_eoc(void)
{
#if IFS_FATFS_ONLY == 12
    return 0xff8u;
#else
    return 0xfff8u;
#endif
}
static int ns_stage(NsScan *s,uint64_t at,const uint8_t *before,const uint8_t *after)
{
    if(!s->repair || !memcmp(before,after,32))return IFS_FS_OK;
    /* Multiple independent corrections to one slot share its original
     * preimage. Compose only changed bytes, never overwrite another fix. */
    for(NsPatch *q=s->patches;q;q=q->next)if(q->at==at){
        if(memcmp(q->before,before,32))return IFS_FS_CORRUPT;
        for(unsigned k=0;k<32;++k)if(before[k]!=after[k])q->after[k]=after[k];
        return IFS_FS_OK;
    }
    NsPatch *p=s->h->allocate(s->h->context,sizeof(*p));
    if(!p)return IFS_FS_NO_MEMORY;
    p->at=at;memcpy(p->before,before,32);memcpy(p->after,after,32);
    p->next=s->patches;s->patches=p;return IFS_FS_OK;
}
static unsigned ns_sum(const uint8_t *e)
{
    unsigned sum=0;
    for(unsigned i=0;i<11;++i)sum=(((sum&1u)<<7)+(sum>>1)+e[i])&255u;
    return sum;
}
extern int ifs_fatfs_native_dbcs_lead(BYTE c);
extern int ifs_fatfs_native_dbcs_trail(BYTE c);
static int ns_name_valid(const uint8_t *e)
{
    if(e[0]==' ' || e[0]=='.')return 0;
    for(unsigned field=0;field<2;++field){
        unsigned begin=field?8u:0u,end=field?11u:8u,padded=0;
        for(unsigned i=begin;i<end;++i){
            unsigned c=e[i];
            if(c==' '){padded=1;continue;}
            if(padded)return 0;
            if(i==0 && c==5u)c=0xe5u; /* escaped OEM E5 */
            if(ifs_fatfs_native_dbcs_lead((BYTE)c)){
                if(i+1u>=end || !ifs_fatfs_native_dbcs_trail(e[i+1u]))return 0;
                ++i;continue;
            }
            if(c<32u || c==127u || c=='"' || c=='*' || c=='+' ||
               c==',' || c=='.' || c=='/' || c==':' || c==';' ||
               c=='<' || c=='=' || c=='>' || c=='?' || c=='[' ||
               c=='\\' || c==']' || c=='|')return 0;
        }
    }
    return 1;
}
/* Use the selected native OEM codepage for case-insensitive aliases.
 * A DBCS trail byte can resemble ASCII punctuation or lowercase letters;
 * never validate or case-fold it as a separate character. */
static void ns_key(const uint8_t *name,uint8_t *key)
{
    memcpy(key,name,11);
    for(unsigned field=0;field<2;++field){
        unsigned begin=field?8u:0u,end=field?11u:8u;
        for(unsigned i=begin;i<end;++i){
            unsigned c=name[i];if(i==0 && c==5u)c=0xe5u;
            unsigned pair=ifs_fatfs_native_dbcs_lead((BYTE)c) &&
                          i+1u<end && ifs_fatfs_native_dbcs_trail(name[i+1u]);
            unsigned oem=pair?(c<<8)|name[i+1u]:c;
            WCHAR u=ff_oem2uni((WCHAR)oem,short_codepage);
            unsigned upper=u?ff_uni2oem(ff_wtoupper(u),short_codepage):0u;
            if(upper && ((upper>255u)==pair)){
                key[i]=(uint8_t)(pair?upper>>8:upper);
                if(i==0 && key[i]==0xe5u)key[i]=5u;
                if(pair)key[i+1u]=(uint8_t)upper;
            }
            if(pair)++i;
        }
    }
}
static size_t ns_hash(const uint8_t *name)
{
    size_t h=2166136261u;
    for(unsigned i=0;i<11;++i)h=(h^name[i])*16777619u;
    return h;
}
static size_t ns_find(const uint8_t *table,size_t cap,const uint8_t *name)
{
    size_t pos=ns_hash(name)&(cap-1u);
    for(;;){
        const uint8_t *p=table+12u*pos;
        if(!p[0])return pos;
        unsigned n=0;while(n<11u && p[n+1u]==name[n])++n;
        if(n==11u)return pos;
        pos=(pos+1u)&(cap-1u);
    }
}
static int ns_add(NsState *d,const uint8_t *name,int *duplicate)
{
    const IfsFsHostRuntimeV2 *h=d->s->h;
    if(!d->capacity || d->used>=d->capacity/2u){
        size_t cap=d->capacity?d->capacity*2u:64u;
        if(cap<d->capacity || cap>SIZE_MAX/12u)return IFS_FS_NO_MEMORY;
        uint8_t *table=h->allocate(h->context,cap*12u);
        if(!table)return IFS_FS_NO_MEMORY;
        memset(table,0,cap*12u);
        for(size_t n=0;n<d->capacity;++n)if(d->names[n*12u]){
            const uint8_t *old=d->names+n*12u;
            memcpy(table+12u*ns_find(table,cap,old+1u),old,12u);
        }
        if(d->names)h->release(h->context,d->names);
        d->names=table;d->capacity=cap;
    }
    uint8_t key[11];ns_key(name,key);
    uint8_t *p=d->names+12u*ns_find(d->names,d->capacity,key);
    *duplicate=p[0]!=0;
    if(!*duplicate){p[0]=1;memcpy(p+1u,key,11);++d->used;}
    return IFS_FS_OK;
}
/* Generated recovery aliases are checked against the complete original
 * directory in a read-only prepass, and against every planned alias.
 * Never collide with a later live short entry or overwrite a file. */
static int ns_new_name(NsState *d,uint8_t *e)
{
    static const char hex[]="0123456789ABCDEF";
    for(unsigned tries=0;tries<0x1000000u;++tries){
        unsigned id=(++d->s->serial)&0xffffffu;
        e[0]='F';e[1]='S';
        for(unsigned j=0;j<6;++j)e[2+j]=(uint8_t)hex[(id>>(20u-4u*j))&15u];
        memcpy(e+8,"CHK",3);
        int duplicate=0;
        /* names contains all originals in the prepass; reserve the new one. */
        if(d->capacity && d->names[12u*ns_find(d->names,d->capacity,e)])continue;
        return ns_add(d,e,&duplicate);
    }
    return IFS_FS_NO_SPACE;
}
static int ns_discard_lfn(NsState *d)
{
    if(!d->count)return IFS_FS_OK;
    ++d->s->errors;
    for(unsigned j=0;j<d->count;++j){
        uint8_t e[32];memcpy(e,d->lfn[j].raw,32);e[0]=0xe5u;
        int rc=ns_stage(d->s,d->lfn[j].at,d->lfn[j].raw,e);
        if(rc!=IFS_FS_OK)return rc;
    }
    d->count=d->expected=d->broken=0;
    return IFS_FS_OK;
}
static int ns_lfn(NsState *d,const uint8_t *e,uint64_t at)
{
    unsigned ordinal=e[0]&31u,last=e[0]&0x40u;
    if(last && d->count){int rc=ns_discard_lfn(d);if(rc!=IFS_FS_OK)return rc;}
    if(d->count==20u){int rc=ns_discard_lfn(d);if(rc!=IFS_FS_OK)return rc;}
    if(!d->count){d->expected=ordinal;d->checksum=e[13];d->broken=!last;}
    if(!ordinal || ordinal>20u || (e[0]&0xa0u) || ordinal!=d->expected ||
       0)d->broken=1;
    if(d->expected)--d->expected;
    d->lfn[d->count].at=at;memcpy(d->lfn[d->count++].raw,e,32);
    return IFS_FS_OK;
}
/* Preserve a structurally complete UTF-16 name if at least one
 * slot authenticates its adjacent short alias. Reserved metadata and
 * other mismatching checksums are then redundant, repairable fields.
 * An entirely mismatched sequence is ambiguous and is discarded. */
static int ns_finish_lfn(NsState *d,const uint8_t *alias)
{
    if(!d->count)return IFS_FS_OK;
    unsigned sum=ns_sum(alias),matched=0;
    for(unsigned j=0;j<d->count;++j)matched+=d->lfn[j].raw[13]==sum;
    if(d->broken || d->expected || !matched)return ns_discard_lfn(d);
    static const unsigned offsets[]={1,3,5,7,9,14,16,18,20,22,24,28,30};
    unsigned length=0,ended=0,high=0;
    for(unsigned j=d->count;j>0;--j)for(unsigned k=0;k<13;++k){
        unsigned u=fat12_meta_u16(d->lfn[j-1].raw+offsets[k]);
        if(ended){if(u!=0xffffu)return ns_discard_lfn(d);continue;}
        if(!u){if(high)return ns_discard_lfn(d);ended=1;continue;}
        if(u==0xffffu || u<32u || u=='"' || u=='*' || u=='/' || u==':' ||
           u=='<' || u=='>' || u=='?' || u==92u || u=='|' || ++length>255u)
            return ns_discard_lfn(d);
        if(high){if(u<0xdc00u || u>0xdfffu)return ns_discard_lfn(d);high=0;}
        else if(u>=0xd800u && u<=0xdbffu)high=1;
        else if(u>=0xdc00u && u<=0xdfffu)return ns_discard_lfn(d);
    }
    if(!length || high)return ns_discard_lfn(d);
    for(unsigned j=0;j<d->count;++j){
        const uint8_t *raw=d->lfn[j].raw;
        if(raw[12] || fat12_meta_u16(raw+26) || raw[13]!=sum){
            ++d->s->errors;
            uint8_t fixed[32];memcpy(fixed,raw,32);
            fixed[12]=0;fixed[13]=(uint8_t)sum;fat12_meta_p16(fixed+26,0);
            int rc=ns_stage(d->s,d->lfn[j].at,raw,fixed);if(rc!=IFS_FS_OK)return rc;
        }
    }
    return IFS_FS_OK;
}
static int ns_label_valid(const uint8_t *e)
{
    unsigned nonblank=0;
    for(unsigned j=0;j<11;++j){
        unsigned c=e[j];if(!j && c==5u)c=0xe5u;
        if(c!=' ')nonblank=1;
        if(ifs_fatfs_native_dbcs_lead((BYTE)c)){
            if(j+1u>=11u || !ifs_fatfs_native_dbcs_trail(e[j+1u]))return 0;
            ++j;continue;
        }
        if(c<32u || c==127u || c=='"' || c=='*' || c=='+' || c==',' ||
           c=='.' || c=='/' || c==':' || c==';' || c=='<' || c=='=' ||
           c=='>' || c=='?' || c=='[' || c==92u || c==']' || c=='|')return 0;
    }
    return nonblank;
}
static int ns_dot(NsState *d,const uint8_t *e,uint64_t at)
{
    unsigned slot=(unsigned)d->ordinal,expected=slot?d->dir.parent:d->dir.self;
    const char *name=slot?"..         ":".          ";
    int named=!memcmp(e,name,11);
    if(named && e[11]==0x10u && !fat12_meta_u16(e+20) &&
       fat12_meta_u16(e+26)==expected && !fat12_meta_u32(e+28))return IFS_FS_OK;
    ++d->s->errors;
    /* Only correct the expected entry or an unused slot. Moving a live
     * unrelated entry requires more namespace evidence than this pass has. */
    if(!named && e[0] && e[0]!=0xe5u){d->s->ambiguous=1;return IFS_FS_OK;}
    uint8_t fixed[32];
    if(named)memcpy(fixed,e,32);else memset(fixed,0,32);
    memcpy(fixed,name,11);fixed[11]=0x10u;fat12_meta_p16(fixed+20,0);
    fat12_meta_p16(fixed+26,expected);fat12_meta_p32(fixed+28,0);
    return ns_stage(d->s,at,e,fixed);
}
static int ns_record(NsState *d,const uint8_t *e,uint64_t at,int prepass)
{
    NsScan *s=d->s;
    if(prepass){
        if(e[0] && e[0]!=0xe5u && e[11]!=0x0fu && !(e[11]&8u) &&
           !(d->dir.self && d->ordinal<2u)){
            int duplicate;return ns_add(d,e,&duplicate);
        }
        return IFS_FS_OK;
    }
    if(d->dir.self && d->ordinal<2u)return ns_dot(d,e,at);
    if(!e[0] || e[0]==0xe5u)return ns_discard_lfn(d);
    if(e[11]==0x0fu)return ns_lfn(d,e,at);
    if(e[11]&8u){
        int rc=ns_discard_lfn(d);if(rc!=IFS_FS_OK)return rc;
        if(fat12_meta_u16(e+20) || fat12_meta_u16(e+26) || fat12_meta_u32(e+28)){
            ++s->errors;s->ambiguous=1;return IFS_FS_OK;
        }
        if(d->dir.self || e[11]!=8u || !ns_label_valid(e) || s->labels){
            /* No allocated payload is associated with this label. Keep
             * the first valid root label; discard invalid/extra labels. */
            ++s->errors;uint8_t fixed[32];memcpy(fixed,e,32);fixed[0]=0xe5u;
            return ns_stage(s,at,e,fixed);
        }
        s->labels=1;memcpy(s->root_label,e,11);
        return IFS_FS_OK;
    }
    int lfn_rc=ns_finish_lfn(d,e);if(lfn_rc!=IFS_FS_OK)return lfn_rc;
    /* For duplicate detection the second table contains only entries
     * visited in this pass. The complete prepass table is reserved for
     * collision-free repair aliases. */
    if(e[11]&0x10u){
        unsigned child=fat12_meta_u16(e+26);
        if(child<2u || child>=s->limit || s->queued>=s->limit || ns_seen(s,child)){
            ++s->errors;s->ambiguous=1;
        }else{return ns_enqueue(s,child,d->dir.self);}
    }
    return IFS_FS_OK;
}
/* Iterate full logical directory, including the two mandatory dot slots
 * even if damaged. Stop ordinary records at the first zero end marker. */
static int ns_walk(NsState *d,int prepass,NsState *all)
{
    NsScan *s=d->s;uint32_t cluster=d->dir.self,steps=0;
    uint8_t sector[4096];int ended=0,rc=IFS_FS_OK;
    d->ordinal=0;
    do{
        if(ns_cancel(s))return IFS_FS_BUSY;
        uint64_t base=cluster?s->g.data_offset+(uint64_t)(cluster-2u)*s->g.cluster_bytes:s->g.root_offset;
        uint32_t bytes=cluster?s->g.cluster_bytes:s->g.root_entries*32u;
        /* Read a bounded, contiguous directory window rather than one
         * native sector per callback. No cache survives this scan. */
        for(uint32_t off=0;off<bytes && !ended;off+=sizeof sector){
            uint32_t take=bytes-off<sizeof sector?bytes-off:sizeof sector;
            rc=ifs_fs_host_read_bytes_v2(s->h,base+off,sector,take);if(rc!=IFS_FS_OK)return rc;
            for(uint32_t j=0;j<take;j+=32,++d->ordinal){
                const uint8_t *e=sector+j;uint64_t at=base+off+j;
                if(!e[0] && !(d->dir.self && d->ordinal<2u)){ended=1;break;}
                if(!prepass && !(d->dir.self && d->ordinal<2u) &&
                   e[0] && e[0]!=0xe5u && e[11]!=0x0fu && !(e[11]&8u)){
                    int duplicate=0,invalid=!ns_name_valid(e);
                    rc=ns_add(d,e,&duplicate);if(rc!=IFS_FS_OK)return rc;
                    /* Queue the directory and validate LFN before modifying
                     * its alias. Valid attached LFN checksums follow a rename. */
                    rc=ns_record(d,e,at,0);if(rc!=IFS_FS_OK)return rc;
                    if(invalid || duplicate){
                        ++s->errors;
                        if(s->repair){
                            uint8_t fixed[32];memcpy(fixed,e,32);
                            rc=ns_new_name(all,fixed);if(rc!=IFS_FS_OK)return rc;
                            rc=ns_stage(s,at,e,fixed);if(rc!=IFS_FS_OK)return rc;
                            for(unsigned n=0;n<d->count;++n){
                                uint8_t l[32];memcpy(l,d->lfn[n].raw,32);l[13]=(uint8_t)ns_sum(fixed);
                                rc=ns_stage(s,d->lfn[n].at,d->lfn[n].raw,l);if(rc!=IFS_FS_OK)return rc;
                            }
                        }
                    }
                    d->count=d->expected=d->broken=0;
                }else{
                    rc=ns_record(d,e,at,prepass);if(rc!=IFS_FS_OK)return rc;
                }
            }
        }
        if(ended || !cluster)break;
        unsigned next=ns_next(s,cluster);
        if(next>=ns_eoc())break;
        if(next<2u || next>=s->limit || ++steps>=s->limit)return IFS_FS_CORRUPT;
        cluster=next;
    }while(1);
    return prepass?IFS_FS_OK:ns_discard_lfn(d);
}
static int ns_scan(void *context,int repair,uint64_t *errors)
{
    *errors=0;
    if(!common_session_valid(context))return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    if(repair && (!common_writable() || !(h->capabilities&IFS_FS_HOST_DURABLE)))return IFS_FS_ACCESS;
    NsScan s={.h=h,.repair=repair};
    IfsFatV2ProbeIo probe={h,IFS_FS_OK};
    IfsClassicFatIo io={common_probe_read,&probe,h->volume_bytes};
    if(ifs_classic_fat_probe(&io,&s.g)!=0)return probe.error==IFS_FS_OK?IFS_FS_CORRUPT:probe.error;
    s.limit=s.g.cluster_count+2u;
    size_t bytes=(size_t)s.g.sectors_per_fat*s.g.bytes_per_sector;
    /* Only the live FAT entries are needed; ignore arbitrary table padding. */
    size_t used=IFS_FATFS_ONLY==12?((size_t)(s.limit-1u)+(s.limit-1u)/2u+2u):(size_t)s.limit*2u;
    if(used>bytes)return IFS_FS_CORRUPT;
    s.fat=h->allocate(h->context,used);
    size_t seen_bytes=(s.limit+7u)/8u;
    s.seen=h->allocate(h->context,seen_bytes);
    int rc=IFS_FS_NO_MEMORY;
    if(!s.fat || !s.seen)goto done;
    memset(s.seen,0,seen_bytes);
    rc=ifs_fs_host_read_bytes_v2(h,s.g.fat_offset,s.fat,(uint32_t)used);if(rc!=IFS_FS_OK)goto done;
    rc=ifs_fs_host_read_bytes_v2(h,0,s.boot,sizeof s.boot);if(rc!=IFS_FS_OK)goto done;
    rc=ns_enqueue(&s,0,0);if(rc!=IFS_FS_OK)goto done;
    for(uint32_t n=0;n<s.queued;++n){
        NsState d={.s=&s,.dir=s.queue[n]},all={.s=&s,.dir=s.queue[n]};
        if(repair)rc=ns_walk(&all,1,NULL);
        if(rc==IFS_FS_OK)rc=ns_walk(&d,0,&all);
        if(d.names)h->release(h->context,d.names);
        if(all.names)h->release(h->context,all.names);
        if(rc!=IFS_FS_OK)goto done;
    }
    if(!s.labels)memcpy(s.root_label,"NO NAME    ",11);
    if(fat12_meta_u16(s.boot+11)==s.g.bytes_per_sector && s.boot[38]==0x29u && memcmp(s.boot+43,s.root_label,11)){
        ++s.errors;
        uint8_t fixed[32];memcpy(fixed,s.boot+32,32);memcpy(fixed+11,s.root_label,11);
        rc=ns_stage(&s,32,s.boot+32,fixed);if(rc!=IFS_FS_OK)goto done;
    }
    if(!repair){*errors=s.errors;rc=IFS_FS_OK;goto done;}
    if(s.ambiguous){rc=IFS_FS_CORRUPT;goto done;}
    if(!s.errors){rc=IFS_FS_OK;goto done;}
    if(!s.patches){rc=IFS_FS_CORRUPT;goto done;}
    uint8_t raw[32];
    for(NsPatch *p=s.patches;p;p=p->next){
        rc=ifs_fs_host_read_bytes_v2(h,p->at,raw,32);
        if(rc!=IFS_FS_OK)goto done;
        if(memcmp(raw,p->before,32)){rc=IFS_FS_CORRUPT;goto done;}
    }
    if(ns_cancel(&s)){rc=IFS_FS_BUSY;goto done;}
    IfsFatfsIo transport=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    for(NsPatch *p=s.patches;p;p=p->next){
        rc=ifs_fs_host_write_bytes_v2(h,p->at,p->after,32);if(rc!=IFS_FS_OK)goto fault;
        rc=fat12_meta_flush(h);if(rc!=IFS_FS_OK)goto fault;
        rc=ifs_fs_host_read_bytes_v2(h,p->at,raw,32);if(rc!=IFS_FS_OK)goto fault;
        if(memcmp(raw,p->after,32)){rc=IFS_FS_IO_ERROR;goto fault;}
    }
    if(attach(&transport)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    *errors=s.errors;rc=IFS_FS_OK;goto done;
fault:
    common_session.mutation_fault=1;
done:
    while(s.patches){NsPatch *p=s.patches;s.patches=p->next;h->release(h->context,p);}
    if(s.queue)h->release(h->context,s.queue);
    if(s.seen)h->release(h->context,s.seen);
    if(s.fat)h->release(h->context,s.fat);
    return rc;
}
#endif

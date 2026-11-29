/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Classic FAT format arithmetic follows the validated BPB and FAT-entry models from
 * Infiltrator-Projects/Defragmenter:
 * defragger/gui/filesystems/fat/native/fat_volume.c and Test Media's
 * test_media_raw_fat.c. This translation removes Linux/Defragmenter runtime
 * dependencies to enable one self-contained, read-only format module.
 */
#include "classic_fat_module.h"
#ifndef IFS_CLASSIC_FAT_BITS
#error "Build one FAT variant at a time via its explicit format wrapper"
#endif
#if IFS_CLASSIC_FAT_BITS == 12
#define IFS_CLASSIC_FAT_ID "fat12"
#define IFS_CLASSIC_FAT_NAME "FAT12"
#elif IFS_CLASSIC_FAT_BITS == 16
#define IFS_CLASSIC_FAT_ID "fat16"
#define IFS_CLASSIC_FAT_NAME "FAT16"
#else
#error "Only independently qualified FAT12 and FAT16 are supported"
#endif



static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int pow2(uint32_t n) { return n && (n & (n - 1u)) == 0; }

static int bounded_read(const IfsClassicFatIo *io, uint64_t offset,
                        void *dst, uint32_t n)
{
    if (!io || !io->read_at || !dst || offset > io->device_bytes ||
        n > io->device_bytes - offset)
        return -1;
    return io->read_at(io->context, offset, dst, n) == 0 ? 0 : -1;
}

/* DOS 1.x predates the BIOS parameter block. Recognize only the four
 * historical floppy sizes, a real bootstrap jump, a zero DOS 2.x BPB
 * and the expected media/reserved entries in at least one allocation table.
 * No geometry inference for arbitrary or partially corrupted BPBs. */
int ifs_classic_fat_probe_dos1(const IfsClassicFatIo *io,IfsClassicFatVolume *v)
{
#if IFS_CLASSIC_FAT_BITS == 12
    static const struct {uint32_t sectors;uint16_t roots;uint8_t spc,fat,media;} layouts[]={
        {320u,64u,1u,1u,0xfeu},{360u,64u,1u,2u,0xfcu},
        {640u,112u,2u,1u,0xffu},{720u,112u,2u,2u,0xfdu}
    };
    uint8_t boot[512],first[3];
    if(!v || bounded_read(io,0,boot,sizeof boot)!=0 ||
       !((boot[0]==0xebu && boot[2]==0x90u) || boot[0]==0xe9u))return -1;
    for(unsigned j=11u;j<28u;++j)if(boot[j])return -1;
    for(unsigned j=0;j<sizeof layouts/sizeof layouts[0];++j){
        if(io->device_bytes!=(uint64_t)layouts[j].sectors*512u)continue;
        unsigned valid=0;
        for(unsigned k=0;k<2u;++k){
            if(bounded_read(io,(uint64_t)(1u+k*layouts[j].fat)*512u,first,sizeof first))return -1;
            if(first[0]==layouts[j].media && (first[1]&15u)==15u &&
               (((unsigned)first[1]>>4)|((unsigned)first[2]<<4))>=0xff8u)++valid;
        }
        if(!valid)return -1;
        const uint32_t root=1u+2u*layouts[j].fat;
        const uint32_t data=root+layouts[j].roots/16u;
        IfsClassicFatVolume g={0};
        g.volume_bytes=io->device_bytes;g.fat_offset=512u;
        g.root_offset=(uint64_t)root*512u;g.data_offset=(uint64_t)data*512u;
        g.cluster_bytes=512u*layouts[j].spc;
        g.cluster_count=(layouts[j].sectors-data)/layouts[j].spc;
        g.total_sectors=layouts[j].sectors;g.root_entries=layouts[j].roots;
        g.bytes_per_sector=512u;g.sectors_per_fat=layouts[j].fat;
        g.sectors_per_cluster=layouts[j].spc;g.fat_copies=2u;
        *v=g;return 0;
    }
#else
    (void)io;(void)v;
#endif
    return -1;
}
int ifs_classic_fat_probe(const IfsClassicFatIo *io, IfsClassicFatVolume *v)
{
    uint8_t boot[512];
    if (!v || bounded_read(io, 0, boot, sizeof boot) != 0)return -1;
#if IFS_CLASSIC_FAT_BITS == 12
    if(!le16(boot+11))return ifs_classic_fat_probe_dos1(io,v);
#endif
    if(boot[510]!=0x55u || boot[511]!=0xaau)return -1;
    const uint32_t bps = le16(boot + 11);
    const uint32_t spc = boot[13];
    const uint32_t reserved = le16(boot + 14);
    const uint32_t copies = boot[16];
    const uint32_t roots = le16(boot + 17);
    const uint32_t spf = le16(boot + 22);
    const uint32_t total = le16(boot + 19) ? le16(boot + 19) : le32(boot + 32);
    if ((bps != 512u && bps != 1024u && bps != 2048u && bps != 4096u) ||
        !pow2(spc) || spc > 128u || !reserved || !copies || copies > 4u ||
        !roots || !spf || !total || le16(boot + 11) != bps ||
        (boot[21]!=0xf0u && boot[21]<0xf8u))
        return -1;

    const uint64_t root_sectors = ((uint64_t)roots * 32u + bps - 1u) / bps;
    const uint64_t before_data = (uint64_t)reserved +
                                 (uint64_t)copies * spf + root_sectors;
    if (before_data >= total || (uint64_t)total * bps > io->device_bytes)
        return -1;

    const uint64_t clusters = (total - before_data) / spc;
    /* Format classification depends on cluster COUNT, never FAT16 string. */
#if IFS_CLASSIC_FAT_BITS == 12
    if (clusters == 0 || clusters >= 4085u ||
        ((uint64_t)spf * bps * 2u) / 3u <= clusters + 1u)
        return -1;
#else
    if (clusters < 4085u || clusters >= 65525u ||
        (uint64_t)spf * bps / 2u <= clusters + 1u)
        return -1;
#endif
    const uint64_t root_start =
        ((uint64_t)reserved + (uint64_t)copies * spf) * bps;
    const uint64_t data_start = before_data * bps;
    const uint64_t volume_size = (uint64_t)total * bps;
    if (data_start >= volume_size || root_start + (uint64_t)roots * 32u > data_start)
        return -1;

    IfsClassicFatVolume result = {0};
    result.volume_bytes = volume_size;
    result.fat_offset = (uint64_t)reserved * bps;
    result.root_offset = root_start;
    result.data_offset = data_start;
    result.cluster_bytes = bps * spc;
    result.cluster_count = (uint32_t)clusters;
    result.total_sectors = total;
    result.root_entries = roots;
    result.bytes_per_sector = (uint16_t)bps;
    result.sectors_per_fat = (uint16_t)spf;
    result.sectors_per_cluster = (uint8_t)spc;
    result.fat_copies = (uint8_t)copies;

    /* Geometry alone is insufficient, but a valid redundant header
     * identifies a damaged FAT volume without requiring any repair
     * during probe. The mounted provider gates ordinary mutation until
     * an explicit full-ownership-validated mirror repair. */
    uint8_t first[4];int valid=0;
    for(uint32_t copy=0;copy<copies;++copy){
        uint64_t at=result.fat_offset+(uint64_t)copy*spf*bps;
        if(bounded_read(io,at,first,sizeof first)!=0)return -1;
        if(first[0]!=boot[21])continue;
#if IFS_CLASSIC_FAT_BITS == 12
        if((first[1]&15u)!=15u || ((uint16_t)(first[1]>>4)|((uint16_t)first[2]<<4))<0xff8u)continue;
#else
        if(first[1]!=0xffu || (le16(first+2)|0xc000u)<0xfff8u)continue;
#endif
        valid=1;break;
    }
    if(!valid)return -1;
    *v = result;
    return 0;
}
static int fat_entry(const IfsClassicFatIo *io, const IfsClassicFatVolume *v,
                     uint32_t cluster, uint16_t *next)
{
    if (!v || !next || cluster < 2u || cluster > v->cluster_count + 1u)
        return -1;
#if IFS_CLASSIC_FAT_BITS == 12
    const uint64_t offset = v->fat_offset +
                            (uint64_t)cluster + (uint64_t)cluster / 2u;
#else
    const uint64_t offset = v->fat_offset + (uint64_t)cluster * 2u;
#endif
    if (offset + 2u > v->fat_offset +
                     (uint64_t)v->sectors_per_fat * v->bytes_per_sector)
        return -1;
    uint8_t pair[2];
    if (bounded_read(io, offset, pair, sizeof pair) != 0)
        return -1;
#if IFS_CLASSIC_FAT_BITS == 12
    *next = (cluster & 1u)
        ? (uint16_t)(((uint16_t)pair[0] >> 4) |
                     ((uint16_t)pair[1] << 4))
        : (uint16_t)((uint16_t)pair[0] |
                     (((uint16_t)pair[1] & 0x0fu) << 8));
#else
    *next = le16(pair);
#endif
    return 0;
}

/* Non-destructive FAT12 integrity check. Reuses this module's validated
 * BPB, bounded I/O and packed 12-bit entry parser. No separate engine.
 * No recursion, heap allocation, automatic reclamation or media writes. */
#define FAT12_CHECK_SLOTS 4086u
static int fsck_claim(const IfsClassicFatIo *io, const IfsClassicFatVolume *v,
                      uint8_t *owners, uint32_t first, uint32_t wanted,
                      int directory, uint32_t *errors)
{
    uint32_t c=first, max=v->cluster_count+1u;
    if (!first && !wanted && !directory) return 0;
    if (!first || (!directory && !wanted)) {++*errors;return 1;}
    for(uint32_t n=0;n<v->cluster_count;++n) {
        uint16_t next;
        if(c<2u || c>max || owners[c] ||
           (!directory && n>=wanted)) {++*errors;return 1;}
        owners[c]=1u;
        if(fat_entry(io,v,c,&next)!=0) return -1;
        if(next>=0xff8u) {
            if(!directory && n+1u!=wanted) ++*errors;
            return 0;
        }
        if(next<2u || next>max) {++*errors;return 1;}
        c=next;
    }
    ++*errors;
    return 1;
}
static int fsck_record(const IfsClassicFatIo *io,const IfsClassicFatVolume *v,
                       const uint8_t e[32],uint8_t *owners,
                       uint16_t *queue,uint32_t *count,uint32_t *errors)
{
    uint32_t first=le16(e+26),size=le32(e+28);
    int is_dir=(e[11]&0x10u)!=0;
    if(e[0]==0xe5u || e[11]==0x0fu || (e[11]&0x08u)) return 0;
    if(is_dir && e[0]=='.' && (e[1]==' ' || e[1]=='.')) return 0;
    if(le16(e+20)!=0u || (is_dir && size!=0u)) ++*errors;
    if(is_dir) {
        if(first<2u || first>v->cluster_count+1u ||
           *count>=v->cluster_count) {++*errors;return 1;}
        queue[(*count)++]=(uint16_t)first;
        return 0;
    }
    uint32_t wanted=size/v->cluster_bytes+(size%v->cluster_bytes!=0u);
    if(wanted>v->cluster_count) {++*errors;return 1;}
    return fsck_claim(io,v,owners,first,wanted,0,errors);
}
int ifs_classic_fat_check(const IfsClassicFatIo *io,
                          const IfsClassicFatVolume *v,uint32_t *errors_out)
{
#if IFS_CLASSIC_FAT_BITS != 12
    (void)io;(void)v;(void)errors_out;
    return -1;
#else
    uint8_t owners[FAT12_CHECK_SLOTS]={0},a[128],b[128],e[32];
    uint16_t queue[FAT12_CHECK_SLOTS];
    uint32_t errors=0,count=0,head=0;
    uint32_t max=v?v->cluster_count+1u:0u;
    if(!io || !v || !errors_out || !io->read_at || max<2u ||
       max>=FAT12_CHECK_SLOTS || !v->fat_copies ||
       v->fat_copies>4u || !v->cluster_bytes ||
       !v->bytes_per_sector || v->volume_bytes>io->device_bytes)
        return -1;
    *errors_out=0;
    const uint64_t fat_bytes=(uint64_t)v->sectors_per_fat*v->bytes_per_sector;
    const uint64_t used_bytes=(uint64_t)max+max/2u+2u;
    if(used_bytes>fat_bytes) return -1;
    for(uint32_t copy=1u;copy<v->fat_copies;++copy) {
        for(uint64_t off=0u;off<used_bytes;off+=sizeof a) {
            uint32_t n=(uint32_t)(used_bytes-off<sizeof a ?
                                   used_bytes-off:sizeof a);
            if(bounded_read(io,v->fat_offset+off,a,n)!=0 ||
               bounded_read(io,v->fat_offset+(uint64_t)copy*fat_bytes+off,b,n)!=0)
                return -1;
            for(uint32_t j=0;j<n;++j) {
                /* An even final FAT12 entry uses only the low nibble
                 * of its second byte. The high nibble belongs to an
                 * out-of-domain entry and is not a mirror discrepancy. */
                uint8_t mask=(off+j+1u==used_bytes && !(max&1u))?0x0fu:0xffu;
                if((a[j]&mask)!=(b[j]&mask)){++errors;break;}
            }
        }
    }
    for(uint32_t n=0;n<v->root_entries;++n) {
        if(bounded_read(io,v->root_offset+(uint64_t)n*32u,e,32u)!=0) return -1;
        if(!e[0]) break;
        if(fsck_record(io,v,e,owners,queue,&count,&errors)<0) return -1;
    }
    while(head<count) {
        uint32_t c=queue[head++],start=c;
        int end=0;
        int result=fsck_claim(io,v,owners,c,0u,1,&errors);
        if(result<0) return -1;
        if(result!=0) continue;
        for(uint32_t step=0;step<v->cluster_count && !end;++step) {
            for(uint32_t off=0;off<v->cluster_bytes;off+=32u) {
                uint64_t at=v->data_offset+(uint64_t)(c-2u)*v->cluster_bytes+off;
                if(at+32u>v->volume_bytes ||
                   bounded_read(io,at,e,32u)!=0) return -1;
                if(!e[0]) {end=1;break;}
                if(fsck_record(io,v,e,owners,queue,&count,&errors)<0) return -1;
            }
            if(!end) {
                uint16_t next;
                if(fat_entry(io,v,c,&next)!=0) return -1;
                if(next>=0xff8u) break;
                if(next<2u || next>max) {++errors;break;}
                c=next;
            }
        }
        (void)start;
    }
    for(uint32_t cluster=2u;cluster<=max;++cluster) {
        uint16_t next;
        if(fat_entry(io,v,cluster,&next)!=0) return -1;
        if(next!=0u && next!=0xff7u &&
           !(next>max && next>=0xff0u && next<=0xff6u) && !owners[cluster])
            ++errors;
    }
    *errors_out=errors;
    return 0;
#endif
}


/* Independently validate every allocation table against the live namespace.
 * A unique consistent table, or multiple logically identical consistent
 * tables, establishes authority. Different consistent tables are ambiguous:
 * refuse rather than guessing which file data the user intended.
 * Never modify the selected source; interruption leaves it available.
 * Returns 0=success, 1=no unique valid authority, 2=no redundant FAT,
 * -1=I/O error. Repaired counts changed 128-byte mirror chunks. */
int ifs_classic_fat_repair_mirrors(
    const IfsClassicFatIo *io,const IfsClassicFatVolume *volume,
    IfsClassicFatWriteAt write_at,IfsClassicFatFlush flush,
    uint32_t *repaired,uint32_t selected_copy)
{
#if IFS_CLASSIC_FAT_BITS != 12
    (void)io;(void)volume;(void)write_at;(void)flush;(void)repaired;(void)selected_copy;
    return 2;
#else
    IfsClassicFatVolume candidate;
    uint8_t source[128],target[128],boot[512],first[3];
    uint32_t errors=0,changes=0;
    uint64_t fat_bytes;
    if(!io || !volume || !write_at || !flush || !repaired ||
       !io->read_at || volume->fat_copies>4u ||
       !volume->sectors_per_fat || !volume->bytes_per_sector)
        return -1;
    *repaired=0u;
    /* A single FAT is a legitimate native layout. Validate its allocation
     * authority just as for redundant copies; a clean table needs no copy. */
    if(!volume->fat_copies) return -1;
    if(selected_copy>volume->fat_copies)return 1;
    fat_bytes=(uint64_t)volume->sectors_per_fat*volume->bytes_per_sector;
    /* The FAT12 allocation domain is at most 4,084 data clusters.
     * Reject abusive FAT padding instead of scanning an unbounded target. */
    if(fat_bytes>16u*1024u*1024u ||
       volume->fat_offset+(uint64_t)volume->fat_copies*fat_bytes >
           volume->root_offset)
        return -1;
    /* Repair only live entries. Unused FAT padding and the high nibble
     * of a final even entry are not allocation metadata and may differ
     * between copies without indicating corruption. */
    const uint32_t max=volume->cluster_count+1u;
    const uint64_t used_bytes=(uint64_t)max+max/2u+2u;
    if(used_bytes>fat_bytes)return -1;
    if(bounded_read(io,0,boot,sizeof boot)!=0)return -1;
    uint8_t expected_media=boot[21];
    if(!le16(boot+11)){
        /* A validated fixed-size geometry establishes the historical
         * media descriptor, even when the primary FAT header is damaged. */
        switch(volume->total_sectors){
        case 320u: expected_media=0xfeu;break;
        case 360u: expected_media=0xfcu;break;
        case 640u: expected_media=0xffu;break;
        case 720u: expected_media=0xfdu;break;
        default:return -1;
        }
    }
    uint64_t authority=0u;
    for(uint32_t copy=0u;copy<volume->fat_copies;++copy){
        if(selected_copy && copy+1u!=selected_copy)continue;
        candidate=*volume;
        candidate.fat_offset=volume->fat_offset+(uint64_t)copy*fat_bytes;
        candidate.fat_copies=1u;
        if(bounded_read(io,candidate.fat_offset,first,sizeof first)!=0)return -1;
        if(first[0]!=expected_media || (first[1]&15u)!=15u ||
           ((uint16_t)(first[1]>>4)|((uint16_t)first[2]<<4))<0xff8u)continue;
        if(ifs_classic_fat_check(io,&candidate,&errors)!=0)return -1;
        if(errors)continue;
        if(!authority){authority=candidate.fat_offset;continue;}
        for(uint64_t offset=0;offset<used_bytes;offset+=sizeof source){
            uint32_t size=(uint32_t)(used_bytes-offset<sizeof source?used_bytes-offset:sizeof source);
            if(bounded_read(io,authority+offset,source,size)!=0 ||
               bounded_read(io,candidate.fat_offset+offset,target,size)!=0)return -1;
            for(uint32_t i=0;i<size;++i){
                uint8_t mask=(offset+i+1u==used_bytes && !(max&1u))?15u:255u;
                if((source[i]&mask)!=(target[i]&mask))return 1;
            }
        }
    }
    if(!authority)return 1;
    for(uint32_t copy=0u;copy<volume->fat_copies;++copy) {
        const uint64_t destination=volume->fat_offset+(uint64_t)copy*fat_bytes;
        if(destination==authority)continue;
        for(uint64_t offset=0;offset<used_bytes;offset+=sizeof source) {
            uint32_t size=(uint32_t)(used_bytes-offset<sizeof source ?
                                     used_bytes-offset:sizeof source);
            int mismatch=0;
            if(bounded_read(io,authority+offset,source,size)!=0 ||
               bounded_read(io,destination+offset,target,size)!=0)
                return -1;
            for(uint32_t i=0;i<size;++i) {
                const uint8_t mask=(offset+i+1u==used_bytes && !(max&1u))?0x0fu:0xffu;
                const uint8_t corrected=(uint8_t)((source[i]&mask)|(target[i]&~mask));
                if(corrected!=target[i])mismatch=1;
                target[i]=corrected;
            }
            if(mismatch) {
                if(destination+offset>volume->volume_bytes ||
                   size>volume->volume_bytes-destination-offset ||
                   write_at(io->context,destination+offset,target,size)!=0)
                    return -1;
                ++changes;
            }
        }
        if(changes && flush(io->context)!=0) return -1;
    }
    if(ifs_classic_fat_check(io,volume,&errors)!=0 || errors!=0u)
        return -1;
    *repaired=changes;
    return 0;
#endif
}


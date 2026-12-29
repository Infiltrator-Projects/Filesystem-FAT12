/* Infiltrator FAT12. The caller owns the per-volume operation gate, the
 * checked sector transports and the eight mount leases. Persistent state is
 * limited to the lease's geometry and open handles. All directory offsets
 * are record numbers relative to a directory, never borrowed sector buffers.
 */
#include "single.inc"
#include "oem932.inc"
#include "oem936.inc"
#include "oem949.inc"
#include "oem950.inc"

static const uint16_t *native_page(uint16_t page)
{
    switch (page) {
    case 437: return oem437;
    case 720: return oem720;
    case 737: return oem737;
    case 775: return oem775;
    case 850: return oem850;
    case 852: return oem852;
    case 855: return oem855;
    case 857: return oem857;
    case 858: return oem858;
    case 860: return oem860;
    case 861: return oem861;
    case 862: return oem862;
    case 863: return oem863;
    case 864: return oem864;
    case 865: return oem865;
    case 866: return oem866;
    case 869: return oem869;
    case 932: return oem932;
    case 936: return oem936;
    case 949: return oem949;
    case 950: return oem950;
    default: return NULL;
    }
}
static int fat12_setcp(WORD cp) { return native_page(cp) ? FR_OK : FR_INVALID_PARAMETER; }
static NativeChar fat12_wtoupper(NativeChar u)
{
    if(u<128) return u>='a' && u<='z' ? (NativeChar)(u-32) : u;
    size_t a=0,b=sizeof(native_upper)/sizeof(native_upper[0]);
    while(a<b) {
        size_t m=(a+b)/2;
        if(native_upper[m][0]<u)a=m+1;
        else if(native_upper[m][0]>u)b=m;
        else return native_upper[m][1];
    }
    return u;
}
static NativeChar fat12_oem2uni(NativeChar x,WORD page)
{
    const uint16_t *m=native_page(page);
    return m && (x<256 || page>=900) ? m[x] : 0;
}
static WORD fat12_uni2oem(DWORD u,WORD page)
{
    if(u<128)return (WORD)u;
    const uint16_t *m=native_page(page);
    if(m && u<=65535u)
        for(unsigned j=128;j<(page>=900?65536u:256u);++j)if(m[j]==u)return (WORD)j;
    return 0;
}
int fat12_dbcs_lead(BYTE c)
{
    if(short_codepage==932)return (c>=129 && c<=159)||(c>=224 && c<=252);
    return short_codepage>=900 && c>=129 && c<=254;
}
int fat12_dbcs_trail(BYTE c)
{
    switch(short_codepage){
    case 932:return c>=64 && c!=127 && c<=252;
    case 936:return c>=64 && c!=127 && c<=254;
    case 949:return (c>=65 && c<=90)||(c>=97 && c<=122)||(c>=129 && c<=254);
    case 950:return (c>=64 && c<=126)||(c>=161 && c<=254);
    default:return 0;
    }
}
static uint32_t native_get(const BYTE *b,unsigned n)
{
    uint32_t value=0;
    while(n)value=(value<<8)|b[--n];
    return value;
}
static void native_put(BYTE *b, uint32_t v, unsigned n)
{
    while(n--){*b++=(BYTE)v;v>>=8;}
}
static int native_barrier(void) {return disk_ioctl(0,CTRL_SYNC,NULL)==RES_OK?FR_OK:FR_IO;}
static int fat12_mount(NativeVolume *fs,const char *drive,int eager)
{
    (void)drive;(void)eager;
    if(!fs)return FR_OK;
    IfsClassicFatVolume g;
    const IfsClassicFatIo io={device.read_at,device.user,device.partition_bytes};
    if(ifs_classic_fat_probe(&io,&g) || g.bytes_per_sector!=device.sector_bytes)return FR_INT_ERR;
    *fs=(NativeVolume){.fs_type=12,.fatbase=(DWORD)(g.fat_offset/g.bytes_per_sector),
        .dirbase=(DWORD)(g.root_offset/g.bytes_per_sector),.database=(DWORD)(g.data_offset/g.bytes_per_sector),
        .n_fatent=g.cluster_count+2u,.fsize=g.sectors_per_fat,.n_fats=g.fat_copies,
        .n_rootdir=g.root_entries,.csize=g.sectors_per_cluster,.last_clst=1};
    return FR_OK;
}

/* The preview path captures sector zero only. The committing path publishes
 * the header after zeroing the root and making all physical FATs durable. */
static int fat12_mkfs(const char *drive,const NativeFormat *o,void *work,UINT space)
{
    (void)drive;
    const unsigned b=device.sector_bytes, unit=o->au_size?o->au_size:b;
    const uint64_t total=device.partition_bytes/b, root=(o->roots*32u+b-1u)/b;
    if(!work || space<b || total>UINT32_MAX || !o->copies || o->copies>4 ||
       !o->roots || o->roots>32768 || unit<b || unit>65536 || (unit&(unit-1)))return FR_INVALID_PARAMETER;
    const unsigned spc=unit/b;
    unsigned fat=1;
    uint64_t clusters=0;
    for(;;) {
        uint64_t used=1u+root+o->copies*fat;
        if(total<=used)return FR_INVALID_PARAMETER;
        clusters=(total-used)/spc;
        if(clusters<=32 || clusters>4096)return FR_INVALID_PARAMETER;
        if((uint64_t)fat*b*2u >= (clusters+2u)*3u)break;
        ++fat;
    }
    if(clusters>=4085)return FR_INVALID_PARAMETER;
    const unsigned floppy=(b==512 && total==2880 && spc==1);
    BYTE *sector=work;
    if(!format_preview){
        for(unsigned k=0;k<o->copies;++k){
            for(unsigned i=0;i<fat;++i){
                memset(sector,0,b);
                if(!i){sector[0]=floppy?0xf0:0xf8;sector[1]=sector[2]=255;}
                if(disk_write(0,sector,1u+fat*k+i,1))return FR_IO;
            }
        }
        memset(sector,0,b);
        for(unsigned j=0;j<root;++j)
            if(disk_write(0,sector,1u+o->copies*fat+j,1))return FR_IO;
        if(native_barrier())return FR_IO;
    }
    memset(sector,0,b);
    sector[0]=0xeb;sector[1]=0x3c;sector[2]=0x90;
    memcpy(sector+3,"INFILTR ",8);native_put(sector+11,b,2);
    sector[13]=(BYTE)spc;sector[14]=1;sector[16]=(BYTE)o->copies;
    native_put(sector+17,o->roots,2);
    native_put(sector+(total<65536?19:32),(uint32_t)total,total<65536?2:4);
    sector[21]=floppy?0xf0:0xf8;native_put(sector+22,fat,2);
    native_put(sector+24,floppy?18u:63u,2);native_put(sector+26,floppy?2u:255u,2);
    sector[36]=floppy?0:128;sector[38]=41;
    native_put(sector+39,get_fattime()^(uint32_t)total,4);
    memcpy(sector+43,"NO NAME    FAT12   ",19);
    sector[62]=0xcd;sector[63]=0x18;
    sector[510]=0x55;sector[511]=0xaa;
    return disk_write(0,sector,0,1)?FR_IO:native_barrier();
}

static unsigned native_unit(void) { return volume.csize*device.sector_bytes; }
static int native_valid(DWORD c){return c>=2 && c<volume.n_fatent;}
static DWORD native_base(DWORD c){return volume.database+(c-2u)*volume.csize;}

/* Two consecutive 12-bit links share a byte. The pair for one link can
 * straddle physical sectors. Preserve the neighbouring nibble in each
 * individual mirror, including mirrors with different reserved bits. */
static int native_link(DWORD cluster,DWORD *value,int change)
{
    if(!native_valid(cluster))return FR_INT_ERR;
    const unsigned b=device.sector_bytes, at=cluster+cluster/2u;
    const unsigned page=at/b, pos=at%b, span=pos+1u==b?2u:1u;
    if(page+span>volume.fsize)return FR_INT_ERR;
    BYTE pair[8192];
    for(unsigned k=0;k<(change?volume.n_fats:1u);k++){
        DWORD sector=volume.fatbase+page+k*volume.fsize;
        if(disk_read(0,pair,sector,span))return FR_IO;
        DWORD word=native_get(pair+pos,2),shift=(cluster&1u)*4u;
        if(!change){*value=(word>>shift)&0xfffu;return FR_OK;}
        native_put(pair+pos,(word&~(0xfffu<<shift))|((*value&0xfffu)<<shift),2);
        if(disk_write(0,pair,sector,span))return FR_IO;
    }
    return FR_OK;
}
DWORD fat12_next_cluster(NativeFile *file,DWORD c)
{
    (void)file;
    DWORD next=0;
    return native_link(c,&next,0)?UINT32_MAX:next;
}
static int native_point(DWORD c,DWORD next){return native_link(c,&next,1);}
static int native_next(DWORD c,DWORD *next)
{
    int rc=native_link(c,next,0);
    if(rc)return rc;
    if(*next>=0xff8u){*next=0;return FR_OK;}
    return native_valid(*next)?FR_OK:FR_INT_ERR;
}
static int fat12_getfree(const char *path,DWORD *free_clusters,NativeVolume **out)
{
    (void)path;*out=&volume;
    DWORD free_count=0;
    for(DWORD i=2;i<volume.n_fatent;++i){
        DWORD next;int rc=native_link(i,&next,0);
        if(rc)return rc;
        if(!next)++free_count;
    }
    *free_clusters=free_count;
    return FR_OK;
}
static int native_release(DWORD first)
{
    DWORD count=0;
    while(first){
        if(++count>volume.n_fatent-2u)return FR_INT_ERR;
        DWORD next;int rc=native_next(first,&next);
        if(rc)return rc;
        if((rc=native_point(first,0)))return rc;
        first=next;
    }
    return FR_OK;
}
static int native_allocate(DWORD previous,DWORD *fresh)
{
    DWORD c=volume.last_clst;
    for(DWORD j=2;j<volume.n_fatent;++j){
        if(++c>=volume.n_fatent || c<2)c=2;
        DWORD link=0;int rc=native_link(c,&link,0);
        if(rc)return rc;
        if(link)continue;
        /* A partially initialized cluster must never be reachable from the
         * published file. Erase the complete allocation before linking it. */
        BYTE blank[4096]={0};
        for(DWORD i=0;i<volume.csize;++i)
            if(disk_write(0,blank,native_base(c)+i,1))return FR_IO;
        if((rc=native_point(c,0xfff)))return rc;
        if(previous && (rc=native_point(previous,c)))return rc;
        volume.last_clst=c;*fresh=c;return FR_OK;
    }
    return FR_DENIED;
}
static int native_at(DWORD first,DWORD index,int extend,DWORD *out)
{
    if(index>=volume.n_fatent-2u || !native_valid(first))return FR_INT_ERR;
    DWORD c=first;
    BYTE seen[512]={0};
    for(DWORD i=0;i<=index;++i){
        if(seen[c/8]&(1u<<(c%8)))return FR_INT_ERR;
        seen[c/8]|=(BYTE)(1u<<(c%8));
        if(i==index){*out=c;return FR_OK;}
        DWORD next;int rc=native_next(c,&next);
        if(rc)return rc;
        if(!next){
            if(!extend)return FR_NO_FILE;
            rc=native_allocate(c,&next);if(rc)return rc;
        }
        c=next;
    }
    return FR_INT_ERR;
}

/* Resolve directory slots using the same checked chain walk for reads and
 * extensions. The fixed root never acquires a cluster or changes length. */
static int native_slot(DWORD dir,DWORD index,BYTE record[32],int write)
{
    const unsigned b=device.sector_bytes;
    DWORD sector;
    if(dir){
        DWORD c;
        int rc=native_at(dir,index/(native_unit()/32u),write,&c);
        if(rc)return rc;
        sector=native_base(c)+(index/(b/32u))%volume.csize;
    }else{
        if(index>=volume.n_rootdir)return write?FR_DENIED:FR_NO_FILE;
        sector=volume.dirbase+index/(b/32u);
    }
    BYTE page[4096];
    if(disk_read(0,page,sector,1))return FR_IO;
    BYTE *p=page+32u*(index%(b/32u));
    if(!write){memcpy(record,p,32);return FR_OK;}
    memcpy(p,record,32);
    return disk_write(0,page,sector,1)?FR_IO:FR_OK;
}
static DWORD native_slots(DWORD dir)
{
    return dir?(volume.n_fatent-2u)*(native_unit()/32u):volume.n_rootdir;
}
static int native_component(const char *src,size_t bytes,WORD u[260],unsigned *used)
{
    unsigned n=0;
    for(size_t i=0;i<bytes;){
        unsigned a=(BYTE)src[i++],c=a,more=0,min=0;
        if(a>=128){
            if(a>=0xc2&&a<0xe0){more=1;c=a&31;min=128;}
            else if(a>=0xe0&&a<0xf0){more=2;c=a&15;min=2048;}
            else if(a>=0xf0&&a<=0xf4){more=3;c=a&7;min=65536;}
            else return FR_INVALID_NAME;
            while(more--){
                if(i==bytes || ((BYTE)src[i]&192)!=128)return FR_INVALID_NAME;
                c=(c<<6)|((BYTE)src[i++]&63);
            }
        }
        if(c<min || c>0x10ffff || (c>=0xd800 && c<=0xdfff) || c<32 ||
           c==127 || c==0xffff || (c<128 && strchr("\"*/:<>?\\|",(int)c)))return FR_INVALID_NAME;
        if(c>65535){c-=65536u;u[n++]=(WORD)(0xd800u+(c>>10));c=0xdc00u+(c&1023u);}
        u[n++]=(WORD)c;
        if(n>255)return FR_INVALID_NAME;
    }
    if(!n || u[n-1]==' ' || u[n-1]=='.')return FR_INVALID_NAME;
    u[n]=0;*used=n;return FR_OK;
}
static int native_text(const WORD *u,char *out,size_t capacity)
{
    size_t n=0;
    for(unsigned i=0;u[i];++i){
        unsigned c=u[i];
        if(c>=0xd800&&c<=0xdbff){
            if(u[i+1]<0xdc00||u[i+1]>0xdfff)return FR_INT_ERR;
            c=65536u+((c-0xd800u)<<10)+(u[++i]-0xdc00u);
        }else if(c>=0xdc00&&c<=0xdfff)return FR_INT_ERR;
        unsigned len=c<128?1:c<2048?2:c<65536?3:4;
        if(n+len>=capacity)return FR_INVALID_NAME;
        for(unsigned j=len-1;j;j--){out[n+j]=(char)(128u|(c&63u));c>>=6;}
        out[n]=(char)((len==1?0:len==2?192:len==3?224:240)|c);
        n+=len;
    }
    out[n]=0;return FR_OK;
}
static int native_equal(const WORD *x,const WORD *y)
{
    while(*x && *y)if(fat12_wtoupper(*x++)!=fat12_wtoupper(*y++))return 0;
    return *x==*y;
}
static int native_short_text(const BYTE *record,WORD *u,int label)
{
    unsigned n=0;
    for(unsigned k=0;k<(label?1u:2u);++k){
        unsigned begin=k?8:0,end=(label||k)?11:8;
        while(end>begin && record[end-1]==' ')--end;
        if(k && end>begin)u[n++]='.';
        for(unsigned i=begin;i<end;i++){
            unsigned x=record[i];
            if(!i && x==5)x=0xe5;
            if(fat12_dbcs_lead((BYTE)x)){
                if(i+1>=end || !fat12_dbcs_trail(record[i+1]))return FR_INT_ERR;
                x=(x<<8)|record[++i];
            }
            WORD c=fat12_oem2uni((WORD)x,short_codepage);
            if(!c)return FR_INT_ERR;
            if(!label && (record[12]&(k?16:8)) && c>='A' && c<='Z')c+=32;
            u[n++]=c;
        }
    }
    u[n]=0;return FR_OK;
}
static BYTE native_sum(const BYTE *alias)
{
    BYTE sum=0;
    for(unsigned i=0;i<11;i++)sum=(BYTE)((sum>>1)+(sum<<7)+alias[i]);
    return sum;
}
typedef struct {
    DWORD dir,index,first;
    BYTE raw[32];
    WORD name[261],alias[16];
} NativeRecord;
static const BYTE native_positions[]={1,3,5,7,9,14,16,18,20,22,24,28,30};
static int native_scan(DWORD dir,DWORD *cursor,NativeRecord *r)
{
    unsigned pending=0,parts=0;
    BYTE checksum=0;
    while(*cursor<native_slots(dir)){
        DWORD pos=(*cursor)++;
        int rc=native_slot(dir,pos,r->raw,0);if(rc)return rc;
        BYTE *e=r->raw;
        if(!e[0])return FR_NO_FILE;
        if(e[0]==0xe5){pending=parts=0;continue;}
        if(e[11]==15){
            unsigned seq=e[0]&31;
            if(e[0]&64){pending=parts=seq;checksum=e[13];}
            if(!seq || seq>20 || seq!=pending || checksum!=e[13] ||
               e[12] || e[26] || e[27] || (e[0]&0xa0)){pending=parts=0;continue;}
            for(unsigned j=0;j<13;++j)
                r->name[13u*(seq-1u)+j]=(WORD)native_get(e+native_positions[j],2);
            --pending;continue;
        }
        if((e[11]&8)||e[0]=='.'){pending=parts=0;continue;}
        if((rc=native_short_text(e,r->alias,0)))return rc;
        r->dir=dir;r->index=r->first=pos;
        if(parts && !pending && checksum==native_sum(e)){
            r->name[13u*parts]=0;
            unsigned n=0;while(n<260&&r->name[n]&&r->name[n]!=65535)n++;
            if(n && n<=255){r->name[n]=0;r->first=pos-parts;return FR_OK;}
        }
        memcpy(r->name,r->alias,sizeof r->alias);
        return FR_OK;
    }
    return FR_NO_FILE;
}
static int native_find(DWORD dir,const WORD *name,NativeRecord *r)
{
    DWORD pos=0;int rc;
    while(!(rc=native_scan(dir,&pos,r)))
        if(native_equal(name,r->name)||native_equal(name,r->alias))return FR_OK;
    return rc;
}
static int native_lookup(const char *path,NativeRecord *r,WORD *leaf,DWORD *parent)
{
    if(!path)return FR_INVALID_NAME;
    if(path[0]=='0' && path[1]==':')path+=2;
    if(*path=='/')++path;
    DWORD d=0;
    for(;;){
        const char *p=path;while(*p&&*p!='/')++p;
        unsigned used;
        int rc=native_component(path,(size_t)(p-path),leaf,&used);
        if(rc)return rc;
        *parent=d;rc=native_find(d,leaf,r);
        if(!*p)return rc;
        if(rc)return rc==FR_NO_FILE?FR_NO_PATH:rc;
        if(!(r->raw[11]&16))return FR_NO_PATH;
        d=native_get(r->raw+26,2);if(!native_valid(d))return FR_INT_ERR;
        path=p+1;
    }
}

static int native_oem(WORD ch,BYTE *out,unsigned cap,unsigned *used)
{
    WORD code=fat12_uni2oem(fat12_wtoupper(ch),short_codepage);
    if(!code)code=fat12_uni2oem(ch,short_codepage);
    unsigned n=code>255?2:1;
    if(!code || *used+n>cap)return 0;
    if(n==2)out[(*used)++]=(BYTE)(code>>8);
    out[(*used)++]=(BYTE)code;
    return 1;
}
static int native_reserved(const BYTE *s)
{
    if(s[3]==' ' && (!memcmp(s,"NUL",3)||!memcmp(s,"AUX",3)||
       !memcmp(s,"PRN",3)||!memcmp(s,"CON",3)))return 1;
    return s[4]==' ' && s[3]>='1' && s[3]<='9' &&
        (!memcmp(s,"COM",3)||!memcmp(s,"LPT",3));
}
static int native_alias(DWORD dir,const WORD *u,BYTE *alias,unsigned *parts)
{
    unsigned n=0,dot=0,dots=0,mixed=0,pos=0;
    while(u[n]){
        if(u[n]=='.'){dot=n;dots++;}
        if(fat12_wtoupper(u[n])!=u[n])mixed=1;
        ++n;
    }
    memset(alias,' ',11);
    int exact=(!dots || (dots==1 && dot));
    for(unsigned i=0;exact && i<n;++i){
        if(u[i]=='.'){pos=8;continue;}
        if((u[i]<128 && strchr(" +,;=[]",u[i])) ||
           !native_oem(u[i],alias,(dots && i>dot)?11:8,&pos))exact=0;
    }
    if(exact && native_reserved(alias))return FR_INVALID_NAME;
    if(!exact && !fat12_allow_vfat())return FR_INVALID_NAME;
    *parts=(!exact || (mixed && fat12_allow_vfat()))?(n+12u)/13u:0;
    if(exact){if(alias[0]==229)alias[0]=5;return FR_OK;}
    /* Use only invariant bytes for synthetic aliases. The complete name
     * remains in the checked UTF-16 records, independent of the code page. */
    BYTE stem[8],ext[3]={' ',' ',' '};unsigned len=0;
    for(unsigned j=0;j<(dot?dot:n) && len<8;++j){
        unsigned c=fat12_wtoupper(u[j]);
        if(c=='.'||c==' ')continue;
        stem[len++]=(BYTE)(((c>='A'&&c<='Z')||(c>='0'&&c<='9'))?c:'_');
    }
    if(!len)stem[len++]='_';
    if(dot)for(unsigned j=0;j<3 && j+dot+1<n;++j){
        unsigned c=fat12_wtoupper(u[dot+1+j]);
        ext[j]=(BYTE)(((c>='A'&&c<='Z')||(c>='0'&&c<='9'))?c:'_');
    }
    for(unsigned serial=1;serial<1000000u;++serial){
        BYTE digits[6];unsigned k=0,v=serial;
        do{digits[k++]=(BYTE)('0'+v%10);v/=10;}while(v);
        memset(alias,' ',8);memcpy(alias+8,ext,3);
        unsigned base=len<7-k?len:7-k;
        memcpy(alias,stem,base);alias[base++]='~';
        while(k)alias[base++]=digits[--k];
        WORD candidate[16];NativeRecord match;
        int rc=native_short_text(alias,candidate,0);
        if(rc)return rc;
        rc=native_find(dir,candidate,&match);
        if(rc==FR_NO_FILE)return FR_OK;
        if(rc)return rc;
    }
    return FR_DENIED;
}
static int native_room(DWORD dir,unsigned count,DWORD *where)
{
    unsigned run=0;
    for(DWORD i=0;i<native_slots(dir);++i){
        BYTE record[32];int rc=native_slot(dir,i,record,0);
        if(rc==FR_NO_FILE || (!rc && !record[0])){
            if(count>native_slots(dir)-i+run)return FR_DENIED;
            *where=i-run;return FR_OK;
        }
        if(rc)return rc;
        if(record[0]!=229)run=0;
        else if(++run==count){*where=i+1-count;return FR_OK;}
    }
    return FR_DENIED;
}
static int native_remove_entry(const NativeRecord *record)
{
    /* Delete the short record first so stale long entries cannot expose
     * a file while the chain is being detached. */
    for(DWORD i=record->index;;--i){
        BYTE raw[32];int rc=native_slot(record->dir,i,raw,0);if(rc)return rc;
        raw[0]=229;
        if((rc=native_slot(record->dir,i,raw,1)))return rc;
        if(i==record->first)break;
    }
    return native_barrier();
}
static void native_init(BYTE *r,unsigned flags,DWORD first,DWORD bytes)
{
    memset(r,0,32);r[11]=(BYTE)flags;
    DWORD now=get_fattime();
    native_put(r+14,now,4);native_put(r+18,now>>16,2);native_put(r+22,now,4);
    native_put(r+26,first,2);native_put(r+28,bytes,4);
}
static int native_insert(const char *path,NativeRecord *record,const BYTE *original,
                         unsigned flags,DWORD start,DWORD bytes)
{
    DWORD parent=0,first=0;WORD u[260];
    int rc=native_lookup(path,record,u,&parent);
    if(!rc)return FR_EXIST;
    if(rc!=FR_NO_FILE)return rc;
    /* Take one extra byte for the case flags examined by native_short_text. */
    BYTE alias[13]={0};unsigned parts=0;
    if((rc=native_alias(parent,u,alias,&parts)))return rc;
    if((rc=native_room(parent,parts+1,&first)))return rc;
    if(original)memcpy(record->raw,original,32);
    else{
        if(flags&AM_DIR){
            if((rc=native_allocate(0,&start)))return rc;
            BYTE dot[32];native_init(dot,AM_DIR,start,0);
            memcpy(dot,".          ",11);
            if((rc=native_slot(start,0,dot,1)))return rc;
            dot[1]='.';native_put(dot+26,parent,2);
            if((rc=native_slot(start,1,dot,1)))return rc;
        }
        native_init(record->raw,flags,start,bytes);
    }
    record->raw[12]=0;memcpy(record->raw,alias,11);
    record->first=first;record->dir=parent;record->index=first+parts;
    unsigned length=0;while(u[length])++length;
    for(unsigned step=0;step<parts;++step){
        BYTE raw[32]={0};unsigned seq=parts-step;
        raw[0]=(BYTE)(seq|(step==0?64u:0u));raw[11]=15;raw[13]=native_sum(alias);
        for(unsigned j=0;j<13;++j){
            unsigned i=13u*(seq-1u)+j;
            native_put(raw+native_positions[j],i>length?65535u:u[i],2);
        }
        if((rc=native_slot(parent,first+step,raw,1)))return rc;
    }
    if((rc=native_slot(parent,record->index,record->raw,1)))return rc;
    return native_barrier();
}
static int native_info(const NativeRecord *r,NativeInfo *info)
{
    const BYTE *e=r->raw;
    *info=(NativeInfo){.fsize=native_get(e+28,4),.fattrib=e[11],
        .crtime10=e[13],.crtime=(WORD)native_get(e+14,2),.crdate=(WORD)native_get(e+16,2),
        .adate=(WORD)native_get(e+18,2),.ftime=(WORD)native_get(e+22,2),.fdate=(WORD)native_get(e+24,2)};
    return native_text(r->name,info->fname,sizeof info->fname);
}
static int native_resolve(const char *path,NativeRecord *r)
{
    WORD leaf[260];DWORD parent;
    return native_lookup(path,r,leaf,&parent);
}
static int fat12_stat(const char *path,NativeInfo *info)
{
    NativeRecord r;int rc=native_resolve(path,&r);return rc?rc:native_info(&r,info);
}
static int fat12_opendir(NativeDirectory *dir,const char *path)
{
    *dir=(NativeDirectory){.obj={&volume,0}};
    if(!strcmp(path,"0:/")||!strcmp(path,"/")||!strcmp(path,"0:"))return FR_OK;
    NativeRecord r;int rc=native_resolve(path,&r);if(rc)return rc;
    if(!(r.raw[11]&AM_DIR))return FR_NO_PATH;
    dir->obj.sclust=native_get(r.raw+26,2);
    return native_valid(dir->obj.sclust)?FR_OK:FR_INT_ERR;
}
static int fat12_readdir(NativeDirectory *dir,NativeInfo *info)
{
    NativeRecord r;DWORD position=dir->index;
    int rc=native_scan(dir->obj.sclust,&position,&r);
    if(rc==FR_NO_FILE){info->fname[0]=0;return FR_OK;}
    if(rc)return rc;
    rc=native_info(&r,info);
    if(!rc)dir->index=position;
    return rc;
}
static int fat12_closedir(NativeDirectory *dir){dir->obj.fs=NULL;return FR_OK;}
static int fat12_mkdir(const char *path)
{
    NativeRecord r;return native_insert(path,&r,NULL,AM_DIR,0,0);
}
static int fat12_unlink(const char *path)
{
    NativeRecord r;int rc=native_resolve(path,&r);if(rc)return rc;
    if(r.raw[11]&AM_RDO)return FR_DENIED;
    DWORD c=native_get(r.raw+26,2);
    if(r.raw[11]&AM_DIR){
        if(!native_valid(c))return FR_INT_ERR;
        NativeRecord child;DWORD pos=0;
        rc=native_scan(c,&pos,&child);
        if(rc!=FR_NO_FILE)return rc?rc:FR_DENIED;
    }
    if((rc=native_remove_entry(&r)))return rc;
    if(c && (rc=native_release(c)))return rc;
    return native_barrier();
}
static int fat12_rename(const char *from,const char *to)
{
    NativeRecord src,dst;int rc=native_resolve(from,&src);if(rc)return rc;
    rc=native_insert(to,&dst,src.raw,0,0,0);
    if(rc==FR_EXIST && dst.dir==src.dir && dst.index==src.index)return FR_OK;
    if(rc)return rc;
    if((src.raw[11]&AM_DIR) && src.dir!=dst.dir){
        BYTE raw[32];DWORD c=native_get(src.raw+26,2);
        if(!native_valid(c))return FR_INT_ERR;
        if((rc=native_slot(c,1,raw,0)))return rc;
        if(raw[0]!='.'||raw[1]!='.'||!(raw[11]&AM_DIR))return FR_INT_ERR;
        native_put(raw+26,dst.dir,2);
        if((rc=native_slot(c,1,raw,1)))return rc;
    }
    return native_remove_entry(&src);
}
static int fat12_ifs_link_orphan(const char *path,DWORD start,DWORD bytes)
{
    if(!native_valid(start))return FR_INT_ERR;
    NativeRecord r;return native_insert(path,&r,NULL,AM_ARC,start,bytes);
}

static int native_file_commit(NativeFile *f)
{
    BYTE r[32];
    int rc=native_slot(f->parent,f->index,r,0);
    if(rc)return rc;
    if(!r[0] || r[0]==229 || (r[11]&24))return FR_INT_ERR;
    native_put(r+26,f->obj.sclust,2);
    native_put(r+28,f->size,4);
    native_put(r+22,get_fattime(),4);
    r[11]|=AM_ARC;
    return native_slot(f->parent,f->index,r,1);
}
static int fat12_sync(NativeFile *f){return (f->mode&FA_WRITE)?native_barrier():FR_OK;}
static int fat12_close(NativeFile *f)
{
    int rc=fat12_sync(f);
    f->obj.fs=NULL;
    return rc;
}
static int fat12_truncate(NativeFile *f)
{
    if(!(f->mode&FA_WRITE))return FR_DENIED;
    if(f->position>=f->size)return FR_OK;
    DWORD drop=f->obj.sclust,last=0;
    int rc;
    if(f->position){
        rc=native_at(drop,(f->position-1u)/native_unit(),0,&last);
        if(rc)return rc;
        if((rc=native_next(last,&drop)))return rc;
    }else f->obj.sclust=0;
    /* Shorten the live record before returning any formerly reachable
     * cluster to the allocator. Interrupted truncation can leak space,
     * but a live extent must never point into another file's allocation. */
    f->size=f->position;f->cache_cluster=0;
    if((rc=native_file_commit(f)) || (rc=native_barrier()))return rc;
    if(drop && last && (rc=native_point(last,0xfff)))return rc;
    if(drop && (rc=native_release(drop)))return rc;
    return native_barrier();
}
static int fat12_open(NativeFile *f,const char *path,unsigned mode)
{
    NativeRecord r;
    int rc=native_resolve(path,&r);
    if(rc==FR_NO_FILE && (mode&(FA_CREATE_NEW|FA_CREATE_ALWAYS|FA_OPEN_ALWAYS)))
        rc=native_insert(path,&r,NULL,AM_ARC,0,0);
    else if(!rc && (mode&FA_CREATE_NEW))return FR_EXIST;
    if(rc)return rc;
    if(r.raw[11]&AM_DIR)return FR_NO_FILE;
    if((mode&FA_WRITE)&&(r.raw[11]&AM_RDO))return FR_DENIED;
    *f=(NativeFile){.obj={&volume,native_get(r.raw+26,2)},.size=native_get(r.raw+28,4),
             .mode=mode,.parent=r.dir,.index=r.index};
    if((f->size && !native_valid(f->obj.sclust)) ||
       (uint64_t)f->size>(uint64_t)(volume.n_fatent-2u)*native_unit())return FR_INT_ERR;
    return mode&FA_CREATE_ALWAYS?fat12_truncate(f):FR_OK;
}
static int fat12_expand(NativeFile *f,DWORD length,int unused)
{
    (void)unused;
    if(!(f->mode&FA_WRITE)||f->size)return FR_DENIED;
    /* Choose a contiguous free run without reserving it. The operation
     * gate excludes competing allocation until the actual write starts. */
    unsigned required=length/native_unit()+(length%native_unit()!=0),run=0;
    for(DWORD i=2;i<volume.n_fatent;++i){
        DWORD link=0;int rc=native_link(i,&link,0);
        if(rc)return rc;
        if(link)run=0;
        else if(++run==required){volume.last_clst=i-run;return FR_OK;}
    }
    return FR_DENIED;
}
static int native_file_cluster(NativeFile *f,DWORD index,int grow,DWORD *physical)
{
    if(index>=volume.n_fatent-2u)return grow?FR_DENIED:FR_INT_ERR;
    if(!f->obj.sclust){
        if(!grow || f->size)return FR_INT_ERR;
        int rc=native_allocate(0,&f->obj.sclust);if(rc)return rc;
    }
    if(!f->cache_cluster || index<f->cache_index){
        f->cache_index=0;f->cache_cluster=f->obj.sclust;
    }
    if(!native_valid(f->cache_cluster))return FR_INT_ERR;
    while(f->cache_index<index){
        DWORD next=0;
        int rc=native_next(f->cache_cluster,&next);
        if(rc)return rc;
        if(!next){
            if(!grow || (uint64_t)(f->cache_index+1u)*native_unit()<f->size)return FR_INT_ERR;
            if((rc=native_allocate(f->cache_cluster,&next)))return rc;
        }
        f->cache_cluster=next;++f->cache_index;
    }
    *physical=f->cache_cluster;
    return FR_OK;
}
static int native_transfer(NativeFile *f,BYTE *dst,const BYTE *src,UINT request,UINT *done,int write)
{
    *done=0;
    if(!(f->mode&(write?FA_WRITE:FA_READ)))return FR_DENIED;
    if(!write && request>f->size-f->position)request=f->size-f->position;
    if(request>UINT32_MAX-f->position)return FR_INVALID_PARAMETER;
    const unsigned b=device.sector_bytes,unit=native_unit();
    BYTE scratch[4096];
    while(*done<request){
        DWORD c;
        int rc=native_file_cluster(f,f->position/unit,write,&c);
        if(rc==FR_DENIED && write)break;
        if(rc)return rc;
        unsigned offset=f->position%unit;
        DWORD lba=native_base(c)+offset/b;
        unsigned n=request-*done;
        if(n>unit-offset)n=unit-offset;
        if(!(offset%b) && n>=b && (src || dst)){
            n-=n%b;
            if(write?disk_write(0,src+*done,lba,n/b):disk_read(0,dst+*done,lba,n/b))
                return FR_IO;
        }else{
            unsigned within=offset%b;
            if(n>b-within)n=b-within;
            if((!write || within || n<b) && disk_read(0,scratch,lba,1))return FR_IO;
            if(write){
                if(src)memcpy(scratch+within,src+*done,n);
                else memset(scratch+within,0,n);
                if(disk_write(0,scratch,lba,1))return FR_IO;
            }else memcpy(dst+*done,scratch+within,n);
        }
        *done+=n;f->position+=n;
        if(f->position>f->size)f->size=f->position;
    }
    if(write && *done)return native_file_commit(f);
    return FR_OK;
}
static int fat12_lseek(NativeFile *f,DWORD pos)
{
    if(pos<=f->size){f->position=pos;return FR_OK;}
    if(!(f->mode&FA_WRITE))return FR_DENIED;
    f->position=f->size;
    UINT done;
    return native_transfer(f,NULL,NULL,pos-f->size,&done,1);
}
static int fat12_read(NativeFile *f,void *dst,UINT n,UINT *done)
{return native_transfer(f,dst,NULL,n,done,0);}
static int fat12_write(NativeFile *f,const void *src,UINT n,UINT *done)
{return native_transfer(f,NULL,src,n,done,1);}
static int fat12_ifs_setmeta(const char *path,const NativeInfo *info,BYTE mask)
{
    NativeRecord r;int rc=native_resolve(path,&r);if(rc)return rc;
    BYTE *e=r.raw;
    if(mask&1){
        e[13]=info->crtime10;native_put(e+14,info->crtime,2);native_put(e+16,info->crdate,2);
    }
    if(mask&2){native_put(e+22,info->ftime,2);native_put(e+24,info->fdate,2);}
    if(mask&4)native_put(e+18,info->adate,2);
    if(mask&8)e[11]=(BYTE)((e[11]&AM_DIR)|(info->fattrib&(AM_RDO|AM_SYS|AM_HID|AM_ARC)));
    rc=native_slot(r.dir,r.index,e,1);
    return rc?rc:native_barrier();
}
static int fat12_chmod(const char *path,BYTE attrs,BYTE mask)
{
    NativeInfo info;
    int rc=fat12_stat(path,&info);if(rc)return rc;
    info.fattrib=(BYTE)((info.fattrib&~mask)|(attrs&mask));
    return fat12_ifs_setmeta(path,&info,8);
}
static int fat12_utime(const char *path,const NativeInfo *info){return fat12_ifs_setmeta(path,info,2);}
static int fat12_ifs_utime(const char *path,const NativeInfo *info,BYTE mask)
{return fat12_ifs_setmeta(path,info,mask);}

static int native_label(const char *label,BYTE out[11])
{
    memset(out,' ',11);
    if(!label || !*label)return FR_OK;
    WORD u[260];unsigned n=0,pos=0;
    if(native_component(label,strlen(label),u,&n))return FR_INVALID_NAME;
    for(unsigned i=0;i<n;++i)
        if((u[i]<128 && strchr("+.,;=[]",u[i])) ||
           !native_oem(u[i],out,11,&pos))return FR_INVALID_NAME;
    if(out[0]==229)out[0]=5;
    return FR_OK;
}
static int fat12_ifs_validate_label(const char *label)
{
    BYTE out[11];return native_label(label,out);
}
static int native_label_record(DWORD *where,BYTE raw[32])
{
    *where=UINT32_MAX;
    for(DWORD index=0;index<volume.n_rootdir;++index){
        int rc=native_slot(0,index,raw,0);
        if(rc)return rc;
        if(raw[0]==229 || !raw[0]){
            if(*where==UINT32_MAX)*where=index;
            if(!raw[0])break;
        }else if((raw[11]&0x3fu)==8){
            *where=index;return FR_OK;
        }
    }
    return FR_NO_FILE;
}
static int fat12_getlabel(const char *drive,char *label,void *unused)
{
    (void)drive;(void)unused;
    DWORD index;BYTE raw[32];WORD u[16];
    int rc=native_label_record(&index,raw);
    label[0]=0;
    if(rc==FR_NO_FILE)return FR_OK;
    if(rc || (rc=native_short_text(raw,u,1)))return rc;
    return native_text(u,label,64);
}
static int fat12_setlabel(const char *label)
{
    BYTE name[11],raw[32],boot[4096];DWORD index;
    int rc=native_label(label,name);if(rc)return rc;
    rc=native_label_record(&index,raw);
    if(rc && rc!=FR_NO_FILE)return rc;
    if(rc && !*label)return FR_OK;
    if(index==UINT32_MAX)return FR_DENIED;
    if(*label){
        native_init(raw,8,0,0);
        memcpy(raw,name,11);
    }else raw[0]=229;
    if((rc=native_slot(0,index,raw,1)))return rc;
    /* Keep the optional extended BPB and the root entry consistent.
     * Original DOS disks have no such field. Do not synthesise it. */
    if(disk_read(0,boot,0,1))return FR_IO;
    if(boot[38]==41 && native_get(boot+11,2)==device.sector_bytes &&
       boot[510]==85 && boot[511]==170){
        if(*label)memcpy(boot+43,name,11);
        else memcpy(boot+43,"NO NAME    ",11);
        if(disk_write(0,boot,0,1))return FR_IO;
    }
    return native_barrier();
}

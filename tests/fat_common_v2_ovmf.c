/* SPDX-License-Identifier: GPL-3.0-or-later
 * Actual OVMF test of the Common V2 ELF, not an EFI filesystem driver.
 * BOOT's production loader authenticates and page-protects the exact ELF.
 */
#include <efi.h>
#include <efilib.h>
#include "common_v2_module.h"
#include "common_v2_uefi_memory.h"
#include "common_v2_trust.h"
#include <infiltratr/filesystem_deleted_v2.h>
#include "expected_digest.h"
#if FAT_WIDTH == 12
#define FORMAT "fat12"
#define BYTES (1440u*1024u)
#else
#define FORMAT "fat16"
#define BYTES (16u*1024u*1024u)
#endif
static void byte(unsigned char c){__asm__ volatile("outb %0,%1"::"a"(c),"Nd"((unsigned short)0xe9));}
static void logstr(const char *s){while(*s)byte((unsigned char)*s++);}
static void stop(unsigned code){__asm__ volatile("outl %0,%1"::"a"(code),"Nd"((unsigned short)0xf4));for(;;)__asm__ volatile("hlt");}
static void fail(unsigned line){
    char b[12];unsigned n=0;logstr("FAT-UEFI-FAIL line ");
    do{b[n++]=(char)('0'+line%10u);line/=10u;}while(line);
    while(n){byte((unsigned char)b[--n]);}
    byte('\n');stop(0x11);
}
#define TEST(x) do{if(!(x))fail(__LINE__);}while(0)
#define OK(x) TEST((x)==IFS_FS_OK)
static int auth(void *ctx,const void *p,size_t n){
    uint8_t digest[32];(void)ctx;boot_v2_sha256(p,n,digest);return CompareMem(digest,expected_digest,32)?-1:0;
}
static void *alloc(void *ctx,size_t n){(void)ctx;return AllocatePool(n);}
static void release(void *ctx,void *p){(void)ctx;if(p)FreePool(p);}
typedef struct {EFI_BLOCK_IO *io;UINT32 id;} Medium;
static int transfer(Medium *m,uint64_t at,void *buf,uint32_t n,int write){
    if(!n || at%512u || n%512u || at>BYTES || n>BYTES-at || n>65536u || m->io->Media->MediaId!=m->id)return -1;
    UINTN pages=(n+4095u)/4096u;EFI_PHYSICAL_ADDRESS p=0;
    EFI_STATUS s=uefi_call_wrapper(BS->AllocatePages,4,AllocateAnyPages,EfiLoaderData,pages,&p);
    if(EFI_ERROR(s))return -1;
    void *bounce=(void *)(uintptr_t)p;
    if(write){CopyMem(bounce,buf,n);s=uefi_call_wrapper(m->io->WriteBlocks,5,m->io,m->id,at/512u,n,bounce);}
    else{s=uefi_call_wrapper(m->io->ReadBlocks,5,m->io,m->id,at/512u,n,bounce);if(!EFI_ERROR(s))CopyMem(buf,bounce,n);}
    EFI_STATUS freed=uefi_call_wrapper(BS->FreePages,2,p,pages);
    return EFI_ERROR(s)||EFI_ERROR(freed)?-1:0;
}
static int rd(void *ctx,uint64_t at,void *buf,uint32_t n){return transfer(ctx,at,buf,n,0);}
static int wr(void *ctx,uint64_t at,const void *buf,uint32_t n){return transfer(ctx,at,(void *)buf,n,1);}
static int flush(void *ctx){Medium *m=ctx;return EFI_ERROR(uefi_call_wrapper(m->io->FlushBlocks,1,m->io))?-1:0;}
static IfsFsHostRuntimeV2 host(Medium *m){
    IfsFsHostRuntimeV2 h={0};h.abi_version=IFS_FS_HOST_ABI_V2;h.structure_bytes=sizeof h;
    h.capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE;h.volume_bytes=BYTES;
    h.logical_sector_bytes=h.physical_sector_bytes=512;h.maximum_transfer_bytes=65536;
    h.context=m;h.read_at=rd;h.write_at=wr;h.flush=flush;h.allocate=alloc;h.release=release;
    TEST(ifs_fs_host_v2_valid(&h));return h;
}
static void *load_elf(EFI_HANDLE image,UINTN *bytes){
    EFI_LOADED_IMAGE *li=NULL;TEST(!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol,3,image,&LoadedImageProtocol,(void **)&li)));
    TEST(li && li->DeviceHandle);
    EFI_FILE_PROTOCOL *root=LibOpenRoot(li->DeviceHandle),*file=NULL;TEST(root);
    TEST(!EFI_ERROR(uefi_call_wrapper(root->Open,5,root,&file,L"\\provider.so",EFI_FILE_MODE_READ,0)));
    EFI_FILE_INFO *info=LibFileInfo(file);TEST(info && info->FileSize && info->FileSize<16u*1024u*1024u);
    *bytes=(UINTN)info->FileSize;FreePool(info);void *p=AllocatePool(*bytes);TEST(p);
    UINTN got=*bytes;TEST(!EFI_ERROR(uefi_call_wrapper(file->Read,3,file,&got,p)) && got==*bytes);
    TEST(!EFI_ERROR(uefi_call_wrapper(file->Close,1,file)));TEST(!EFI_ERROR(uefi_call_wrapper(root->Close,1,root)));return p;
}
static void number(uint64_t value){
    char b[24];unsigned n=0;do{b[n++]=(char)('0'+value%10u);value/=10u;}while(value);
    while(n){byte((unsigned char)b[--n]);}byte(' ');
}
static void find_media(Medium disks[2]){
    /* The boot manager may only connect the boot ESP controller. Connect
     * all disposable VM controllers before enumerating Block I/O. */
    for(unsigned pass=0;pass<2;++pass){
        EFI_HANDLE *all=NULL;UINTN total=0;
        TEST(!EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer,5,AllHandles,NULL,NULL,&total,&all)));
        for(UINTN k=0;k<total;++k)(void)uefi_call_wrapper(BS->ConnectController,4,all[k],NULL,NULL,TRUE);
        FreePool(all);
    }
    EFI_HANDLE *list=NULL;UINTN count=0;unsigned found=0;
    TEST(!EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer,5,ByProtocol,&BlockIoProtocol,NULL,&count,&list)));
    for(UINTN k=0;k<count;++k){
        EFI_BLOCK_IO *io=NULL;
        if(EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol,3,list[k],&BlockIoProtocol,(void **)&io)))continue;
        if(io && io->Media){logstr("block bytes/logical/ro/alignment/present: ");number((io->Media->LastBlock+1u)*io->Media->BlockSize);number(io->Media->LogicalPartition);number(io->Media->ReadOnly);number(io->Media->IoAlign);number(io->Media->MediaPresent);byte('\n');}
        if(!io || !io->Media || !io->Media->MediaPresent || io->Media->LogicalPartition || io->Media->ReadOnly ||
            io->Media->BlockSize!=512 || io->Media->IoAlign>4096 || io->Media->LastBlock+1u!=BYTES/512u)continue;
        TEST(found<2);disks[found++]=(Medium){io,io->Media->MediaId};
    }
    FreePool(list);TEST(found==2);
}
EFI_STATUS efi_main(EFI_HANDLE image,EFI_SYSTEM_TABLE *system){
    InitializeLib(image,system);logstr("FAT-UEFI-START\n");
    UINTN bytes=0;void *elf=load_elf(image,&bytes);BootV2UefiMemory memory={0};
    TEST(BootV2UefiMemoryInit(&memory,NULL,auth)==EFI_SUCCESS);
    BootV2ElfImage mapped={0};BootV2ModuleView module={0};
    TEST(!boot_v2_elf_load(&memory.host,elf,bytes,&mapped));FreePool(elf);
    OK(boot_v2_module_inspect(&mapped,FORMAT,&module));
    const IfsFsCoreOpsV2 *fs=boot_v2_module_readable_core(&module);
    const IfsFsVolumeOpsV2 *vol=(const void *)module.groups[IFS_FS_GROUP_VOLUME];
    const IfsFsHandlesV2 *handles=(const void *)module.groups[IFS_FS_GROUP_HANDLES];
    const IfsFsDeletedRecoveryOpsV2 *du=ifs_fs_deleted_recovery_v2(module.api);
    TEST(fs && vol && handles && du);
    TEST(boot_v2_elf_contains(&mapped,(uintptr_t)du->next,1,BOOT_V2_ELF_R|BOOT_V2_ELF_X,BOOT_V2_ELF_W));
    TEST(boot_v2_elf_contains(&mapped,(uintptr_t)du->restore,1,BOOT_V2_ELF_R|BOOT_V2_ELF_X,BOOT_V2_ELF_W));
    Medium disks[2];find_media(disks);IfsFsHostRuntimeV2 h[2]={host(&disks[0]),host(&disks[1])};
    IfsFsVolumeInfoV2 info[2]={{.structure_bytes=sizeof(IfsFsVolumeInfoV2)},{.structure_bytes=sizeof(IfsFsVolumeInfoV2)}};
    void *v[2]={0},*file[2]={0};uint32_t variant,n;char proof[2],data[4];
    for(unsigned k=0;k<2;++k){
        OK(fs->probe(&h[k],&variant));TEST(variant==FAT_WIDTH);
        OK(fs->mount(&h[k],&v[k],&info[k]));OK(fs->read(v[k],"/PROOF.TXT",0,&proof[k],1));TEST(proof[k]=='A'||proof[k]=='B');
        OK(handles->open(v[k],"/NATIVE.BIN",IFS_FS_OPEN_READ|IFS_FS_OPEN_WRITE|IFS_FS_OPEN_CREATE|IFS_FS_OPEN_EXCLUSIVE,&file[k]));
    }
    TEST(proof[0]!=proof[1] && v[0]!=v[1] && file[0]!=file[1]);
    for(unsigned k=0;k<2;++k){char value[4]={proof[k],proof[k],proof[k],proof[k]};OK(handles->pwrite(v[k],file[k],0,value,4,&n));TEST(n==4);}
    for(unsigned k=0;k<2;++k){
        OK(handles->pread(v[k],file[k],0,data,4,&n));TEST(n==4);
        for(unsigned j=0;j<4;++j)TEST(data[j]==proof[k]);
        TEST(handles->pread(v[k],file[1u-k],0,data,4,&n)==IFS_FS_INVALID);
        OK(handles->close(v[k],file[k]));OK(fs->remove(v[k],"/NATIVE.BIN"));
        IfsFsDeletedEntryV2 e={.structure_bytes=sizeof e};OK(du->next(v[k],"/",0,&e));TEST(e.size_bytes==4 && (e.flags&IFS_FS_DELETED_CONTIGUOUS_POSSIBLE));
        uint64_t restored=0;OK(du->restore(v[k],"/",e.cookie,e.fingerprint,"RESTORE.BIN",IFS_FS_DELETED_ASSUME_CONTIGUOUS,&restored));TEST(restored==4);
        OK(fs->read(v[k],"/RESTORE.BIN",0,data,4));for(unsigned j=0;j<4;++j)TEST(data[j]==proof[k]);
        uint64_t errors=99;OK(vol->check(v[k],0,&errors));TEST(!errors);OK(fs->unmount(v[k]));TEST(!flush(&disks[k]));
    }
    boot_v2_elf_unload(&memory.host,&mapped);TEST(!memory.memory.allocated && !memory.memory.quarantined);
    logstr("FAT-UEFI-COMMON-V2-PASS\n");stop(0x10);return EFI_SUCCESS;
}

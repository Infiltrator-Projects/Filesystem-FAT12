/* Infiltrator FAT12. Private types for the shared object only. */
#ifndef INFILTRATOR_FAT12_NATIVE_H
#define INFILTRATOR_FAT12_NATIVE_H
#include <stdint.h>
#include <stddef.h>
typedef uint8_t BYTE;
typedef uint16_t WORD, NativeChar;
typedef uint32_t DWORD, UINT, NativeLength, NativeSector;
typedef int NativeDriveStatus, NativeTransferResult, NativeStatus;
enum { RES_OK, RES_ERROR, RES_PARERR, STA_NOINIT, CTRL_SYNC, GET_SECTOR_COUNT, GET_SECTOR_SIZE, GET_BLOCK_SIZE };
enum { FR_OK, FR_IO, FR_NO_FILE, FR_NO_PATH, FR_EXIST, FR_INVALID_NAME, FR_INVALID_PARAMETER,
       FR_DENIED, FR_WRITE_PROTECTED, FR_NOT_ENOUGH_CORE, FR_LOCKED, FR_TOO_MANY_OPEN_FILES, FR_INT_ERR };
enum { FA_OPEN_EXISTING=0, FA_READ=1, FA_WRITE=2, FA_CREATE_NEW=4, FA_CREATE_ALWAYS=8, FA_OPEN_ALWAYS=16 };
enum { AM_RDO=1, AM_HID=2, AM_SYS=4, AM_DIR=16, AM_ARC=32, FM_FAT=1, FM_SFD=2, FS_FAT12=12 };
typedef struct { unsigned kind, copies, alignment, roots, au_size; } NativeFormat;
typedef struct {
    DWORD volbase,fatbase,dirbase,database,n_fatent,fsize,n_fats,n_rootdir,csize;
    DWORD last_clst,free_clst,fsi_flag,fs_type;
} NativeVolume;
typedef struct { NativeVolume *fs; DWORD sclust; } NativeObject;
typedef struct {
    NativeObject obj;
    DWORD size, position, parent, index, cache_index, cache_cluster;
    DWORD *cltbl;
    unsigned mode;
} NativeFile;
typedef struct { NativeObject obj; DWORD index; } NativeDirectory;
typedef struct {
    char fname[768];
    DWORD fsize;
    WORD crdate, crtime, fdate, ftime, adate;
    BYTE fattrib, crtime10;
} NativeInfo;
#define fat12_size(p) ((p)->size)
#define fat12_tell(p) ((p)->position)
#endif

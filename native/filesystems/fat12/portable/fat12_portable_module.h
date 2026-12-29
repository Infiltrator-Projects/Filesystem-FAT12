/* SPDX-License-Identifier: GPL-3.0-or-later
 * Private, non-versioned FAT12 engine-to-Boot I/O bridge.
 * No historical public filesystem tables; Common is the sole FS ABI.
 */
#ifndef IFS_FAT12_MODULE_H
#define IFS_FAT12_MODULE_H
#include <stdint.h>
typedef struct {
    void *user;
    uint64_t partition_bytes;
    uint32_t sector_bytes;
    int (*read_at)(void *,uint64_t,void *,uint32_t);
    int (*write_at)(void *,uint64_t,const void *,uint32_t);
    int (*flush)(void *);
    uint32_t (*fat_timestamp)(void *);
} IfsFat12Io;
typedef struct {
    char name[768];
    uint32_t bytes;
    uint8_t attributes;
} IfsFat12Entry;
#endif

# SPDX-License-Identifier: GPL-2.0
#
# Makefile for the Linux fat filesystem support.
#

obj-$(CONFIG_FAT_FS) += fat.o
obj-$(CONFIG_VFAT_FS) += vfat.o
obj-$(CONFIG_MSDOS_FS) += msdos.o

fat-y := fat12_linux_cache.o fat12_linux_dir.o fat12_linux_fatent.o fat12_linux_file.o fat12_linux_inode.o fat12_linux_misc.o fat12_linux_nfs.o
vfat-y := fat12_linux_namei_vfat.o
msdos-y := fat12_linux_namei_msdos.o



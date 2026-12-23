#ifndef FV_FS_PROCFS_PROCFS_H
#define FV_FS_PROCFS_PROCFS_H

#include "kernel/fs.h"
#include "kernel/types.h"
#include "kernel/arch/mm.h"

#define PROCFS_DEV 0x0b11
#define PROCFS_MAGIC 0x20202020
#define PROCFS_ROOT_INO 1




#define PROCFS_KIND_DIR     0
#define PROCFS_KIND_VERSION 1
#define PROCFS_KIND_UPTIME  2

#define PROCFS_VERSION_STR "FrostVistaOS version 0.1 (procfs)\n"

struct procfs_inode {
	uint16 type;
	uint16 nlinks;
	uint32 ino;
	uint64 size;
	int kind;
	struct procfs_dir_entry *dir;
};

struct procfs_dir_entry {
	struct procfs_inode *inode; /* inode address */
	char name[DIRSIZ];
	uint8 type;

	// Left-child, right-sibling representation
	struct procfs_dir_entry *next;
	struct procfs_dir_entry *child;
};

// mount.c
struct procfs_dir_entry *procfs_get_root_dir_entry();
struct super_block *procfs_get_root_sb();
struct vfs_inode *procfs_root();

// inode.c
struct vfs_inode *procfs_vfs_lookup(struct vfs_inode *dir, char *name,
				   uint32 *offset);
struct vfs_inode *procfs_fill_vfs_inode(uint32 ino, struct procfs_inode *inode,
				       uint8 file_type);
void procfs_destroy_inode(struct vfs_inode *inode);
int procfs_vfs_readdir(struct file *f, struct vfs_dirent *dirent);
int procfs_vfs_read(struct file *f, uint8 *buffer, uint32 size);
int procfs_vfs_stat(struct vfs_inode *node, struct stat *st);

struct vfs_inode_ops *procfs_get_vfs_inode_ops();
struct vfs_file_ops *procfs_get_vfs_file_ops();
struct vfs_superblock_ops *procfs_get_vfs_superblock_ops();


#endif

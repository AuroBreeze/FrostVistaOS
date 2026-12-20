#ifndef FV_FS_PROCFS_PROCFS_H
#define FV_FS_PROCFS_PROCFS_H

#include "kernel/fs.h"
#include "kernel/types.h"
#include "kernel/arch/mm.h"

#define PROCFS_DEV 0x0b11
#define PROCFS_MAGIC 0x20202020
#define PROCFS_ROOT_INO 1

#define BLOCKS 12
#define BLOCK_SIZE PGSIZE

#define PROCFS_NDIRECT 10
#define PROCFS_NINDIRECT (PGSIZE / sizeof(uint64)) /* 512 */
#define PROCFS_NDINDIRECT (PROCFS_NINDIRECT * PROCFS_NINDIRECT)
#define PROCFS_MAXFILE (PROCFS_NDIRECT + PROCFS_NINDIRECT + PROCFS_NDINDIRECT)

#define PROCFS_SIGNDIRECT_INDEX PROCFS_NDIRECT	// 11
#define PROCFS_DINDIRECT_INDEX PROCFS_NDIRECT + 1 // 12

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
	// record the page address where the data is stored
	// 10 direct data block addresses, 1 single-indirect root, and 1
	// double-indirect root.
	uint64 blocks[BLOCKS];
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
int procfs_vfs_create(struct vfs_inode *dir, char *name, int type);
void procfs_destroy_inode(struct vfs_inode *inode);
int procfs_vfs_readdir(struct file *f, struct vfs_dirent *dirent);
int procfs_vfs_mkdir(struct vfs_inode *dir, char *name, int mode);
int procfs_vfs_read(struct file *f, uint8 *buffer, uint32 size);
int procfs_vfs_write(struct file *f, uint8 *buffer, uint32 size);
int procfs_vfs_stat(struct vfs_inode *node, struct stat *st);
int procfs_vfs_truncate(struct vfs_inode *node, uint64 size);
int procfs_vfs_unlink(struct vfs_inode *dir, char *name);

struct vfs_inode_ops *procfs_get_vfs_inode_ops();
struct vfs_file_ops *procfs_get_vfs_file_ops();
struct vfs_superblock_ops *procfs_get_vfs_superblock_ops();

// inode.c: explicit inode number allocator (root = PROCFS_ROOT_INO).
extern uint32 procfs_next_ino;

#endif

#ifndef FV_FS_PROCFS_PROCFS_H
#define FV_FS_PROCFS_PROCFS_H

#include "kernel/fs.h"
#include "kernel/types.h"

/* Must be unique: the icache keys inodes by (dev, ino). */
#define PROCFS_DEV 0x0b12
#define PROCFS_MAGIC 0x50524f43 /* "PROC" */

#define PROCFS_VERSION_STR "FrostVistaOS version 0.1 (procfs)\n"

/* Upper bound used as the VFS size of /proc/uptime (content is dynamic). */
#define PROCFS_UPTIME_MAX 64

struct vfs_inode *procfs_register(char *name, short type,
				  struct vfs_file_ops *f_ops);
struct vfs_inode *procfs_root(void);
void procfs_init(void);

extern struct vfs_file_ops procfs_version_ops;
extern struct vfs_file_ops procfs_uptime_ops;

#endif

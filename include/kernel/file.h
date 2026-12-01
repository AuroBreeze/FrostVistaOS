#ifndef FV_KERNEL_FILE_H
#define FV_KERNEL_FILE_H

#include "kernel/fs.h"

struct open_path {
	struct vfs_inode *start;
	char path[PATH_MAX];
};

int inode_stat_to_user(struct vfs_inode *node, uint64 user_st_addr);

#endif

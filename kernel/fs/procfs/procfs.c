#include "kernel/defs.h"
#include "kernel/string.h"
#include "kernel/fs.h"
#include "kernel/stat.h"
#include "procfs.h"

#define LOG_MODULE "PROCFS"
#define PROCFS_MAX_NODES 8

static struct vfs_inode proc_root;
static struct vfs_inode_ops procfs_ops;

static struct vfs_inode proc_nodes[PROCFS_MAX_NODES];
static int proc_node_count;

static void procfs_destroy_inode(struct vfs_inode *node)
{
	(void) node;
}

static struct vfs_superblock_ops procfs_sb_ops = {
    .destroy_inode = procfs_destroy_inode,
};

static struct super_block procfs_sb = {
    .dev = PROCFS_DEV,
    .magic = PROCFS_MAGIC,
    .ops = &procfs_sb_ops,
};

struct vfs_inode *procfs_register(char *name, short type,
				  struct vfs_file_ops *f_ops)
{
	if (name == 0 || proc_node_count >= PROCFS_MAX_NODES)
		return 0;

	for (int i = 0; i < proc_node_count; i++) {
		if (strcmp(proc_nodes[i].name, name) == 0)
			return &proc_nodes[i];
	}

	struct vfs_inode *node = &proc_nodes[proc_node_count++];
	memset(node, 0, sizeof(*node));
	strncpy(node->name, name, sizeof(node->name));
	node->name[sizeof(node->name) - 1] = '\0';
	node->count = 1;
	node->nlinks = 1;
	node->type = type;
	node->sb = &procfs_sb;
	node->ops = &procfs_ops;
	node->default_f_ops = f_ops;
	initsleeplock(&node->lock, "procfs node");
	return node;
}

static struct vfs_inode *procfs_lookup(struct vfs_inode *dir, char *name,
				       uint32 *offset)
{
	if (offset != 0)
		*offset = 0;

	if (dir == &proc_root) {
		for (int i = 0; i < proc_node_count; i++) {
			if (strcmp(proc_nodes[i].name, name) == 0)
				return &proc_nodes[i];
		}
	}

	return 0;
}

static int procfs_stat(struct vfs_inode *node, struct stat *st)
{
	if (node == 0 || st == 0)
		return -1;

	st->addr = 0;
	st->type = node->type == VFS_DIR ? T_DIR : T_FILE;
	st->nlink = node->nlinks;
	st->size = node->size;
	return 0;
}

static struct vfs_inode_ops procfs_ops = {
    .lookup = procfs_lookup,
    .stat = procfs_stat,
};

static int procfs_readdir(struct file *f, struct vfs_dirent *dirent)
{
	if (f == 0 || f->node == 0 || dirent == 0)
		return -1;

	uint64 idx = f->offset;

	/* 0 -> ".", 1 -> "..", then the registered children. */
	if (idx < 2) {
		dirent->ino = 0;
		dirent->type = VFS_DIR;
		if (idx == 0) {
			dirent->name[0] = '.';
			dirent->name[1] = '\0';
		} else {
			dirent->name[0] = '.';
			dirent->name[1] = '.';
			dirent->name[2] = '\0';
		}
		f->offset = idx + 1;
		return 1;
	}

	uint64 i = idx - 2;
	if (i >= (uint64) proc_node_count)
		return 0;

	dirent->ino = i + 1;
	dirent->type = proc_nodes[i].type;
	strncpy(dirent->name, proc_nodes[i].name, sizeof(dirent->name) - 1);
	dirent->name[sizeof(dirent->name) - 1] = '\0';
	f->offset = idx + 1;
	return 1;
}

static struct vfs_file_ops procfs_dir_ops = {
    .readdir = procfs_readdir,
};

void procfs_init(void)
{
	proc_node_count = 0;
	memset(proc_nodes, 0, sizeof(proc_nodes));

	memset(&proc_root, 0, sizeof(proc_root));
	strcpy(proc_root.name, "proc");
	proc_root.count = 1;
	proc_root.nlinks = 1;
	proc_root.type = VFS_DIR;
	proc_root.sb = &procfs_sb;
	proc_root.ops = &procfs_ops;
	proc_root.default_f_ops = &procfs_dir_ops;
	initsleeplock(&proc_root.lock, "procfs dir");

	struct vfs_inode *node =
	    procfs_register("version", VFS_FILE, &procfs_version_ops);
	if (node != 0)
		node->size = strlen(PROCFS_VERSION_STR);

	node = procfs_register("uptime", VFS_FILE, &procfs_uptime_ops);
	if (node != 0)
		node->size = PROCFS_UPTIME_MAX;
}

struct vfs_inode *procfs_root(void)
{
	return &proc_root;
}

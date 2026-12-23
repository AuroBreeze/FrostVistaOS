
#define LOG_MODULE "PROCFS INODE"

#include "kernel/arch/mm.h"
#include "kernel/types.h"
#include "kernel/defs.h"
#include "kernel/string.h"
#include "kernel/fs.h"
#include "kernel/icache.h"
#include "kernel/log.h"
#include "kernel/minmax.h"
#include "kernel/mm/kmalloc.h"
#include "procfs.h"
#include "kernel/arch/timer.h"

const char *procfs_version_text(void);
int procfs_uptime_text(char *buf, int cap);


// clang-format off
struct vfs_inode_ops procfs_inode_ops = {
    .lookup = procfs_vfs_lookup,
    .stat = procfs_vfs_stat,
};
// clang-format on

struct vfs_file_ops procfs_file_ops = {
    .read = procfs_vfs_read,
    .readdir = procfs_vfs_readdir,
    .lseek = 0,
    .close = 0,
};

struct vfs_superblock_ops procfs_superblock_ops = {
    .alloc_inode = 0,
    .destroy_inode = procfs_destroy_inode,
    .write_super = 0,
};

struct vfs_inode_ops *procfs_get_vfs_inode_ops()
{
	return &procfs_inode_ops;
}

struct vfs_file_ops *procfs_get_vfs_file_ops()
{
	return &procfs_file_ops;
}

struct vfs_superblock_ops *procfs_get_vfs_superblock_ops()
{
	return &procfs_superblock_ops;
}

int procfs_vfs_stat(struct vfs_inode *node, struct stat *st)
{
	if (node == 0 || st == 0)
		return -1;

	// Read the real procfs_inode; the vfs_inode copy is only a snapshot.
	struct procfs_inode *inode = node->private_data;
	if (inode == 0)
		return -1;

	st->addr = 0;
	st->type = inode->type;
	st->nlink = inode->nlinks;
	if (inode->kind == PROCFS_KIND_VERSION) {
	    inode->size = strlen(procfs_version_text());
	} else if (inode->kind == PROCFS_KIND_UPTIME) {
	    char tmp[64];
	    inode->size = procfs_uptime_text(tmp, (int) sizeof(tmp));
	}

    node->size = inode->size;
	st->size = inode->size;

	return 0;
}

static int procfs_itostr(char *buf, uint64 v)
{
    char tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0) {
            tmp[n++] = '0' + (v % 10);
            v /= 10;
        }
    }
    for (int i = 0; i < n; i++)
        buf[i] = tmp[n - 1 - i];
    return n;
}

int procfs_uptime_text(char *buf, int cap)
{
    uint64 sec = arch_read_time_us() / 1000000;
    int n = procfs_itostr(buf, sec);
    if (n > cap - 3)
        n = cap - 3;
    buf[n++] = ' ';
    int m = procfs_itostr(buf + n, sec);
    n += m;
    if (n < cap - 1)
        buf[n++] = '\n';
    return n;
}

const char *procfs_version_text(void)
{
    return PROCFS_VERSION_STR;
}

/**
 * procfs_vfs_read - generate file contents on the fly
 *
 * procfs files are dynamic: their contents are computed at read time
 * and never stored in blocks, so no inode lock is required.
 */
int procfs_vfs_read(struct file *f, uint8 *buffer, uint32 size)
{
	if (f == 0 || f->node == 0 || buffer == 0)
		return -1;

	struct procfs_inode *inode = f->node->private_data;
	if (inode == 0) {
		LOG_DEBUG("procfs_vfs_read: inode is null");
		return -1;
	}

	uint64 off = f->offset;

	if (inode->kind == PROCFS_KIND_VERSION) {
		const char *vs = procfs_version_text();
		uint64 vlen = strlen(vs);
		if (off >= vlen)
			return 0;
		uint64 n = vlen - off;
		if (n > size)
			n = size;
		memmove(buffer, vs + off, n);
		f->offset += n;
		return n;
	}

	if (inode->kind == PROCFS_KIND_UPTIME) {
		char tmp[64];
		int len = procfs_uptime_text(tmp, (int) sizeof(tmp));
		if (off >= (uint64) len)
			return 0;
		uint64 n = (uint64) len - off;
		if (n > size)
			n = size;
		memmove(buffer, tmp + off, n);
		f->offset += n;
		return n;
	}

	return 0;
}

/**
 * procfs_vfs_readdir - read directory next entries from a directory inode
 * Lock Contract:
 *  Entry: caller must not hold dp->lock that file->node->lock
 *  Exit: releases dp->lock
 *
 * Return: 1 if found, 0 if end, -1 if error
 * */
int procfs_vfs_readdir(struct file *f, struct vfs_dirent *dirent)
{
	if (f == 0 || f->node == 0 || dirent == 0) {
		LOG_DEBUG("procfs_vfs_readdir: bad args f=%p node=%p dirent=%p",
			  (void *) f, f ? (void *) f->node : 0,
			  (void *) dirent);
		return -1;
	}

	if (f->type != FILE_VFS_NODE || f->node == 0 ||
	    f->node->type != VFS_DIR) {
		LOG_DEBUG("procfs_vfs_readdir: not a dir ftype=%d node_type=%d",
			  f->type, f->node ? f->node->type : -1);
		return -1;
	}

	uint64 off = f->offset;
	struct vfs_inode *dp = f->node;

	if (dp->private_data == 0) {
		LOG_DEBUG("procfs_vfs_readdir: private_data is NULL");
		return -1;
	}

	struct procfs_dir_entry *de =
	    ((struct procfs_inode *) dp->private_data)->dir;
	struct vfs_inode *inode;

	acquiresleep(&dp->lock);
	int size = 0;
	de = de->child;

	if (de == 0) {
		releasesleep(&dp->lock);
		LOG_DEBUG("procfs_vfs_readdir: de is NULL");
		return 0;
	}

	while (de != 0 && size < off) {
		de = de->next;
		size += sizeof(struct procfs_dir_entry);
	}

	for (; de != 0; de = de->next) {
		dirent->ino = de->inode->ino;
		dirent->type = de->inode->type;

		strcpy(dirent->name, de->name);
		dirent->name[DIRSIZ] = '\0';

		f->offset += sizeof(struct procfs_dir_entry);
		releasesleep(&dp->lock);
		return 1;
	}

	releasesleep(&dp->lock);
	return 0;
}

/**
 * destroy_inode - Destroy an inode
 *
 * xv6-style deferred free: the procfs_inode and its data pages are released
 * only when the last icache reference drops AND no links remain (i.e. the
 * icache slot is being recycled). An unlinked-but-open file therefore keeps
 * its contents until close().
 *
 * Context: tmp_root is static and must never be put_inode'd.
 * */
void procfs_destroy_inode(struct vfs_inode *inode)
{
	struct vfs_inode *root = procfs_root();
	if (inode == root)
		return;

	/* All procfs inodes are static objects built in procfs_init. */
	put_inode(inode, 0);
}

/**
 * procfs_vfs_lookup - lookup a file in a directory
 *
 * Lock Contract:
 *  Entry: must not hold vfs_inode->lock
 *  Exit: None
 *
 * @dir: the directory to lookup
 * @name: the name to lookup
 *
 * Returns: the inode of the file if found, else 0
 * */
struct vfs_inode *procfs_vfs_lookup(struct vfs_inode *dir, char *name,

				   uint32 *offset)
{
	(void) offset;

	if (dir == 0 || dir->type != VFS_DIR)
		return 0;

	if (dir->private_data == 0)
		return 0;

	vfs_ilock(dir);
	struct procfs_dir_entry *entry =
	    ((struct procfs_inode *) dir->private_data)->dir;

	struct procfs_dir_entry *tmp_dir = 0;
	int found = 0;
	for (tmp_dir = entry->child; tmp_dir != 0; tmp_dir = tmp_dir->next) {
		if (namecmp(name, tmp_dir->name) == 0) {
			found = 1;
			break;
		}
	}

	if (!found) {
		vfs_iunlock(dir);
		return 0;
	}

	int ino = tmp_dir->inode->ino;
	struct vfs_inode *procfs_inode =
	    procfs_fill_vfs_inode(ino, tmp_dir->inode, tmp_dir->inode->type);
	if (procfs_inode == 0) {
		vfs_iunlock(dir);
		return 0;
	}
	vfs_iunlock(dir);

	return procfs_inode;
}

/**
 * procfs_fill_vfs_inode - fill the vfs_inode with the procfs_inode
 *
 * Context: During this period, `get_inode` will be used to retrieve the cached
 * inode; therefore, `put_inode` should be used to release it when the inode is
 * no longer in use.
 *
 * @inode: vfs_inode->private_data point to the procfs_inode and some date need
 * to fill the vfs_inode
 *
 * Returns: the filled vfs_inode
 * */
struct vfs_inode *procfs_fill_vfs_inode(uint32 ino, struct procfs_inode *inode,
				       uint8 file_type)
{
	if (inode == 0)
		return 0;

	struct vfs_inode *vip = get_inode(PROCFS_DEV, ino, 0);
	if (!vip)
		return 0;

	vip->dev = PROCFS_DEV;
	vip->ino = ino;
	vip->type = file_type;
	vip->size = inode->size;
	vip->nlinks = inode->nlinks;
	vip->ops = &procfs_inode_ops;
	vip->default_f_ops = &procfs_file_ops;
	vip->private_data = inode;
	vip->pd_owned = 0; /* procfs_inode is owned by the dirent chain */
	vip->sb = procfs_get_root_sb();
	if (vip->sb == 0) {
		put_inode(vip, 0);
		return 0;
	}
	vip->sb->ops = &procfs_superblock_ops;

	return vip;
}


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

// Explicit inode number allocator. Root occupies PROCFS_ROOT_INO (1); files are
// numbered from 2 upward. Never derived from memory addresses, so two inodes
// can never collide in the icache (which matches on (dev, ino)).
uint32 procfs_next_ino = PROCFS_ROOT_INO + 1;

// clang-format off
struct vfs_inode_ops procfs_inode_ops = {
    .lookup = procfs_vfs_lookup,
    .stat = procfs_vfs_stat,
    .create = procfs_vfs_create,
    .truncate = procfs_vfs_truncate,
    .unlink = procfs_vfs_unlink,
    .mkdir = procfs_vfs_mkdir,
};
// clang-format on

struct vfs_file_ops procfs_file_ops = {
    .read = procfs_vfs_read,
    .write = procfs_vfs_write,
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

	// Read the real procfs_inode, not the vfs_inode snapshot: write/mkdir
	// update the procfs_inode fields, and the icache copy can be stale.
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

    st->size = inode->size;

	return 0;
}

/**
 * procfs_inode_open - whether any icache slot holds a live reference
 *
 * Used by unlink to decide between immediate free and deferred free.
 * */
static int procfs_inode_open(uint32 ino)
{
	for (int i = 0; i < NINODES; i++) {
		struct vfs_inode *slot = &icache.inodes[i];
		if (slot->dev == PROCFS_DEV && slot->ino == ino &&
		    slot->count > 0)
			return 1;
	}
	return 0;
}

/**
 * procfs_sync_nlinks - sync the icache slot copy of nlinks with procfs_inode
 *
 * vfs_inode->nlinks is a snapshot taken by fill; unlink must update it so the
 * destroy_inode recycle condition (count==1 && nlinks==0) can ever hold.
 * */
static void procfs_sync_nlinks(struct procfs_inode *inode)
{
	for (int i = 0; i < NINODES; i++) {
		struct vfs_inode *slot = &icache.inodes[i];
		if (slot->dev == PROCFS_DEV && slot->ino == inode->ino)
			slot->nlinks = inode->nlinks;
	}
}

/**
 * procfs_free_blocks - Free all data/indirect pages of a procfs inode
 *
 * The pages are kalloc'd whole pages, so kfree() is used here. The kmalloc'd
 * objects themselves (procfs_inode, procfs_dir_entry) are freed by the caller
 * with kmfree(). Blocks[] slots are zeroed so bmap will reallocate on demand.
 * */
static void procfs_free_blocks(struct procfs_inode *inode)
{
	// Level 0: direct data pages
	for (int i = 0; i < PROCFS_NDIRECT; i++) {
		if (inode->blocks[i] != 0) {
			kfree((void *) inode->blocks[i]);
			inode->blocks[i] = 0;
		}
	}

	// Level 1: single indirect page + its data pages
	if (inode->blocks[PROCFS_SIGNDIRECT_INDEX] != 0) {
		uint64 *indirect =
		    (uint64 *) inode->blocks[PROCFS_SIGNDIRECT_INDEX];
		for (int i = 0; i < PROCFS_NINDIRECT; i++) {
			if (indirect[i] != 0) {
				kfree((void *) indirect[i]);
				indirect[i] = 0;
			}
		}
		kfree((void *) inode->blocks[PROCFS_SIGNDIRECT_INDEX]);
		inode->blocks[PROCFS_SIGNDIRECT_INDEX] = 0;
	}

	// Level 2: double-indirect page + its indirect pages + data pages
	if (inode->blocks[PROCFS_DINDIRECT_INDEX] != 0) {
		uint64 *dindirect =
		    (uint64 *) inode->blocks[PROCFS_DINDIRECT_INDEX];
		for (int i = 0; i < PROCFS_NINDIRECT; i++) {
			uint64 *indirect = (uint64 *) dindirect[i];
			if (indirect == 0)
				continue;
			for (int j = 0; j < PROCFS_NINDIRECT; j++) {
				if (indirect[j] != 0) {
					kfree((void *) indirect[j]);
					indirect[j] = 0;
				}
			}
			kfree((void *) dindirect[i]);
			dindirect[i] = 0;
		}
		kfree((void *) inode->blocks[PROCFS_DINDIRECT_INDEX]);
		inode->blocks[PROCFS_DINDIRECT_INDEX] = 0;
	}
}

/**
 * procfs_vfs_truncate - Truncate a file to zero size and free all its pages
 *
 * Lock Contract:
 *  Entry: caller must hold vfs_inode->lock
 *  Exit: caller still holds vfs_inode->lock (this function does not
 *        release it)
 *
 * The VFS truncate path holds the same inode lock used by reads and writes.
 *
 * Return: 0 on success, -1 on error (only size != 0 is rejected, since the
 * VFS currently only requests truncation to zero)
 * */
int procfs_vfs_truncate(struct vfs_inode *node, uint64 size)
{
	if (size != 0 || node == 0)
		return -1;

	struct procfs_inode *inode = node->private_data;
	if (inode == 0) {
		LOG_DEBUG("procfs_vfs_truncate: inode is null");
		return -1;
	}

	procfs_free_blocks(inode);
	inode->size = 0;
	return 0;
}

int procfs_vfs_unlink(struct vfs_inode *dir, char *name)
{
	if (dir == 0 || name == 0 || name[0] == '\0')
		return -1;

	acquiresleep(&dir->lock);
	struct procfs_inode *parent = (struct procfs_inode *) dir->private_data;
	if (parent == 0 || parent->dir == 0) {
		releasesleep(&dir->lock);
		return -1;
	}

	// In-lock walk of the parent's child list. procfs_vfs_lookup cannot be
	// used here: it takes dir->lock itself, which would deadlock.
	struct procfs_dir_entry *entry = parent->dir->child;
	struct procfs_dir_entry *prev = 0;
	while (entry != 0 && namecmp(name, entry->name) != 0) {
		prev = entry;
		entry = entry->next;
	}
	if (entry == 0) {
		releasesleep(&dir->lock);
		return -1;
	}
	if (entry->type == VFS_DIR) {
		releasesleep(&dir->lock);
		LOG_WARN("procfs_vfs_unlink: cannot unlink a directory");
		return -1;
	}

	struct procfs_inode *child = entry->inode;
	child->nlinks--;
	if (child->nlinks == 0) {
		// Detach the dir_entry from the parent's child list.
		if (prev == 0)
			parent->dir->child = entry->next;
		else
			prev->next = entry->next;

		// If any icache slot still holds a live reference (the file is
		// open), defer the free to procfs_destroy_inode, which runs when
		// the last reference drops (count==1 && nlinks==0).
		if (procfs_inode_open(child->ino)) {
			procfs_sync_nlinks(child);
		} else {
			// Otherwise nothing will ever recycle this inode: the
			// file was never opened (no slot) or is already closed
			// (slot count==0 and the dirent is now gone, so it can
			// never be re-fetched). Release the procfs_inode and its
			// pages now, and drop any cached slot's private_data so
			// it cannot dangle.
			for (int i = 0; i < NINODES; i++) {
				struct vfs_inode *slot = &icache.inodes[i];
				if (slot->dev == PROCFS_DEV &&
				    slot->ino == child->ino) {
					slot->private_data = 0;
					slot->pd_owned = 0;
				}
			}
			procfs_free_blocks(child);
			kmfree(child);
		}
		kmfree(entry);
	}
	releasesleep(&dir->lock);
	return 0;
}

/**
 * procfs_bmap - resolve (and optionally allocate) the data page for a block
 *
 * Level 0: blocks[0..PROCFS_NDIRECT-1] direct pages.
 * Level 1: blocks[PROCFS_NDIRECT] points to an indirect page holding
 *          PROCFS_NINDIRECT page addresses.
 * Level 2: blocks[PROCFS_NDIRECT+1] points to a double-indirect page holding
 *          PROCFS_NINDIRECT pointers to indirect pages, each holding
 *          PROCFS_NINDIRECT page addresses.
 *
 * @alloc: if nonzero, allocate missing pages. If zero, only resolve existing
 *         pages (useful for read).
 *
 * Return: the data page address, or 0 on failure / missing page.
 * */
static uint64 procfs_bmap(struct procfs_inode *inode, uint32 bn, int alloc)
{
	if (bn < PROCFS_NDIRECT) {
		if (alloc && inode->blocks[bn] == 0) {
			inode->blocks[bn] = (uint64) kalloc();
			if (inode->blocks[bn] == 0)
				return 0;
		}
		return inode->blocks[bn];
	}
	bn -= PROCFS_NDIRECT;

	if (bn < PROCFS_NINDIRECT) {
		uint64 *indirect = (uint64 *) inode->blocks[PROCFS_NDIRECT];
		if (indirect == 0) {
			if (!alloc)
				return 0;
			indirect = kalloc();
			if (indirect == 0)
				return 0;
			inode->blocks[PROCFS_NDIRECT] = (uint64) indirect;
		}
		if (alloc && indirect[bn] == 0) {
			indirect[bn] = (uint64) kalloc();
			if (indirect[bn] == 0)
				return 0;
		}
		return indirect[bn];
	}
	bn -= PROCFS_NINDIRECT;

	if (bn < PROCFS_NDINDIRECT) {
		uint64 *dindirect = (uint64 *) inode->blocks[PROCFS_NDIRECT + 1];
		if (dindirect == 0) {
			if (!alloc)
				return 0;
			dindirect = kalloc();
			if (dindirect == 0)
				return 0;
			inode->blocks[PROCFS_NDIRECT + 1] = (uint64) dindirect;
		}

		uint32 idx = bn / PROCFS_NINDIRECT;    /* indirect page 0..511 */
		uint32 off_in = bn % PROCFS_NINDIRECT; /* slot 0..511 */

		uint64 *indirect = (uint64 *) dindirect[idx];
		if (indirect == 0) {
			if (!alloc)
				return 0;
			indirect = kalloc();
			if (indirect == 0)
				return 0;
			dindirect[idx] = (uint64) indirect;
		}
		if (alloc && indirect[off_in] == 0) {
			indirect[off_in] = (uint64) kalloc();
			if (indirect[off_in] == 0)
				return 0;
		}
		return indirect[off_in];
	}

	LOG_WARN("procfs_bmap: block %d out of range",
		 bn + PROCFS_NDIRECT + PROCFS_NINDIRECT);
	return 0;
}

/**
 * procfs_vfs_read - read data from a file
 * Lock Contract:
 *  Entry: must not hold vfs_inode->lock
 *  Exit: will release vfs_inode->lock
 * */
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

int procfs_vfs_read(struct file *f, uint8 *buffer, uint32 size)
{
	if (f == 0 || f->node == 0 || buffer == 0) {
		return -1;
	}
	uint64 off = f->offset;
	if (off + size < off) {
		return -1;
	}
	if (off + size > PROCFS_MAXFILE * PGSIZE) {
		return -1;
	}
	struct vfs_inode *vip = f->node;
	struct procfs_inode *inode = f->node->private_data;

    if (inode != 0 && inode->kind == PROCFS_KIND_VERSION) {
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

    if (inode != 0 && inode->kind == PROCFS_KIND_UPTIME) {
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
	if (inode == 0) {
		LOG_DEBUG("procfs_vfs_read: inode is null");
		return -1;
	}

	uint64 start = off;
	uint64 total = off + size;

	acquiresleep(&vip->lock);
	if (off >= inode->size) {
		releasesleep(&vip->lock);
		return 0; /* EOF */
	}
	if (total > inode->size)
		total = inode->size; /* clamp to end of file */

	while (off < total) {
		uint32 bn = off / PGSIZE;
		uint64 addr = procfs_bmap(inode, bn, 0);
		if (addr == 0)
			break; /* EOF: block never written */

		uint64 len = min_u64(PGSIZE - (off % PGSIZE), total - off);
		memmove(buffer, (void *) addr + (off % PGSIZE), len);
		buffer += len;
		off += len;
	}

	releasesleep(&vip->lock);
	return off - start;
}

/**
 * procfs_vfs_write - Write data to a file
 * Lock Contract:
 *  Entry: must not hold vfs_inode->lock
 *  Exit: will release vfs_inode->lock
 * */
int procfs_vfs_write(struct file *f, uint8 *buffer, uint32 size)
{
	if (f == 0 || f->node == 0 || buffer == 0) {
		LOG_DEBUG("procfs_vfs_write: bad args f=%p node=%p buffer=%p",
			  (void *) f, f ? (void *) f->node : 0,
			  (void *) buffer);
		return -1;
	}

	uint64 off = f->offset;
	if (off + size < off) {
		LOG_DEBUG("procfs_vfs_write: off + size < off");
		return -1;
	}

	if (off + size > PROCFS_MAXFILE * PGSIZE) {
		LOG_DEBUG("procfs_vfs_write: size too big that overflows procfs");
		return -1;
	}

	struct vfs_inode *vip = f->node;
	struct procfs_inode *inode = f->node->private_data;
	if (inode == 0) {
		LOG_DEBUG("procfs_vfs_write: inode is null");
		return -1;
	}

	uint64 start = off;
	uint64 total = off + size;
	acquiresleep(&vip->lock);
	while (off < total) {
		uint32 bn = off / PGSIZE;
		uint64 addr = procfs_bmap(inode, bn, 1);
		if (addr == 0) {
			releasesleep(&vip->lock);
			LOG_DEBUG("procfs_vfs_write: bmap block %d failed", bn);
			return -1;
		}

		uint64 len = min_u64(PGSIZE - (off % PGSIZE), total - off);
		memmove((void *) addr + (off % PGSIZE), buffer, len);
		buffer += len;
		off += len;
	}

	inode->size = max_u64(inode->size, total);
	vip->size = inode->size;
	releasesleep(&vip->lock);
	return total - start;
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

	// Last reference + no remaining links -> the slot is recycled below,
	// so free the procfs_inode and its pages now. (count is read without
	// the icache lock; safe on the current single-core kernel.)
	if (inode->count == 1 && inode->nlinks == 0) {
		struct procfs_inode *ti = inode->private_data;
		if (ti != 0) {
			procfs_free_blocks(ti);
			kmfree(ti);
		}
	}
	put_inode(inode, 0);
}

/**
 * procfs_vfs_create - Create a new file in a directory
 *
 * Lock Contract:
 *  Entry: must not hold vfs_inode->lock
 *  Exit: releases vfs_inode->lock
 *
 * Return: 0 on success
 * */
int procfs_vfs_create(struct vfs_inode *dir, char *name, int type)
{
	if (dir == 0 || name == 0 || name[0] == '\0')
		return -1;

	// PERF: The "check-then-act" race condition in the `create` operation:
	// there is a window between the lookup (which acquires and releases an
	// internal directory lock) and the insertion performed while holding
	// the lock; concurrent attempts to create an entry with the same name
	// can result in duplicate directory entries (this is not an issue on
	// single-core systems but occurs in SMP environments).
	struct vfs_inode *existing = procfs_vfs_lookup(dir, name, 0);
	vfs_ilock(dir);
	if (existing != 0) {
		LOG_DEBUG("procfs_vfs_create: entry %s already exists", name);
		put_inode(existing, 0);
		vfs_iunlock(dir);
		return -1;
	}

	// create dir_entry and it's procfs_inode
	struct procfs_dir_entry *procfs_dirent =
	    kmalloc(sizeof(struct procfs_dir_entry));

	if (procfs_dirent == 0) {
		vfs_iunlock(dir);
		return -1;
	}

	procfs_dirent->type = type;

	int n = (strlen(name) >= DIRSIZ) ? DIRSIZ - 1 : strlen(name);
	memmove(&procfs_dirent->name, name, n);
	procfs_dirent->name[n] = '\0';

	procfs_dirent->inode = kmalloc(sizeof(struct procfs_inode));
	if (procfs_dirent->inode == 0) {
		kmfree(procfs_dirent);
		vfs_iunlock(dir);
		return -1;
	}

	if (type == VFS_DIR) {
		struct procfs_inode *procfs_dir =
		    (struct procfs_inode *) dir->private_data;
		if (procfs_dir == 0) {
			/* free the inode first: kmfree(dirent) overwrites the
			 * dirent's first word (its ->inode pointer) with the
			 * slab freelist next pointer */
			kmfree(procfs_dirent->inode);
			kmfree(procfs_dirent);
			vfs_iunlock(dir);
			return -1;
		}
		procfs_dir->nlinks++;
	}
	procfs_dirent->inode->nlinks = 1;
	procfs_dirent->inode->type = type;
	procfs_dirent->inode->ino = procfs_next_ino++;
	procfs_dirent->inode->size = 0;
	procfs_dirent->inode->dir = procfs_dirent;
	procfs_dirent->child = 0;
	procfs_dirent->next = 0;
	memset(procfs_dirent->inode->blocks, 0,
	       sizeof(procfs_dirent->inode->blocks));

	// mount the procfs_inode to directory
	struct procfs_dir_entry *dir_entry =
	    ((struct procfs_inode *) dir->private_data)->dir;

	struct procfs_dir_entry *next_child = dir_entry->child;
	dir_entry->child = procfs_dirent;
	procfs_dirent->next = next_child;

	vfs_iunlock(dir);

	return 0;
}

int procfs_vfs_mkdir(struct vfs_inode *dir, char *name, int mode)
{
	(void) mode;
	return procfs_vfs_create(dir, name, VFS_DIR);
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

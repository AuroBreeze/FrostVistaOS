
#define LOG_MODULE "FILE"

#include "kernel/time.h"
#include "asm/defs.h"
#include "kernel/proc.h"
#include "kernel/defs.h"
#include "kernel/string.h"
#include "kernel/fcntl.h"
#include "kernel/fs.h"
#include "kernel/log.h"
#include "kernel/limits.h"
#include "kernel/stat.h"
#include "kernel/errno.h"
#include "kernel/file.h"

extern struct vfs_inode *vfs_root;
extern struct spinlock ftable_lock;
extern struct file ftable[KERNEL_MAX_FILES];

void initftable()
{
	for (int i = 0; i < KERNEL_MAX_FILES; i++) {
		initsleeplock(&ftable[i].sleeplock, "file lock");
		ftable[i].ref_count = 0;
	}
}

static int open_flags_valid(int flags)
{
	int mode = flags & O_ACCMODE;

	if (mode != O_RDONLY && mode != O_WRONLY && mode != O_RDWR)
		return -EINVAL;

	if ((flags & O_TRUNC) && mode == O_RDONLY)
		return -EINVAL;

	return 0;
}

/*
 * resolve_open_path - Choose the VFS lookup/create start point for open/openat.
 *
 * Cases:
 *   openat(AT_FDCWD, "/musl/basic/text.txt", flags)
 *     -> start at vfs_root and path is unchanged because the path is absolute.
 *
 *   openat(AT_FDCWD, "./text.txt", flags), cwd="/musl/basic"
 *     -> build "/musl/basic/text.txt", then start at vfs_root.
 *
 *   openat(dirfd, "test_openat.txt", flags)
 *     -> start at the directory inode already stored in ofile[dirfd], and path
 *        is unchanged.
 */
int resolve_open_path(int dirfd, const char *path, struct open_path *out)
{
	if (out == 0)
		return -EINVAL;

	if (path[0] == '/') {
		out->start = vfs_root;
		strncpy(out->path, path, PATH_MAX);
		out->path[PATH_MAX - 1] = '\0';
		return 0;
	}

	struct Process *p = get_proc();
	if (dirfd == -100) {
		out->start = vfs_root;
		vfs_make_absolute_path(out->path, path);
		return 0;
	}

	if (dirfd < 0 || dirfd >= PROCESS_MAX_OPEN_FILES ||
	    p->ofile[dirfd] == 0) {
		return -EBADF;
	}
	if (p->ofile[dirfd]->node == 0 ||
	    p->ofile[dirfd]->node->type != VFS_DIR)
		return -ENOTDIR;

	out->start = p->ofile[dirfd]->node;
	strncpy(out->path, path, PATH_MAX);
	out->path[PATH_MAX - 1] = '\0';
	return 0;
}

int openat(int dirfd, const char *path, int flags)
{
	if (path == 0)
		return -EFAULT;
	if (path[0] == '\0')
		return -ENOENT;
	int ret = open_flags_valid(flags);
	if (ret < 0)
		return ret;

	int mode = flags & O_ACCMODE;
	struct open_path open_path; // collects the path and start node
	ret = resolve_open_path(dirfd, path, &open_path);
	if (ret < 0)
		return ret;

	// Check before creating or truncating a file.
	struct Process *p = get_proc();
	acquire(&p->lock);
	int available_fd = find_free_fd(p, 0);
	release(&p->lock);
	if (available_fd < 0)
		return available_fd;

	struct vfs_inode *node = vfs_lookup_at(open_path.start, open_path.path);

	if (node == 0) {
		if (!(flags & O_CREAT))
			return -ENOENT;

		// create the file
		node = vfs_create_at(open_path.start, open_path.path, VFS_FILE);
		if (node == 0)
			return -EIO; /* The legacy create API exposes no error
					detail. */
	}
	if (node->type == VFS_DIR && mode != O_RDONLY) {
		vfs_iput(node);
		return -EISDIR;
	}

	if ((flags & O_TRUNC) && node->type == VFS_FILE) {
		ret = vfs_truncate_inode(node, 0);
		if (ret < 0) {
			vfs_iput(node);
			return ret == -1 ? -EIO : ret;
		}
	}

	acquire(&ftable_lock);
	int file_id = fd_alloc();
	if (file_id == -1) {
		release(&ftable_lock);
		vfs_iput(node);
		return -ENFILE;
	}

	struct file *f = &ftable[file_id];

	f->append = (flags & O_APPEND) != 0;
	f->type = FILE_VFS_NODE;
	f->node = node;
	f->offset = 0;
	f->ref_count = 1;

	release(&ftable_lock);

	if (mode == O_RDONLY) {
		f->readable = 1;
		f->writable = 0;
	} else if (mode == O_WRONLY) {
		f->readable = 0;
		f->writable = 1;
	} else if (mode == O_RDWR) {
		f->readable = 1;
		f->writable = 1;
	}

	int fd = alloc_fd(p, f);
	if (fd < 0) {
		fileclose(f);
		return -EMFILE;
	}
	return fd;
}

int mkdirat(int dirfd, const char *path, int mode)
{
	if (path == 0)
		return -EFAULT;
	if (path[0] == '\0')
		return -ENOENT;
	// TODO: The implementation of `mode` needs to be added here later.
	// if (mode != 0) {
	// 	LOG_WARN("mkdirat: mode=%d is not supported", mode);
	// 	return -1;
	// }
	struct open_path open_path; // collects the path and start node
	int ret = resolve_open_path(dirfd, path, &open_path);
	if (ret < 0)
		return ret;

	ret = vfs_mkdir_at(open_path.start, open_path.path, mode);
	return ret == -1 ? -EIO : ret;
}

int unlinkat(int dirfd, const char *path, int flags)
{
	if (path == 0)
		return -EFAULT;
	if (path[0] == '\0')
		return -ENOENT;

	if (flags != 0) {
		LOG_WARN("unlinkat: flags=%d is not supported", flags);
		return -EINVAL;
	}

	struct open_path open_path;
	int ret = resolve_open_path(dirfd, path, &open_path);
	if (ret < 0)
		return ret;

	ret = vfs_unlink_at(open_path.start, open_path.path, flags);
	return ret == -1 ? -EIO : ret;
}
int utimensat(int dirfd, const char *path, struct timespec *times,
	      int flags, uint64 now)
{
	struct vfs_inode *node;
	int borrowed = 0;
	if (flags != 0) {
		LOG_WARN("utimensat: flags=%d is not supported", flags);
		return -EINVAL;
	}
    if (times != 0) {
        for (int i = 0; i < 2; i++) {
            int64 ns = times[i].tv_nsec;

            if (ns == UTIME_NOW || ns == UTIME_OMIT)
                continue;

            if (!timespec_valid_duration(&times[i]))
                return -EINVAL;
        }
    }

	if (path == 0) {
		struct Process *p = get_proc();

		if (dirfd < 0 || dirfd >= PROCESS_MAX_OPEN_FILES)
			return -EBADF;
		if (p->ofile[dirfd] == 0 || p->ofile[dirfd]->node == 0)
			return -EBADF;

		node = p->ofile[dirfd]->node;
		borrowed = 1;
	} else {
		if (path[0] == '\0')
			return -ENOENT;

		struct open_path op;
		int ret = resolve_open_path(dirfd, path, &op);
		if (ret < 0)
		    return ret == -1 ? -EIO : ret;

		node = vfs_lookup_at(op.start, op.path);
		if (node == 0)
			return -ENOENT;
	}
    // FIXME: timestamps live only in the icache vfs_inode, not persisted on disk
    vfs_ilock(node);
	if (times == 0) {
		node->atime = now;
		node->atime_nsec = 0;
		node->mtime = now;
		node->mtime_nsec = 0;
	} else {
		for (int i = 0; i < 2; i++) {
			int64 ns = times[i].tv_nsec;
			int64 sec, nsec;

			if (ns == UTIME_NOW) {
				sec = now;
				nsec = 0;
			} else if (ns == UTIME_OMIT) {
				continue;
			} else {
				sec = times[i].tv_sec;
				nsec = ns;
			}

			if (i == 0) {
				node->atime = sec;
				node->atime_nsec = nsec;
			} else {
				node->mtime = sec;
				node->mtime_nsec = nsec;
			}
		}
	}
    vfs_iunlock(node);

	if (!borrowed)
		vfs_iput(node);
	return 0;
}
int open(const char *path, int flags)
{
	return openat(-100, path, flags);
}

/* dup fd to the lowest free slot >= minfd; caller keeps its own ref */
int dup_from(int fd, int minfd)
{
	if (minfd < 0 || minfd >= PROCESS_MAX_OPEN_FILES)
		return -EINVAL;
	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES) {
		return -EBADF;
	}

	struct Process *proc = get_proc();
	acquire(&proc->lock);
	struct file *f = proc->ofile[fd];
	if (f == 0) {
		release(&proc->lock);
		return -EBADF;
	}

	if (minfd >= proc->limits.nofile.rlim_cur) {
		release(&proc->lock);
		return -EINVAL;
	}

	int newfd = find_free_fd(proc, minfd);
	if (newfd >= 0)
		proc->ofile[newfd] = filedup(f);
	release(&proc->lock);

	return newfd;
}

int dup(int fd)
{
	int ret = dup_from(fd, 0);
	// A zero soft limit leaves no fd slots for plain dup().
	return ret == -EINVAL ? -EMFILE : ret;
}

int filestat(int fd, uint64 user_st_addr)
{
	struct Process *p = get_proc();

	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES || p->ofile[fd] == 0)
		return -EBADF;

	return inode_stat_to_user(p->ofile[fd]->node, user_st_addr);
}

int inode_stat_to_user(struct vfs_inode *node, uint64 user_st_addr)
{
	// Backends without mode metadata leave st.mode at zero.
	struct stat st = {0};
	struct linux_stat lst = {0};

	if (node && node->ops && node->ops->stat) {
		int ret = node->ops->stat(node, &st);
		if (ret < 0)
			return ret == -1 ? -EIO : ret;
	} else {
		return -EOPNOTSUPP;
	}

	lst.st_nlink = st.nlink;
	lst.st_size = st.size;
	lst.st_blksize = 4096;
	lst.st_blocks = (st.size + 511) / 512;
	lst.st_mode = st.mode;
	vfs_ilock(f->node);
	lst.st_atime_sec = f->node->atime;
	lst.st_atime_nsec = f->node->atime_nsec;
	lst.st_mtime_sec = f->node->mtime;
	lst.st_mtime_nsec = f->node->mtime_nsec;
	vfs_iunlock(f->node);

	if (copyout(get_proc()->pagetable, (char *) user_st_addr, (uint64) &lst,
		    sizeof(lst)) < 0)
		return -EFAULT;

	return 0;
}

/**
 * fileclose - close a file
 * */
void fileclose(struct file *f)
{
	acquire(&ftable_lock);

	if (f->ref_count < 1) {
		panic("fileclose");
	}

	f->ref_count--;

	if (f->ref_count > 0) {
		release(&ftable_lock);
		return;
	}

	enum file_type type = f->type;
	struct pipe *pi = f->pipe;
	struct vfs_inode *node = f->node;
	int writable = f->writable;

	f->type = FILE_NONE;
	f->readable = 0;
	f->writable = 0;
	f->offset = 0;
	f->f_ops = 0;
	f->node = 0;
	f->pipe = 0;

	release(&ftable_lock);

	if (type == FILE_PIPE) {
		if (pi != 0)
			pipe_close(pi, writable);
	} else if (type == FILE_VFS_NODE) {
		if (node != 0)
			vfs_iput(node);
	}
}

struct file *filedup(struct file *f)
{
	acquire(&ftable_lock);

	if (f->ref_count < 1) {
		panic("filedup");
	}

	f->ref_count++;
	release(&ftable_lock);
	return f;
}

struct file *filealloc()
{
	for (int i = 0; i < KERNEL_MAX_FILES; i++) {
		acquire(&ftable_lock);
		if (ftable[i].ref_count == 0) {
			ftable[i].ref_count++;
			release(&ftable_lock);
			return ftable + i;
		}
		release(&ftable_lock);
	}

	return 0;
}

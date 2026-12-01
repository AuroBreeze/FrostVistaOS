#include "kernel/stat.h"
#include "kernel/arch/timer.h"
#define LOG_MODULE "SYSF"

#include "kernel/mm/kmalloc.h"
#include "kernel/sysfile.h"
#include "asm/defs.h"
#include "kernel/proc.h"
#include "kernel/defs.h"
#include "kernel/string.h"
#include "kernel/fcntl.h"
#include "kernel/fs.h"
#include "kernel/log.h"
#include "kernel/limits.h"
#include "kernel/macros.h"
#include "kernel/spinlock.h"
#include "kernel/types.h"
#include "kernel/syscall.h"
#include "kernel/errno.h"
#include "kernel/arch/mm.h"
#include "kernel/file.h"
#include "kernel/time.h"
#include "kernel/arch/timer.h"

extern struct spinlock ftable_lock;
extern struct file ftable[KERNEL_MAX_FILES];
extern struct vfs_inode *vfs_root;

uint64 sys_write()
{
	LOG_TRACE("sys_write called");

	char small_buf[256];
	struct Process *current_proc = get_proc();

	int fd;
	uint64 user_ptr;
	int total;

	argint(ARG0, &fd);
	argaddr(ARG1, &user_ptr);
	argint(ARG2, &total);

	if (total < 0) {
		return -EINVAL;
	}

	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES) {
		return -EBADF;
	}

	int reset = total;
	int output = 0;

	struct file *file = current_proc->ofile[fd];
	if (file == 0) {
		LOG_ERROR("sys_write: file %d not open", fd);
		return -EBADF;
	}
	if (!file->writable) {
		LOG_ERROR("sys_write: file %d not writable", fd);
		return -EBADF;
	}

	if (file->type == FILE_PIPE) {
		if (file->pipe == 0) {
			LOG_ERROR("sys_write: pipe %d not open", fd);
			return -EBADF;
		}
		int n = pipe_write(file->pipe, (uint8 *) user_ptr, total);
		return n;
	}

	if (file->node == 0 || file->node->default_f_ops == 0 ||
	    file->node->default_f_ops->write == 0) {
		LOG_ERROR("sys_write: file %d has no write op", fd);
		return file->node && file->node->type == VFS_DIR ? -EISDIR
								 : -EINVAL;
	}

	// Keep small writes on the stack, but avoid splitting disk blocks into
	// many synchronous data and inode writes. A page must not live
	// on the process's one-page kernel stack.
	char *buf = small_buf;
	int capacity = sizeof(small_buf);
	if (total > capacity) {
		buf = kalloc();
		if (buf == 0)
			return -ENOMEM;
		capacity = PGSIZE;
	}
	int result;
	while (reset > 0) {
		output = reset > capacity ? capacity : reset;

		if (copyin(current_proc->pagetable, buf, user_ptr, output) <
		    0) {
			LOG_WARN("sys_write: copyin failed");
			result = total != reset ? total - reset : -EFAULT;
			goto out;
		}

		int len = vfs_write_file(file, (uint8 *) buf, output);
		if (len < 0) {
			LOG_WARN("sys_write: write op failed");
			result = total != reset ? total - reset
						: (len == -1 ? -EIO : len);
			goto out;
		}
		if (len == 0)
			break;

		user_ptr += len;
		reset -= len;
	}

	LOG_TRACE("sys_write returned %d", total - reset);
	result = total - reset;
out:
	if (buf != small_buf)
		kfree(buf);
	return result;
}

uint64 sys_read()
{
	int fd;
	int size;
	uint64 dest;
	char buf[256] = {0};

	argint(ARG0, &fd);
	argaddr(ARG1, &dest);
	argint(ARG2, &size);

	if (size < 0) {
		return -EINVAL;
	}

	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES) {
		return -EBADF;
	}
	int reset = size;
	int output = 0;
	int total_read = 0;

	struct Process *current_proc = get_proc();
	struct file *file = current_proc->ofile[fd];

	if (file == 0) {
		LOG_ERROR("sys_read: file %d not open", fd);
		return -EBADF;
	}
	if (!file->readable) {
		LOG_ERROR("sys_read: file %d not readable", fd);
		return -EBADF;
	}

	if (file->type == FILE_PIPE) {
		if (file->pipe == 0) {
			LOG_ERROR("sys_read: pipe not open");
			return -EBADF;
		}
		int n = pipe_read(file->pipe, (uint8 *) dest, size);
		return n;
	}

	if (file->node == 0 || file->node->default_f_ops == 0 ||
	    file->node->default_f_ops->read == 0) {
		LOG_ERROR("sys_read: file %d has no read op", fd);
		return file->node && file->node->type == VFS_DIR ? -EISDIR
								 : -EINVAL;
	}

	// allow read from stream and return not full size
	int is_stream = file->node->type == VFS_DEV;
	while (reset > 0) {
		if (reset >= (int) sizeof(buf)) {
			output = sizeof(buf) - 1;
		} else {
			output = reset;
		}

		int len = vfs_read_file(file, (uint8 *) buf, output);
		if (len < 0) {
			LOG_WARN("sys_read: read op failed");
			return total_read > 0 ? total_read
					      : (len == -1 ? -EIO : len);
		}
		if (len == 0)
			break;
		buf[len] = '\0';

		if (copyout(current_proc->pagetable, (char *) dest,
			    (uint64) buf, len) < 0) {
			LOG_WARN("sys_read: copyout failed");
			return total_read > 0 ? total_read : -EFAULT;
		}
		dest += len;
		reset -= len;
		total_read += len;

		if (is_stream && len < output) {
			break;
		}
	}

	return total_read;
}

/* read up to size bytes from a file into buf; handles pipes and nodes */
static int file_read_chunk(struct file *file, char *buf, int size)
{
	if (file->type == FILE_PIPE) {
		if (file->pipe == 0)
			return -EBADF;
		// FIXME: buff addr is kernel space
		return pipe_read(file->pipe, (uint8 *) buf, size);
	}

	if (file->node == 0 || file->node->default_f_ops == 0 ||
	    file->node->default_f_ops->read == 0)
		return file->node && file->node->type == VFS_DIR ? -EISDIR
								 : -EINVAL;

	return vfs_read_file(file, (uint8 *) buf, size);
}

/* write size bytes from buf into a file; handles pipes and nodes */
static int file_write_chunk(struct file *file, const char *buf, int size)
{
	if (file->type == FILE_PIPE) {
		if (file->pipe == 0)
			return -EBADF;
		return pipe_write(file->pipe, (uint8 *) buf, size);
	}

	if (file->node == 0 || file->node->default_f_ops == 0 ||
	    file->node->default_f_ops->write == 0)
		return file->node && file->node->type == VFS_DIR ? -EISDIR
								 : -EINVAL;

	return vfs_write_file(file, (uint8 *) buf, size);
}

/* riscv64 struct iovec: { void *iov_base; size_t iov_len; } == 16 bytes */
struct user_iovec {
	uint64 base;
	uint64 len;
};

#define MAX_IOV 16

/* sys_readv - syscall 65 (readv): read into an array of iovecs */
uint64 sys_readv()
{
	int fd;
	uint64 iov_addr;
	int iovcnt;

	argint(ARG0, &fd);
	argaddr(ARG1, &iov_addr);
	argint(ARG2, &iovcnt);

	if (iovcnt < 0 || iovcnt > MAX_IOV)
		return -EINVAL;

	struct Process *p = get_proc();
	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES || p->ofile[fd] == 0)
		return -EBADF;

	struct file *file = p->ofile[fd];
	if (!file->readable)
		return -EBADF;
	int64 total = 0;

	for (int i = 0; i < iovcnt; i++) {
		struct user_iovec iv;
		if (copyin(p->pagetable, (char *) &iv,
			   iov_addr + (uint64) i * sizeof(iv), sizeof(iv)) < 0)
			return total > 0 ? total : -EFAULT;

		uint64 left = iv.len;
		uint64 dst = iv.base;
		while (left > 0) {
			char buf[256];
			uint64 chunk = left > sizeof(buf) ? sizeof(buf) : left;
			int n = file_read_chunk(file, buf, (int) chunk);
			if (n < 0)
				return total > 0 ? total : (n == -1 ? -EIO : n);
			if (n == 0)
				return total;
			if (copyout(p->pagetable, (char *) dst, (uint64) buf,
				    (uint64) n) < 0)
				return total > 0 ? total : -EFAULT;
			total += n;
			dst += (uint64) n;
			left -= (uint64) n;
		}
	}

	return total;
}

/* sys_writev - syscall 66 (writev): write from an array of iovecs */
uint64 sys_writev()
{
	int fd;
	uint64 iov_addr;
	int iovcnt;

	argint(ARG0, &fd);
	argaddr(ARG1, &iov_addr);
	argint(ARG2, &iovcnt);

	if (iovcnt < 0 || iovcnt > MAX_IOV)
		return -EINVAL;

	struct Process *p = get_proc();
	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES || p->ofile[fd] == 0)
		return -EBADF;

	struct file *file = p->ofile[fd];
	if (!file->writable)
		return -EBADF;
	int64 total = 0;

	for (int i = 0; i < iovcnt; i++) {
		struct user_iovec iv;
		if (copyin(p->pagetable, (char *) &iv,
			   iov_addr + (uint64) i * sizeof(iv), sizeof(iv)) < 0)
			return total > 0 ? total : -EFAULT;

		uint64 left = iv.len;
		uint64 src = iv.base;
		while (left > 0) {
			char buf[256];
			uint64 chunk = left > sizeof(buf) ? sizeof(buf) : left;
			if (copyin(p->pagetable, buf, src, chunk) < 0)
				return total > 0 ? total : -EFAULT;
			int n = file_write_chunk(file, buf, (int) chunk);
			if (n < 0)
				return total > 0 ? total : (n == -1 ? -EIO : n);
			if (n == 0)
				return total;
			total += n;
			src += (uint64) n;
			left -= (uint64) n;
		}
	}

	return total;
}

uint64 sys_close()
{
	int fd;
	argint(ARG0, &fd);

	struct Process *proc = get_proc();
	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES || proc->ofile[fd] == 0) {
		return -EBADF;
	}

	acquire(&proc->lock);
	struct file *file = proc->ofile[fd];
	if (file == 0) {
		LOG_ERROR("sys_close: file %d not open", fd);
		release(&proc->lock);
		return -EBADF;
	}
	proc->ofile[fd] = 0;
	release(&proc->lock);

	fileclose(file);
	return 0;
}

/**
 * sys_dup - Duplicate an open file
 *
 * oldfd: The file descriptor to duplicate
 *
 * */
uint64 sys_dup()
{
	int oldfd;
	argint(ARG0, &oldfd);

	LOG_TRACE("sys_dup: oldfd=%d", oldfd);

	// struct Process *proc = get_proc();
	int newfd = dup(oldfd);

	// LOG_TRACE("sys_dup: newfd=%d, newfile_ref=%d, oldfile_ref=%d", newfd,
	// 	  proc->ofile[newfd]->ref_count, proc->ofile[oldfd]->ref_count);
	return newfd;
}

uint64 sys_fstat()
{
	int fd;
	uint64 st_ptr;

	argint(ARG0, &fd);
	argaddr(ARG1, &st_ptr);

	return (uint64) filestat(fd, st_ptr);
}

uint64 sys_faccessat()
{
	int dirfd;
	char pathname[PATH_MAX];
	int mode;

	argint(ARG2, &mode);
	if (mode & ~(R_OK | W_OK | X_OK))
		return -EINVAL;

	argint(ARG0, &dirfd);
	int ret = argstr(ARG1, pathname, PATH_MAX);
	if (ret < 0)
		return ret;
	if (pathname[0] == '\0')
		return -ENOENT;

	struct open_path open_path;
	ret = resolve_open_path(dirfd, pathname, &open_path);
	if (ret < 0)
		return ret;

	struct vfs_inode *node;
	ret = vfs_lookup_at_err(open_path.start, open_path.path, &node);
	if (ret < 0)
		return ret;

	// With the current root-only credentials, only X_OK on a
	// non-directory requires an inode permission bit.
	ret = 0;
	if ((mode & X_OK) && node->type != VFS_DIR) {
		// Some filesystem stat callbacks do not provide mode yet.
		struct stat st = {.mode = -1};
		if (node->ops == 0 || node->ops->stat == 0) {
			ret = -EOPNOTSUPP;
		} else {
			ret = node->ops->stat(node, &st);
			if (ret == -1)
				ret = -EIO;
			if (ret == 0 && st.mode == -1)
				ret = -EOPNOTSUPP;
			if (ret == 0 && (st.mode & 0111) == 0)
				ret = -EACCES;
		}
	}

	vfs_iput(node);
	return ret;
}

uint64 sys_open()
{
	uint64 u_path;
	argaddr(ARG0, &u_path);
	int flags;
	argint(ARG1, &flags);

	char path[PATH_MAX];
	int ret = argstr(ARG0, path, PATH_MAX);
	if (ret < 0)
		return ret;

	LOG_TRACE("sys_open: path=%s", path);
	int fd = open(path, flags);
	LOG_TRACE("sys_open: %s -> %d", path, fd);
	return (uint64) fd;
}

uint64 sys_openat()
{
	int dirfd;
	uint64 path_addr;
	int flags;
	int mode;

	argint(ARG0, &dirfd);
	argaddr(ARG1, &path_addr);
	argint(ARG2, &flags);
	argint(ARG3, &mode);

	char path[PATH_MAX] = {0};
	int ret = argstr(ARG1, path, PATH_MAX);
	if (ret < 0)
		return ret;

	// LOG_DEBUG("dirfd: %d path: %s flags: 0x%x mode: %d", dirfd, path,
	// 	  (uint) flags, mode);
	return openat(dirfd, path, flags);
}

uint64 sys_exec()
{
	char path[PATH_MAX] = {0};
	uint64 uargv;
	uint64 uenvp;
	char (*kargv)[PATH_MAX] = kmalloc((uint64) EXEC_MAX_ARGS * PATH_MAX);
	int argc = 0;
	int ret;

	if (kargv == 0)
		return -ENOMEM;

	ret = argstr(ARG0, path, PATH_MAX);
	if (ret < 0) {
		kmfree(kargv);
		return ret;
	}
	argaddr(ARG1, &uargv);
	argaddr(ARG2, &uenvp);

	// if (uenvp != 0) {
	// 	kfree(kargv);
	// 	return -1;
	// }

	struct Process *p = get_proc();

	if (uargv == 0) {
		strncpy(kargv[0], path, PATH_MAX);
		kargv[0][PATH_MAX - 1] = '\0';
		argc = 1;
		ret = execve_kernel(path, kargv, argc);
		kmfree(kargv);
		return ret < 0 ? ret : argc;
	}

	for (argc = 0; argc < EXEC_MAX_ARGS; argc++) {
		uint64 uargp;

		if (copyin(p->pagetable, (char *) &uargp,
			   uargv + (argc * sizeof(uint64)),
			   sizeof(uint64)) < 0) {
			kmfree(kargv);
			return -EFAULT;
		}

		if (uargp == 0)
			break;
		ret =
		    fetch_user_str(p->pagetable, kargv[argc], uargp, PATH_MAX);
		if (ret < 0) {
			kmfree(kargv);
			return ret == -ENAMETOOLONG ? -E2BIG : ret;
		}
	}

	if (argc == 0 || argc >= EXEC_MAX_ARGS) {
		kmfree(kargv);
		return argc == 0 ? -EINVAL : -E2BIG;
	}

	ret = execve_kernel(path, kargv, argc);
	kmfree(kargv);
	return ret < 0 ? ret : argc;
}

uint64 sys_getcwd()
{
	uint64 buf;
	int size;

	argaddr(ARG0, &buf);
	argint(ARG1, &size);

	if (size <= 0)
		return -EINVAL;
	if (buf == 0)
		return -EFAULT;

	struct Process *p = get_proc();
	int len = strlen(p->cwd) + 1;
	LOG_DEBUG("sys_getcwd: pid=%d cwd=\"%s\"", p->pid, p->cwd);
	if (len > size)
		return -ERANGE;

	if (copyout(p->pagetable, (char *) buf, (uint64) p->cwd, len) < 0)
		return -EFAULT;

	return buf;
}

uint64 sys_utimensat()
{
	char path[PATH_MAX];
	uint64 path_addr;
	uint64 times_addr;
	int dirfd, flags;
	struct timespec times[2];
	struct timespec *tp = 0;
	uint64 now;
	int ret;

	argint(ARG0, &dirfd);
	argaddr(ARG1, &path_addr);
	argaddr(ARG2, &times_addr);
	argint(ARG3, &flags);

	if (path_addr != 0) {
		ret = argstr(ARG1, path, PATH_MAX);
		if (ret < 0)
			return ret;
	}

	if (times_addr != 0) {
		if (copyin(get_proc()->pagetable, (char *) times, times_addr,
			   sizeof(times)) < 0)
			return -EFAULT;
		tp = times;
	}
	now = arch_read_time_us() / 1000000;
	return (uint64) utimensat(dirfd, path_addr ? path : 0, tp, flags, now);
}

uint64 sys_chdir()
{
	char path[PATH_MAX];
	int ret = argstr(ARG0, path, PATH_MAX);
	if (ret < 0)
		return ret;
	if (path[0] == '\0')
		return -ENOENT;

	struct Process *p = get_proc();
	char fullpath[PATH_MAX];
	vfs_make_absolute_path(fullpath, path);
	LOG_DEBUG("sys_chdir: path=\"%s\" fullpath=\"%s\" old_cwd=\"%s\"", path,
		  fullpath, p->cwd);

	if (strcmp(fullpath, "/") == 0) {
		strncpy(p->cwd, fullpath, PATH_MAX);
		p->cwd[PATH_MAX - 1] = '\0';
		return 0;
	}

	struct vfs_inode *node = vfs_lookup_at(vfs_root, fullpath);
	if (node != 0 && node->type == VFS_DIR) {
		strncpy(p->cwd, fullpath, PATH_MAX);
		p->cwd[PATH_MAX - 1] = '\0';
		vfs_iput(node);
		return 0;
	}

	ret = node == 0 ? -ENOENT : -ENOTDIR;
	if (node != 0)
		vfs_iput(node);
	return ret;
}

uint64 sys_mkdirat()
{
	int dirfd;
	int mode;
	char path[PATH_MAX];

	argint(ARG0, &dirfd);
	argint(ARG2, &mode);
	int ret = argstr(ARG1, path, PATH_MAX);
	if (ret < 0)
		return ret;

	return mkdirat(dirfd, path, mode);
}

uint64 sys_unlinkat()
{
	int dirfd;
	int flags;
	char path[PATH_MAX];

	argint(ARG0, &dirfd);
	argint(ARG2, &flags);

	int ret = argstr(ARG1, path, PATH_MAX);
	if (ret < 0)
		return ret;
	return unlinkat(dirfd, path, flags);
}

uint64 sys_linkat()
{
	LOG_ERROR("sys_linkat: not implemented");
	return -ENOSYS;
}

// On success, the number of bytes read is returned.  On end of directory, 0 is
// returned.  On error, -1
uint64 sys_getdents64()
{
	int fd;
	char *buf;
	int count;

	argint(ARG0, &fd);
	argaddr(ARG1, (uint64 *) &buf);
	argint(ARG2, &count);

	if (count < 0) {
		LOG_DEBUG("sys_getdents64: count < 0");
		return -EINVAL;
	}

	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES) {
		LOG_DEBUG("sys_getdents64: file %d not open", fd);
		return -EBADF;
	}

	struct file *file = get_proc()->ofile[fd];
	uint64 used = 0;
	if (file == 0)
		return -EBADF;
	if (file->node == 0 || file->node->type != VFS_DIR)
		return -ENOTDIR;

	if (file == 0 || file->node == 0 || file->node->default_f_ops == 0 ||
	    file->node->default_f_ops->readdir == 0) {
		LOG_DEBUG("sys_getdents64: file %d had failed", fd);
		return -ENOTDIR;
	}

	while (1) {
		struct vfs_dirent de;
		uint64 old_off = file->offset;
		int r = file->node->default_f_ops->readdir(file, &de);
		if (r == 0) {
			if (used != 0)
				return used;
			return 0;
		}
		if (r < 0) {
			LOG_DEBUG("sys_getdents64: readdir failed");
			return used ? (int64) used : (r == -1 ? -EIO : r);
		}

		struct linux_dirent64 *dirent;
		if ((dirent = kmalloc(256)) == 0) {
			LOG_DEBUG("sys_getdents64: kmalloc failed");
			return used ? (int64) used : -ENOMEM;
		}
		memset(dirent, 0, 256);

		dirent->d_ino = de.ino;
		switch (de.type) {
		case VFS_DIR:
			dirent->d_type = 4;
			break; // DT_DIR
		case VFS_DEV:
			dirent->d_type = 2;
			break; // DT_CHR
		default:
			dirent->d_type = 8;
			break; // DT_REG
		}
		strcpy(dirent->d_name, de.name);
		dirent->d_reclen = ALIGN_UP(19 + strlen(dirent->d_name) + 1, 8);
		dirent->d_off = file->offset;

		used += dirent->d_reclen;
		if (used > count) {
			used -= dirent->d_reclen;
			file->offset = old_off;
			kmfree(dirent);
			if (used == 0)
				return -EINVAL;
			break;
		}

		if (copyout(get_proc()->pagetable,
			    (char *) (buf + used - dirent->d_reclen),
			    (uint64) dirent, dirent->d_reclen) < 0) {
			used -= dirent->d_reclen;
			kmfree(dirent);
			return used ? (int64) used : -EFAULT;
		}

		kmfree(dirent);
	}

	return used;
}

uint64 sys_pipe2()
{
	int fd[2] = {-1, -1};
	uint64 fdaddr;
	int flags;
	struct file *read;
	struct file *write;
	int ret = -EMFILE;

	argaddr(ARG0, &fdaddr);
	argint(ARG1, &flags);

	if (flags != 0) {
		LOG_ERROR("pipe2: flags not supported");
		return -EINVAL;
	}

	struct Process *p = get_proc();
	int alloc_ret = pipe_alloc(&read, &write);
	if (alloc_ret < 0) {
		LOG_ERROR("pipe_alloc failed");
		return alloc_ret;
	}

	if ((fd[0] = alloc_fd(p, read)) < 0 ||
	    (fd[1] = alloc_fd(p, write)) < 0) {
		goto fail;
	}

	if (copyout(p->pagetable, (char *) fdaddr, (uint64) fd,
		    sizeof(int) * 2) < 0) {
		LOG_ERROR("copyout failed");
		ret = -EFAULT;
		goto fail;
	}

	return 0;

fail:
	acquire(&p->lock);

	if (fd[0] >= 0)
		p->ofile[fd[0]] = 0;
	if (fd[1] >= 0)
		p->ofile[fd[1]] = 0;

	release(&p->lock);

	fileclose(read);
	fileclose(write);

	return ret;
}

uint64 sys_lseek()
{
	int fd;
	uint64 off_raw;
	int whence;

	argint(ARG0, &fd);
	argaddr(ARG1, &off_raw);
	argint(ARG2, &whence);

	struct Process *p = get_proc();
	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES || p->ofile[fd] == 0)
		return -EBADF;

	struct file *f = p->ofile[fd];
	if (f->type == FILE_PIPE || (f->node && f->node->type == VFS_DEV))
		return -ESPIPE;
	int64 off = (int64) off_raw;
	int64 next;

	acquiresleep(&f->sleeplock);
	if (whence == SEEK_SET) {
		next = off;
	} else if (whence == SEEK_CUR) {
		next = (int64) f->offset + off;
	} else if (whence == SEEK_END) {
		if (f->node == 0) {
			releasesleep(&f->sleeplock);
			return -EINVAL;
		}
		next = (int64) f->node->size + off;
	} else {
		releasesleep(&f->sleeplock);
		return -EINVAL;
	}

	if (next < 0) {
		releasesleep(&f->sleeplock);
		return -EINVAL;
	}

	f->offset = (uint64) next;
	releasesleep(&f->sleeplock);
	return next;
}

/* Placeholder until Linux statx metadata retrieval is implemented. */
uint64 sys_statx()
{
	return -ENOSYS;
}

uint64 sys_newfstatat()
{
	int dirfd;
	uint64 path_addr;
	uint64 st_ptr;
	int flags;

	argint(ARG0, &dirfd);
	argaddr(ARG1, &path_addr);
	argaddr(ARG2, &st_ptr);
	argint(ARG3, &flags);

	if (st_ptr == 0)
		return -EFAULT;

	char path[PATH_MAX];
	int path_ret = argstr(ARG1, path, PATH_MAX);
	if (path_ret < 0)
		return path_ret;
	if (!path[0])
		return -ENOENT;

	// Minimal read-only implementation. flags such as AT_SYMLINK_NOFOLLOW
	// are ignored because symlinks are not supported yet.
	struct open_path open_path;
	int ret = resolve_open_path(dirfd, path, &open_path);
	if (ret < 0)
		return ret;
	struct vfs_inode *node = vfs_lookup_at(open_path.start, open_path.path);
	if (!node)
		return -ENOENT;
	ret = inode_stat_to_user(node, st_ptr);
	vfs_iput(node);

	(void) flags;
	return ret;
}

uint64 sys_mmap()
{
	uint64 addr;
	uint64 len;
	int prot;
	int flags;
	int fd;
	uint64 offset;

	argaddr(ARG0, &addr);
	argaddr(ARG1, &len);
	argint(ARG2, &prot);
	argint(ARG3, &flags);
	argint(ARG4, &fd);
	argaddr(ARG5, &offset);

	return do_mmap(addr, len, prot, flags, fd, offset);
}

uint64 sys_munmap()
{
	uint64 addr;
	uint64 len;

	argaddr(ARG0, &addr);
	argaddr(ARG1, &len);

	return do_munmap(addr, len);
}

uint64 sys_ioctl()
{
	LOG_ERROR("sys_ioctl: not implemented");
	return -ENOSYS;
}

static struct spinlock poll_lock;
static char poll_chan;
static uint64 poll_seq;

void poll_init(void)
{
	initlock(&poll_lock, "poll");
}

void poll_notify(void)
{
	acquire(&poll_lock);
	poll_seq++;
	wakeup(&poll_chan);
	release(&poll_lock);
}

void poll_timer_tick(void)
{
	acquire(&poll_lock);
	wakeup(&poll_chan);
	release(&poll_lock);
}

// Caller holds p->lock, which also serializes the transition to sleep.
void poll_interrupt(struct Process *p)
{
	if (p->state == SLEEPING && p->chan == &poll_chan && signal_pending(p))
		p->state = RUNNABLE;
}

static short poll_fd_events(struct Process *p, const struct pollfd *fd)
{
	if (fd->fd < 0)
		return 0;
	if (fd->fd >= PROCESS_MAX_OPEN_FILES || !p->ofile[fd->fd])
		return POLLNVAL;

	struct file *file = p->ofile[fd->fd];
	if (file->type != FILE_PIPE)
		return fd->events & (POLLIN | POLLOUT);

	struct pipe *pi = file->pipe;
	short events = 0;
	acquire(&pi->lock);
	if (file->readable) {
		if (pi->nread != pi->nwrite)
			events |= POLLIN;
		if (!pi->writable)
			events |= POLLHUP;
	}
	if (file->writable) {
		if (pi->nwrite - pi->nread < PIPE_BUF_SIZE)
			events |= POLLOUT;
		if (!pi->readable)
			events |= POLLERR;
	}
	release(&pi->lock);

	return events & (fd->events | POLLERR | POLLHUP);
}

uint64 sys_ppoll()
{
	uint64 addr_pollfd;
	uint64 addr_timespec;
	uint64 sigmask;
	int nfds;

	argaddr(ARG0, &addr_pollfd);
	argint(ARG1, &nfds);
	argaddr(ARG2, &addr_timespec);
	argaddr(ARG3, &sigmask);

	if (nfds < 0 || nfds > PROCESS_MAX_OPEN_FILES)
		return -EINVAL;
	if (nfds && !addr_pollfd)
		return -EFAULT;
	if (sigmask)
		return -ENOSYS;

	struct Process *p = get_proc();
	pagetable_t pagetable = p->pagetable;
	uint64 deadline = 0;
	if (addr_timespec) {
		struct timespec timeout;
		if (copyin(pagetable, (char *) &timeout, addr_timespec,
			   sizeof(timeout)) < 0)
			return -EFAULT;
		if (!timespec_valid_duration(&timeout))
			return -EINVAL;

		// Round up so positive sub-microsecond waits stay positive.
		uint64 fraction_us = (timeout.tv_nsec + 999) / 1000;
		uint64 seconds = (uint64) timeout.tv_sec;
		uint64 now = arch_read_time_us();
		uint64 remaining = ~0ULL - now;
		deadline = ~0ULL;
		if (fraction_us <= remaining &&
		    seconds <= (remaining - fraction_us) / 1000000ULL)
			deadline = now + (seconds * 1000000ULL) + fraction_us;
	}

	struct pollfd *fds = 0;
	if (nfds) {
		int bytes = nfds * sizeof(*fds);
		fds = kmalloc(bytes);
		if (!fds)
			return -ENOMEM;
		if (copyin(pagetable, (char *) fds, addr_pollfd, bytes) < 0) {
			kmfree(fds);
			return -EFAULT;
		}
	}

	int ready;
	for (;;) {
		acquire(&poll_lock);
		uint64 seq = poll_seq;
		release(&poll_lock);

		// Pipe notifications take pipe->lock before poll_lock.
		ready = 0;
		for (int i = 0; i < nfds; i++) {
			fds[i].revents = poll_fd_events(p, &fds[i]);
			if (fds[i].revents)
				ready++;
		}
		if (ready)
			break;

		acquire(&poll_lock);
		if (addr_timespec && arch_read_time_us() >= deadline) {
			release(&poll_lock);
			break;
		}
		if (seq != poll_seq) {
			release(&poll_lock);
			continue;
		}

		// Keep p->lock from the signal check through sleep
		// registration.
		acquire(&p->lock);
		release(&poll_lock);
		if (signal_pending(p)) {
			release(&p->lock);
			ready = -EINTR;
			break;
		}
		sleep(&poll_chan, &p->lock);
		release(&p->lock);
	}

	if (ready >= 0) {
		for (int i = 0; i < nfds; i++) {
			uint64 addr =
			    addr_pollfd + (i * sizeof(*fds)) +
			    __builtin_offsetof(struct pollfd, revents);
			if (copyout(pagetable, (char *) addr,
				    (uint64) &fds[i].revents,
				    sizeof(fds[i].revents)) < 0) {
				ready = -EFAULT;
				break;
			}
		}
	}
	kmfree(fds);
	return ready;
}

uint64 sys_mount()
{
	// char source[PATH_MAX];
	// char target[PATH_MAX];
	// char filesystem_type[PATH_MAX];
	// uint64 mountflags;
	// void *data;
	//
	// argstr(ARG0, source, PATH_MAX);
	// argstr(ARG1, target, PATH_MAX);
	// argstr(ARG2, filesystem_type, PATH_MAX);
	// argaddr(ARG3, &mountflags);
	// argaddr(ARG4, data);
	// LOG_DEBUG("args: %s %s %s 0x%x %p", source, target, filesystem_type,
	// 	  mountflags, data);
	//
	// if (mountflags != 0 || data != 0) {
	// 	LOG_WARN("sys_mount: mount flags or data not supported");
	// 	return -EINVAL;
	// }
	// struct vfs_inode *inode = vfs_namei(source);
	// if (!inode) {
	// 	LOG_WARN("sys_mount: source %s does not exist", source);
	// 	return -ENOENT;
	// }
	//
	// if (vfs_mount_fs(source, inode) < 0) {
	// 	LOG_WARN("sys_mount: mount failed");
	// 	return -EOPNOTSUPP;
	// }

	// return 0;
	LOG_ERROR("sys_mount: not implemented");
	return -ENOSYS;
}

uint64 sys_umount2()
{
	// return 0;
	LOG_ERROR("sys_umount2: not implemented");
	return -ENOSYS;
}

uint64 sys_dup3()
{
	int oldfd;
	int newfd;
	int flags;

	argint(ARG0, &oldfd);
	argint(ARG1, &newfd);
	argint(ARG2, &flags);

	struct Process *proc = get_proc();
	if (oldfd < 0 || oldfd >= PROCESS_MAX_OPEN_FILES ||
	    proc->ofile[oldfd] == 0) {
		LOG_WARN("sys_dup3: oldfd=%d is not valid", oldfd);
		return -EBADF;
	}
	if (newfd < 0 || newfd >= PROCESS_MAX_OPEN_FILES) {
		LOG_WARN("sys_dup3: newfd=%d is not valid", newfd);
		return -EBADF;
	}

	if (newfd == oldfd) {
		LOG_WARN("sys_dup3: newfd=%d is the same as oldfd=%d", newfd,
			 oldfd);
		return -EINVAL;
	}

	if (flags != 0) {
		LOG_WARN("sys_dup3: flags=%d is not supported", flags);
		return -EINVAL;
	}

	acquire(&proc->lock);
	if (newfd >= proc->limits.nofile.rlim_cur) {
		release(&proc->lock);
		return -EBADF;
	}
	struct file *oldfile = proc->ofile[oldfd];
	struct file *newfile = proc->ofile[newfd];

	if (newfile == oldfile) {
		release(&proc->lock);
		return newfd;
	}

	acquire(&ftable_lock);
	oldfile->ref_count++;
	release(&ftable_lock);

	if (newfile != 0) {
		proc->ofile[newfd] = 0;
	}
	proc->ofile[newfd] = oldfile;
	release(&proc->lock);

	if (newfile != 0) {
		fileclose(newfile);
	}

	return newfd;
}

/* fcntl command numbers (Linux generic ABI) */
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC 1

/**
 * sys_fcntl - syscall 25 (fcntl)
 *
 * Minimal set for musl/busybox: dup a fd (F_DUPFD / F_DUPFD_CLOEXEC, the
 * latter's CLOEXEC flag is not tracked), read/write the FD_CLOEXEC flag
 * (F_GETFD/F_SETFD, accepted but not tracked) and read the access flags
 * (F_GETFL). Non-blocking etc. (F_SETFL) is accepted and ignored.
 * */
uint64 sys_fcntl()
{
	int fd;
	int cmd;
	int arg;

	argint(ARG0, &fd);
	argint(ARG1, &cmd);
	argint(ARG2, &arg);

	if (fd < 0 || fd >= PROCESS_MAX_OPEN_FILES ||
	    get_proc()->ofile[fd] == 0)
		return -EBADF;

	switch (cmd) {
	case F_DUPFD:
	case F_DUPFD_CLOEXEC:
		/* dup to the lowest free fd >= arg */
		if (arg < 0 || arg >= PROCESS_MAX_OPEN_FILES)
			return -EINVAL;
		return (uint64) dup_from(fd, arg);
	case F_GETFD:
		/* no FD_CLOEXEC tracking */
		return 0;
	case F_SETFD:
		/* accept and ignore FD_CLOEXEC */
		return 0;
	case F_GETFL: {
		struct file *file = get_proc()->ofile[fd];
		if (file == 0)
			return -EBADF;
		int flags = file->readable && file->writable ? O_RDWR
			    : file->writable		     ? O_WRONLY
							     : O_RDONLY;
		if (file->append)
			flags |= O_APPEND;
		return flags;
	}
	case F_SETFL:
		/* accept flags (e.g. O_NONBLOCK), ignore */
		return 0;
	default:
		return -EINVAL;
	}
}

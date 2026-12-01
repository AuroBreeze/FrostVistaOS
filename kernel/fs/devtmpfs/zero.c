#include "kernel/fs.h"
#include "kernel/string.h"

static int devtmpfs_zero_read(struct file *f, uint8 *buffer, uint32 size)
{
	(void) f;
	memset(buffer, 0, size);
	return size;
}

static int devtmpfs_zero_write(struct file *f, uint8 *buffer, uint32 size)
{
	(void) f;
	(void) buffer;
	return size;
}

struct vfs_file_ops zero_ops = {
    .read = devtmpfs_zero_read,
    .write = devtmpfs_zero_write,
};

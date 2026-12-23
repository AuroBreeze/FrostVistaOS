#include "kernel/fs.h"
#include "kernel/string.h"
#include "procfs.h"

static int procfs_version_read(struct file *f, uint8 *buffer, uint32 size)
{
	const char *text = PROCFS_VERSION_STR;
	uint64 len = strlen(text);
	uint64 off = f->offset;

	if (off >= len)
		return 0;

	uint64 n = len - off;
	if (n > size)
		n = size;

	memmove(buffer, text + off, n);
	return (int) n;
}

struct vfs_file_ops procfs_version_ops = {
    .read = procfs_version_read,
};

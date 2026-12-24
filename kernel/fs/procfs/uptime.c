#include "kernel/fs.h"
#include "kernel/string.h"
#include "kernel/arch/timer.h"
#include "procfs.h"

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

static int procfs_uptime_text(char *buf, int cap)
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

/* Snapshot the uptime text on the first read so that a multi-read
 * session sees one consistent string even if the clock advances. */
static char procfs_uptime_snapshot[PROCFS_UPTIME_MAX];
static int procfs_uptime_len;

static int procfs_uptime_read(struct file *f, uint8 *buffer, uint32 size)
{
	uint64 off = f->offset;

	if (off == 0)
		procfs_uptime_len =
		    procfs_uptime_text(procfs_uptime_snapshot,
				       (int) sizeof(procfs_uptime_snapshot));

	if (off >= (uint64) procfs_uptime_len)
		return 0;

	uint64 n = (uint64) procfs_uptime_len - off;
	if (n > size)
		n = size;

	memmove(buffer, procfs_uptime_snapshot + off, n);
	return (int) n;
}

struct vfs_file_ops procfs_uptime_ops = {
    .read = procfs_uptime_read,
};

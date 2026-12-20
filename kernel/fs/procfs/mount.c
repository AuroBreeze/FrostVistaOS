
#include "kernel/defs.h"
#include "kernel/string.h"
#define LOG_MODULE "PROCFS"

#include "kernel/arch/mm.h"
#include "kernel/fs.h"
#include "kernel/log.h"
#include "procfs.h"

extern struct vfs_inode *vfs_root;

static struct procfs_dir_entry proc_root_dir = {0};
static struct procfs_inode proc_root_inode = {0};
static struct super_block sb = {0};
struct vfs_inode proc_root = {0};

static int procfs_inited = 0;
static int procfs_root_mounted = 0;
static int procfs_mounted = 0;

static struct procfs_dir_entry version_entry = {0};
static struct procfs_inode     version_inode = {0};

static struct procfs_dir_entry uptime_entry = {0};
static struct procfs_inode     uptime_inode = {0};

static void procfs_init(void)
{
	if (procfs_inited) {
		return;
	}

	proc_root_dir.child = 0;
	proc_root_dir.next = 0;
	proc_root_dir.inode = &proc_root_inode;

	memset(&proc_root, 0, sizeof(proc_root));
	proc_root.type = VFS_DIR;
	proc_root.ino = PROCFS_ROOT_INO;
	proc_root.nlinks = 1;
	proc_root.count = 1;
	proc_root.dev = PROCFS_DEV;
	proc_root.sb = &sb;
	proc_root.ops = procfs_get_vfs_inode_ops();
	proc_root.default_f_ops = procfs_get_vfs_file_ops();
	proc_root.private_data = &proc_root_inode;
	proc_root.size = 0;
	initsleeplock(&proc_root.lock, "proc_root");
	strcpy(proc_root.name, "proc");

	proc_root_inode.type = VFS_DIR;
	proc_root_inode.nlinks = 1;
	proc_root_inode.ino = PROCFS_ROOT_INO;
	proc_root_inode.dir = &proc_root_dir;
	proc_root_inode.size = 0;
	proc_root_dir.inode = &proc_root_inode;

	sb.root = &proc_root;
	sb.dev = PROCFS_DEV;
	sb.block_size = PGSIZE;
	sb.magic = PROCFS_MAGIC;
	sb.private_data = &proc_root_dir;
	sb.ops = procfs_get_vfs_superblock_ops();

	// procfs_init fully prepares the static root/superblock; with the
	// vfs_root = procfs_root() integration, procfs_mount_root() is no longer
	// called, so mark the root as mounted here.
	procfs_root_mounted = 1;


	version_entry.inode = &version_inode;
	strcpy(version_entry.name, "version");
	version_entry.type = VFS_FILE;
	version_entry.next = 0;
	version_entry.child = 0;
	proc_root_dir.child = &version_entry;

	version_inode.type  = VFS_FILE;
	version_inode.ino   = 2;
	version_inode.nlinks = 1;
	version_inode.kind  = PROCFS_KIND_VERSION;
	version_inode.size  = strlen(PROCFS_VERSION_STR);

    uptime_entry.inode = &uptime_inode;
    strcpy(uptime_entry.name, "uptime");
    uptime_entry.type = VFS_FILE;
    uptime_entry.next = 0;
    uptime_entry.child = 0;
    version_entry.next = &uptime_entry;

    uptime_inode.type = VFS_FILE;
    uptime_inode.ino = 3;
    uptime_inode.nlinks = 1;
    uptime_inode.kind = PROCFS_KIND_UPTIME;
    uptime_inode.size = 64;
    procfs_inited = 1;
}

int procfs_mount_root()
{
	if (!procfs_inited) {
		procfs_init();
	}
	if (procfs_root_mounted) {
		LOG_WARN("procfs already mounted");
		return -1;
	}

	procfs_root_mounted = 1;

	// FIXME: An unconditional replacement occurs within `vfs_init`, leading
	// to an icache inode leak. Since the implementation and testing of
	// `procfs` are still ongoing—and the plan is to formally integrate with
	// the VFS and discontinue the use of the `early_root` node—the eventual
	// approach should be to remove `early_root` and establish `procfs` as
	// the initial `vfs_root`.
	// However, it is important to note that the `vfs_root` will still need
	// to be replaced later when the disk based filesystem is mounted care
	// must be taken during this process to avoid icache inode leaks.
	vfs_root = procfs_fill_vfs_inode(PROCFS_ROOT_INO, &proc_root_inode, VFS_DIR);

	return 0;
}

struct procfs_dir_entry *procfs_get_root_dir_entry()
{
	if (!procfs_root_mounted) {
		return 0;
	}

	return &proc_root_dir;
}

struct vfs_inode *procfs_root()
{
	if (!procfs_inited) {
		procfs_init();
	}

	return &proc_root;
}

struct super_block *procfs_get_root_sb()
{
	if (!procfs_root_mounted) {
		return 0;
	}
	return &sb;
}

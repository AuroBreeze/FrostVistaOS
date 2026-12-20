# Filesystem feature and root filesystem selection.
#
# Consumes:
#   FS_LIST, ROOTFS, DISK_IMG, EXT4_IMG
#
# Produces:
#   FS_CFLAGS, ROOTFS_CFLAGS, ROOTFS_IMG, ROOTFS_DEPS

# ROOTFS is the boot-time root filesystem and must always be one of the
# enabled filesystems. Auto-include it in FS_LIST so callers only need to list
# the additional filesystems, e.g. ROOTFS=easyfs FS_LIST="ext4 devtmpfs".
# `override` is required: FS_LIST is a command-line variable, and plain +=
# would be ignored for command-line variables.
ifeq ($(filter $(ROOTFS),$(FS_LIST)),)
  override FS_LIST += $(ROOTFS)
endif

# Select the boot-time root filesystem path.
# easyfs keeps the local generated disk workflow; ext4 uses the contest image.

KNOWN_FS := easyfs ext4 devtmpfs tmpfs procfs
UNKNOWN_FS := $(filter-out $(KNOWN_FS),$(FS_LIST))

ifneq ($(UNKNOWN_FS),)
  $(error Unsupported FS_LIST entries: $(UNKNOWN_FS). Known: $(KNOWN_FS))
endif

ifneq ($(filter $(ROOTFS),$(FS_LIST)),)
else
  $(error ROOTFS=$(ROOTFS) must be included in FS_LIST=$(FS_LIST))
endif

ifneq ($(filter easyfs,$(FS_LIST)),)
  FS_CFLAGS += -DCONFIG_FS_EASYFS
endif

ifneq ($(filter ext4,$(FS_LIST)),)
  FS_CFLAGS += -DCONFIG_FS_EXT4
endif

ifneq ($(filter devtmpfs,$(FS_LIST)),)
  FS_CFLAGS += -DCONFIG_FS_DEVTMPFS
endif

ifneq ($(filter tmpfs,$(FS_LIST)),)
  FS_CFLAGS += -DCONFIG_FS_TMPFS
endif

ifneq ($(filter procfs,$(FS_LIST)),)
  FS_CFLAGS += -DCONFIG_FS_PROCFS
endif

ifeq ($(ROOTFS), easyfs)
  ROOTFS_CFLAGS := -DROOTFS_EASYFS
  ROOTFS_IMG := $(DISK_IMG)
  ROOTFS_DEPS := $(DISK_IMG)
else ifeq ($(ROOTFS), ext4)
  ROOTFS_CFLAGS := -DROOTFS_EXT4
  ROOTFS_IMG := $(EXT4_IMG)
  ROOTFS_DEPS :=
else ifeq ($(ROOTFS), tmpfs)
  ROOTFS_CFLAGS := -DROOTFS_TMPFS
  ROOTFS_IMG :=
  ROOTFS_DEPS :=
else
  $(error Unsupported ROOTFS=$(ROOTFS). Use ROOTFS=easyfs or ROOTFS=ext4)
endif

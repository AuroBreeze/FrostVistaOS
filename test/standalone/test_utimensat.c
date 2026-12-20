#include "user/user.h"
#include "user/libtest.h"
#include "asm/user.h"

#define TEST_NAME "utimensat"
#define SYS_utimensat 88

#define UTIME_NOW  1073741823L
#define UTIME_OMIT 1073741822L

#define CHECK(expr) TEST_ASSERT(expr, TEST_NAME, #expr)

struct linux_stat_user {
    uint64 st_dev;
    uint64 st_ino;
    uint32 st_mode;
    uint32 st_nlink;
    uint32 st_uid;
    uint32 st_gid;
    uint64 st_rdev;
    uint64 __pad1;
    int64  st_size;
    int    st_blksize;
    int    __pad2;
    int64  st_blocks;
    int64  st_atime_sec;
    int64  st_atime_nsec;
    int64  st_mtime_sec;
    int64  st_mtime_nsec;
    int64  st_ctime_sec;
    int64  st_ctime_nsec;
    uint32 __unused[2];
};

static long fstat_syscall(int fd, struct linux_stat_user *st)
{
    return arch_user_syscall3(SYS_fstat, fd, (long) st, 0);
}

static void test_explicit_times(void)
{
    TEST_START("utimensat_explicit_times");

    int fd = open("/ut_a", O_WRONLY | O_CREAT | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);

    struct linux_timespec t[2];
    t[0].tv_sec = 1111;
    t[0].tv_nsec = 123456789;
    t[1].tv_sec = 2222;
    t[1].tv_nsec = 987654321;

    CHECK(utimensat(AT_FDCWD, "/ut_a", t, 0) == 0);

    fd = open("/ut_a", O_RDONLY);
    CHECK(fd >= 0);

    struct linux_stat_user st = {0};
    CHECK(fstat_syscall(fd, &st) == 0);
    CHECK(st.st_atime_sec == 1111);
    CHECK(st.st_atime_nsec == 123456789);
    CHECK(st.st_mtime_sec == 2222);
    CHECK(st.st_mtime_nsec == 987654321);
    close(fd);
}

static void test_null_times(void)
{
    TEST_START("utimensat_null_times");

    struct linux_timespec nowts;
    clock_gettime(0, &nowts);
    int64 now_sec = (int64) nowts.tv_sec;

    CHECK(utimensat(AT_FDCWD, "/ut_a", 0, 0) == 0);

    int fd = open("/ut_a", O_RDONLY);
    CHECK(fd >= 0);

    struct linux_stat_user st = {0};
    CHECK(fstat_syscall(fd, &st) == 0);
    CHECK(st.st_atime_sec >= now_sec - 1 && st.st_atime_sec <= now_sec + 1);
    CHECK(st.st_mtime_sec >= now_sec - 1 && st.st_mtime_sec <= now_sec + 1);
    close(fd);
}

static void test_omit(void)
{
    TEST_START("utimensat_omit");

    struct linux_timespec t[2];
    t[0].tv_sec = 3333;
    t[0].tv_nsec = 111111111;
    t[1].tv_sec = 4444;
    t[1].tv_nsec = 0;
    CHECK(utimensat(AT_FDCWD, "/ut_a", t, 0) == 0);

    t[0].tv_sec = 0;
    t[0].tv_nsec = UTIME_OMIT;
    t[1].tv_sec = 5555;
    t[1].tv_nsec = 0;
    CHECK(utimensat(AT_FDCWD, "/ut_a", t, 0) == 0);

    int fd = open("/ut_a", O_RDONLY);
    CHECK(fd >= 0);

    struct linux_stat_user st = {0};
    CHECK(fstat_syscall(fd, &st) == 0);
    CHECK(st.st_atime_sec == 3333);
    CHECK(st.st_atime_nsec == 111111111);
    CHECK(st.st_mtime_sec == 5555);
    close(fd);
}

static void test_dirfd(void)
{
    TEST_START("utimensat_dirfd");

    CHECK(mkdir("/ut_dir", 0) == 0);

    int fd = open("/ut_cwd", O_WRONLY | O_CREAT | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);

    fd = open("/ut_dir/ut_inner", O_WRONLY | O_CREAT | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);

    int dirfd = open("/ut_dir", O_RDONLY);
    CHECK(dirfd >= 0);

    struct linux_timespec t[2];
    t[0].tv_sec = 6666;
    t[0].tv_nsec = 0;
    t[1].tv_sec = 7777;
    t[1].tv_nsec = 0;
    CHECK(utimensat(dirfd, "ut_inner", t, 0) == 0);

    fd = open("/ut_dir/ut_inner", O_RDONLY);
    CHECK(fd >= 0);
    struct linux_stat_user inner = {0};
    CHECK(fstat_syscall(fd, &inner) == 0);
    CHECK(inner.st_atime_sec == 6666);
    CHECK(inner.st_mtime_sec == 7777);
    close(fd);

    fd = open("/ut_cwd", O_RDONLY);
    CHECK(fd >= 0);
    struct linux_stat_user cwd = {0};
    CHECK(fstat_syscall(fd, &cwd) == 0);
    CHECK(cwd.st_atime_sec != 6666);
    CHECK(cwd.st_mtime_sec != 7777);
    close(fd);
    close(dirfd);
}

static void test_futimens(void)
{
    TEST_START("utimensat_futimens");

    int fd = open("/ut_a", O_RDONLY);
    CHECK(fd >= 0);

    struct linux_timespec t[2];
    t[0].tv_sec = 8888;
    t[0].tv_nsec = 0;
    t[1].tv_sec = 9999;
    t[1].tv_nsec = 0;
    CHECK(utimensat(fd, 0, t, 0) == 0);

    struct linux_stat_user st = {0};
    CHECK(fstat_syscall(fd, &st) == 0);
    CHECK(st.st_atime_sec == 8888);
    CHECK(st.st_mtime_sec == 9999);
    close(fd);
}

static void test_invalid_times_keeps_fd(void)
{
    TEST_START("utimensat_invalid_times_fd");

    int fd = open("/ut_a", O_RDONLY);
    CHECK(fd >= 0);

    struct linux_timespec bad[2];
    bad[0].tv_sec = 0;
    bad[0].tv_nsec = 1000000000;   /* invalid: must be < 1e9 */
    bad[1].tv_sec = 0;
    bad[1].tv_nsec = 0;

    CHECK(utimensat(fd, 0, bad, 0) == -EINVAL);

    /* the fd must still be usable after the failed call */
    struct linux_stat_user st = {0};
    CHECK(fstat_syscall(fd, &st) == 0);
    close(fd);

    /* and reopening works */
    fd = open("/ut_a", O_RDONLY);
    CHECK(fd >= 0);
    close(fd);
}

int main(int argc, char **argv)
{
    TEST_START(TEST_NAME);

    test_explicit_times();
    test_null_times();
    test_omit();
    test_dirfd();
    test_futimens();
    test_invalid_times_keeps_fd();

    TEST_PASS(TEST_NAME);
    shutdown();
    return 0;
}

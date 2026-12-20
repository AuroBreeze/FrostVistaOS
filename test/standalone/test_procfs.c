#include "user/user.h"
#include "user/libtest.h"
#include "asm/user.h"

#define TEST_NAME "procfs"
#define CHECK(expr) TEST_ASSERT(expr, TEST_NAME, #expr)

#ifndef SYS_getdents64
#define SYS_getdents64 61
#endif

static void test_mount(void)
{
    TEST_START("procfs_mount");
    int fd = open("/proc", O_RDONLY);
    CHECK(fd >= 0);
    close(fd);
}

static void test_version(void)
{
    TEST_START("procfs_version");

    int fd = open("/proc/version", O_RDONLY);
    CHECK(fd >= 0);

    char buf[64];
    int n = read(fd, buf, sizeof(buf));
    CHECK(n > 0);

    int m = read(fd, buf, sizeof(buf));
    CHECK(m == 0);

    close(fd);

    static const char expect[] = "FrostVistaOS";
    int ok = n >= 12;
    for (int i = 0; ok && i < 12; i++) {
        if (buf[i] != expect[i])
            ok = 0;
    }
    CHECK(ok);
}

static void test_readdir(void)
{
    TEST_START("procfs_readdir");

    int fd = open("/proc", O_RDONLY);
    CHECK(fd >= 0);

    char buf[512];
    int n = (int) arch_user_syscall3(SYS_getdents64, fd, (long) buf, sizeof(buf));
    CHECK(n > 0);
    close(fd);

    static const char want[] = "version";
    int found = 0;
    for (int i = 0; i + 7 <= n; i++) {
        int k = 0;
        while (k < 7 && buf[i + k] == want[k])
            k++;
        if (k == 7) {
            found = 1;
            break;
        }
    }
    CHECK(found);
}

static void test_uptime(void)
{
    TEST_START("procfs_uptime");

    int fd = open("/proc/uptime", O_RDONLY);
    CHECK(fd >= 0);

    char buf[64];
    int n = read(fd, buf, sizeof(buf));
    CHECK(n > 0);
    close(fd);

    int has_digit = 0;
    int has_space = 0;
    for (int i = 0; i < n; i++) {
        if (buf[i] >= '0' && buf[i] <= '9')
            has_digit = 1;
        if (buf[i] == ' ')
            has_space = 1;
    }
    CHECK(has_digit);
    CHECK(has_space);
}

int main(int argc, char **argv)
{
    TEST_START(TEST_NAME);

    test_mount();
    test_version();
    test_readdir();
    test_uptime();

    TEST_PASS(TEST_NAME);
    shutdown();
    return 0;
}

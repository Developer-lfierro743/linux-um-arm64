// SPDX-License-Identifier: GPL-2.0
/* ASL Secure HostFS RC2 regression probe. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT "/shared"
#define SAMPLE ROOT "/test.txt"
#define EXPECTED "ASL HostFS CI test\n"

static void fail(const char *message)
{
    fprintf(stderr, "HOSTFS FAIL: %s (errno=%d)\n",
            message, errno);
    fflush(stderr);
    exit(EXIT_FAILURE);
}

static void passed(const char *message)
{
    printf("HOSTFS PASS: %s\n", message);
    fflush(stdout);
}

static void expect_ro(int result, const char *message)
{
    if (result != -1 || errno != EROFS)
        fail(message);

    passed(message);
}

int main(void)
{
    cpu_set_t mask;
    DIR *dir;
    struct dirent *entry;
    int found = 0;
    int fd;
    char buf[128] = {0};
    ssize_t n;

    CPU_ZERO(&mask);

    if (sched_getaffinity(0, sizeof(mask), &mask))
        fail("CPU affinity");

    if (CPU_COUNT(&mask) != 1)
        fail("Expected exactly one CPU");

    passed("Single CPU");

    if (mkdir(ROOT, 0755) && errno != EEXIST)
        fail("Create mountpoint");

    if (mount("none", ROOT, "hostfs", MS_RDONLY, NULL))
        fail("Mount HostFS");

    passed("Mount HostFS");

    dir = opendir(ROOT);
    if (!dir)
        fail("Open export directory");

    errno = 0;

    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, "test.txt"))
            found = 1;
    }

    if (errno)
        fail("Read directory");

    if (closedir(dir))
        fail("Close directory");

    if (!found)
        fail("Sample missing from directory listing");

    passed("Directory enumeration");

    fd = open(SAMPLE, O_RDONLY);
    if (fd < 0)
        fail("Open sample");

    n = read(fd, buf, sizeof(buf));

    if (n != (ssize_t)strlen(EXPECTED) ||
        memcmp(buf, EXPECTED, strlen(EXPECTED)))
        fail("Sample contents");

    close(fd);
    passed("Read sample");

    expect_ro(
        open(ROOT "/new.txt", O_WRONLY | O_CREAT, 0600),
        "Reject file creation"
    );

    expect_ro(
        mkdir(ROOT "/newdir", 0700),
        "Reject directory creation"
    );

    expect_ro(
        open(SAMPLE, O_WRONLY | O_APPEND),
        "Reject writable open"
    );

    expect_ro(
        chmod(SAMPLE, 0777),
        "Reject chmod"
    );

    expect_ro(
        rename(SAMPLE, ROOT "/renamed.txt"),
        "Reject rename"
    );

    expect_ro(
        unlink(SAMPLE),
        "Reject deletion"
    );

    expect_ro(
        mount(NULL, ROOT, NULL, MS_REMOUNT, NULL),
        "Reject writable remount"
    );

    if (umount(ROOT))
        fail("Unmount HostFS");

    passed("Unmount HostFS");

    printf("UML_SMP_SMOKE_OK cpus=1\n");
    printf("ASL_HOSTFS_SMOKE_OK\n");
    fflush(stdout);

    if (getpid() == 1)
        for (;;)
            pause();

    return EXIT_SUCCESS;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the real CLI without root or loop devices. Only GPT fixtures
 * may write, and only to the test directory's regular file. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#endif

enum { PART_FD = 42, GPT_FD = 43 };
static FILE *gpt;
static int synced;
static const char *fixture, *part;
static const char *const mock_part_names[] = {
    "xbl_b", "xbl_config_b", "uefi_b", "abl_b", "tz_b", "init_boot_b"
};

static char *resolve(const char *path, char *out) {
    if (!strcmp(path, "/dev/block/by-name/boot_a")) return strcpy(out, "/dev/block/sdf7");
    assert(!strcmp(path, "/dev/block/by-name/boot_b"));
    if (!strcmp(fixture, "split")) return strcpy(out, "/dev/block/sdg8");
    if (!strcmp(fixture, "alias")) return strcpy(out, "/dev/block/sdf7");
    return strcpy(out, "/dev/block/sdf8");
}

static int device(const char *path, struct stat *st) {
    st->st_mode = S_IFBLK;
    st->st_rdev = path[strlen(path) - 1];
    return 0;
}

static int open_part(const char *path, int flags) {
    if (!strcmp(path, "/dev/block/sdf")) {
        assert(!strncmp(fixture, "gpt-", 4) && flags == O_RDWR && !gpt);
        gpt = fopen("gpt.img", "r+b");
        assert(gpt);
        return GPT_FD;
    }
    const char *prefix = "/dev/block/by-name/";
    assert(flags == O_RDONLY && !strncmp(path, prefix, strlen(prefix)));
    part = path + strlen(prefix);
    size_t i = 0;
    while (i < sizeof(mock_part_names) / sizeof(mock_part_names[0]) && strcmp(mock_part_names[i], part)) i++;
    assert(i < sizeof(mock_part_names) / sizeof(mock_part_names[0]));
    if (!strcmp(fixture, "missing")) { errno = ENOENT; return -1; }
    return PART_FD;
}

static off_t part_size(void) {
    if (!strcmp(fixture, "tiny")) return 4095;
    return !strcmp(part, "tz_b") ? 4096 : 2 * 1024 * 1024;
}

static ssize_t sample(int fd, void *buf, size_t n, off_t off) {
    if (fd == GPT_FD) {
        assert(gpt && fseek(gpt, off, SEEK_SET) == 0);
        return (ssize_t)fread(buf, 1, n, gpt);
    }
    assert(fd == PART_FD && n <= 1024 * 1024 && off + (off_t)n <= part_size());
    if (!strcmp(fixture, "read-error")) { errno = EIO; return -1; }
    if (!strcmp(fixture, "short")) {
        if (off) return 0;
        memset(buf, 1, 64);
        return 64;
    }
    memset(buf, !strcmp(fixture, "erased") ? 0xff : 0, n);
    if (strcmp(fixture, "erased") && strcmp(fixture, part)) ((char *)buf)[n - 1] = 1;
    return (ssize_t)n;
}

static ssize_t write_gpt(int fd, const void *buf, size_t n, off_t off) {
    assert(fd == GPT_FD && gpt && !synced && fseek(gpt, off, SEEK_SET) == 0);
    return (ssize_t)fwrite(buf, 1, n, gpt);
}

static int sync_gpt(int fd) {
    assert(fd == GPT_FD && gpt && !synced);
    assert(fflush(gpt) == 0);
#ifdef _WIN32
    assert(_commit(_fileno(gpt)) == 0);
#else
    assert(fsync(fileno(gpt)) == 0);
#endif
    synced = 1;
    if (!strcmp(fixture, "gpt-fsync") || !strcmp(fixture, "gpt-both")) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int close_part(int fd) {
    if (fd == PART_FD) return 0;
    assert(fd == GPT_FD && gpt && synced);
    assert(fclose(gpt) == 0);
    gpt = NULL;
    if (!strcmp(fixture, "gpt-close") || !strcmp(fixture, "gpt-both")) {
        errno = EIO;
        return -1;
    }
    return 0;
}

#define realpath resolve
#define stat(path, st) device(path, st)
#define fstat(fd, st) device(part, st)
#define open open_part
#define lseek(fd, off, whence) part_size()
#define pread sample
#define pwrite write_gpt
#define fsync sync_gpt
#define close close_part
#define main tries_main
#include "../baldur-set-tries1.c"
#undef main

int main(int argc, char **argv) {
    fixture = getenv("FIXTURE");
    assert(fixture && (argc == 2 || argc == 3));
    int result = tries_main(argc, argv);
    assert(!gpt);
    return result;
}

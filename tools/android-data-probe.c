/* Disposable, read-only extent probe for a future HakiOS data backend on F2FS.
 * Allocation is through F2FS; this program never opens a raw block device. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef HAKIOS_DATA_32
#define PROBE_DIR "/data/gsi/hakios-probe"
#define PROBE_SIZE (64ULL * 1024 * 1024)
#define MAX_EXTENTS 16384
#else
#define PROBE_DIR "/data/gsi/hakios-data"
#define PROBE_SIZE (32ULL * 1024 * 1024 * 1024)
#define MAX_EXTENTS 32768
#endif
#define PROBE_FILE "data.img"
#define PROBE_BLOCK_SIZE 4096ULL
#ifndef F2FS_IOC_SET_PIN_FILE
#define F2FS_IOC_SET_PIN_FILE _IOW(0xf5, 13, uint32_t)
#define F2FS_IOC_GET_PIN_FILE _IOR(0xf5, 14, uint32_t)
#endif

static void fail(const char *msg)
{
    fprintf(stderr, "%s\n", msg);
    exit(1);
}

static void check(int result, const char *msg)
{
    if (result < 0) {
        perror(msg);
        exit(1);
    }
}

static void verify_pin(int fd)
{
    unsigned long flags = 0;
    uint32_t moved = 0;
    check(ioctl(fd, FS_IOC_GETFLAGS, &flags), "GETFLAGS");
    check(ioctl(fd, F2FS_IOC_GET_PIN_FILE, &moved), "GET_PIN_FILE");
    if (!(flags & FS_NOCOW_FL) || moved != 0)
        fail("File is unpinned or F2FS has recorded GC moves");
}

/* Hash only the already verified file extents, directly from the raw userdata
 * partition. Aligned O_DIRECT reads avoid stale page-cache aliases between
 * the mapped device, the partition and its whole UFS logical unit. */
static void digest_raw(const struct fiemap *map, uint64_t remaining)
{
    const size_t chunk = 256 * 1024;
    int raw = open("/dev/block/by-name/userdata", O_RDONLY | O_DIRECT | O_CLOEXEC);
    check(raw, "open raw userdata read-only");
    struct stat raw_st;
    uint64_t bytes = 0;
    int block_size = 0;
    check(fstat(raw, &raw_st), "raw userdata stat");
    check(ioctl(raw, BLKGETSIZE64, &bytes), "raw userdata size");
    check(ioctl(raw, BLKSSZGET, &block_size), "raw userdata block size");
    if (!S_ISBLK(raw_st.st_mode) || block_size != PROBE_BLOCK_SIZE)
        fail("Unexpected raw userdata geometry");
    for (uint32_t i = 0; i < map->fm_mapped_extents; ++i) {
        const struct fiemap_extent *e = &map->fm_extents[i];
        if (e->fe_physical > bytes || e->fe_length > bytes - e->fe_physical)
            fail("Extent exceeds raw userdata partition");
    }
    void *buffer = NULL;
    if (posix_memalign(&buffer, PROBE_BLOCK_SIZE, chunk) != 0)
        fail("Aligned allocation failed");
    int ends[2];
    check(pipe2(ends, O_CLOEXEC), "sha256 pipe");
    pid_t child = fork();
    check(child, "fork sha256sum");
    if (child == 0) {
        close(ends[1]);
        check(dup2(ends[0], STDIN_FILENO), "sha256 stdin");
        close(ends[0]);
        execl("/system/bin/sha256sum", "sha256sum", (char *)NULL);
        _exit(127);
    }
    close(ends[0]);
    for (uint32_t i = 0; i < map->fm_mapped_extents && remaining; ++i) {
        const struct fiemap_extent *e = &map->fm_extents[i];
        for (uint64_t at = 0; at < e->fe_length && remaining;) {
            uint64_t available = e->fe_length - at < remaining ? e->fe_length - at : remaining;
            size_t len = available < chunk ? (size_t)available : chunk;
            if (pread(raw, buffer, len, (off_t)(e->fe_physical + at)) != (ssize_t)len)
                fail("Short or failed direct extent read");
            size_t written = 0;
            while (written < len) {
                ssize_t n = write(ends[1], (char *)buffer + written, len - written);
                if (n <= 0)
                    fail("Failed to send extent to digest process");
                written += (size_t)n;
            }
            at += len;
            remaining -= len;
        }
    }
    if (remaining) fail("Digest range exceeds verified extent map");
    close(ends[1]);
    int status;
    check(waitpid(child, &status, 0), "wait for sha256sum");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        fail("sha256sum failed");
    free(buffer);
    close(raw);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "create") && strcmp(argv[1], "inspect") && strcmp(argv[1], "digest-raw") && strcmp(argv[1], "digest-header")))
        fail("Usage: android-data-probe create|inspect|digest-raw|digest-header");
    int create = !strcmp(argv[1], "create");
    if (create)
        check(mkdir(PROBE_DIR, 0700), "mkdir exclusive probe directory");
    int dir = open(PROBE_DIR, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    check(dir, "open probe directory");
    struct stat ds, st, dm;
    struct statfs fs;
    check(fstat(dir, &ds), "directory stat");
    check(stat("/dev/block/mapper/userdata", &dm), "userdata mapper stat");
    if (ds.st_uid != 0 || (ds.st_mode & 0777) != 0700 || !S_ISBLK(dm.st_mode) || ds.st_dev != dm.st_rdev)
        fail("Probe directory is not exclusive root-owned userdata");
    check(fstatfs(dir, &fs), "fstatfs");
    if (fs.f_type != F2FS_SUPER_MAGIC || fs.f_bsize != PROBE_BLOCK_SIZE)
        fail("Expected F2FS with 4096-byte blocks");
    int fd = openat(dir, PROBE_FILE, O_NOFOLLOW | O_CLOEXEC |
                    (create ? O_CREAT | O_EXCL | O_RDWR : O_RDONLY), 0600);
    check(fd, "open exclusive probe file");
    if (create) {
        uint32_t pin = 1;
        check(ioctl(fd, F2FS_IOC_SET_PIN_FILE, &pin), "SET_PIN_FILE");
        verify_pin(fd);
        int allocated = 0;
        for (int attempt = 0; attempt < 8; ++attempt) {
            if (fallocate(fd, 0, 0, PROBE_SIZE) == 0) {
                allocated = 1;
                break;
            }
            if (errno != EAGAIN)
                check(-1, "fallocate");
        }
        if (!allocated)
            fail("Bounded allocation retries exhausted");
        check(fsync(fd), "fsync probe");
        check(fsync(dir), "fsync directory");
    }
    verify_pin(fd);
    check(fstat(fd, &st), "file stat");
    if (!S_ISREG(st.st_mode) || st.st_uid != 0 || st.st_nlink != 1 ||
        (st.st_mode & 0777) != 0600 || st.st_dev != ds.st_dev || st.st_size != PROBE_SIZE ||
        st.st_blocks < (int64_t)(PROBE_SIZE / 512))
        fail("Probe file identity, size or allocation mismatch");
    struct fiemap *map = calloc(1, sizeof(*map) + MAX_EXTENTS * sizeof(struct fiemap_extent));
    if (!map)
        fail("Allocation failure");
    map->fm_length = PROBE_SIZE;
    map->fm_flags = FIEMAP_FLAG_SYNC;
    map->fm_extent_count = MAX_EXTENTS;
    check(ioctl(fd, FS_IOC_FIEMAP, map), "FIEMAP");
    if (!map->fm_mapped_extents || map->fm_mapped_extents > MAX_EXTENTS)
        fail("Invalid extent count");
    uint64_t cursor = 0;
    for (uint32_t i = 0; i < map->fm_mapped_extents; ++i) {
        const struct fiemap_extent *e = &map->fm_extents[i];
        /* F2FS may report DATA_ENCRYPTED on an allocated extent. Read only via the underlying device. */
        if (e->fe_flags & ~(FIEMAP_EXTENT_LAST | FIEMAP_EXTENT_DATA_ENCRYPTED | FIEMAP_EXTENT_MERGED) ||
            !e->fe_length || !e->fe_physical || e->fe_logical != cursor ||
            (e->fe_physical | e->fe_length | e->fe_logical) % PROBE_BLOCK_SIZE ||
            e->fe_length > PROBE_SIZE - cursor || e->fe_physical > UINT64_MAX - e->fe_length)
            {
            fprintf(stderr, "Invalid extent %u: flags=%#x logical=%" PRIu64 " physical=%" PRIu64 " length=%" PRIu64 "\n",
                    i, e->fe_flags, (uint64_t)e->fe_logical, (uint64_t)e->fe_physical, (uint64_t)e->fe_length);
            fail("Extent is ambiguous, incomplete, unaligned or unsupported");
        }
        for (uint32_t j = 0; j < i; ++j) {
            const struct fiemap_extent *p = &map->fm_extents[j];
            if (e->fe_physical < p->fe_physical + p->fe_length &&
                p->fe_physical < e->fe_physical + e->fe_length)
                fail("Physical extent overlap");
        }
        if (e->fe_flags & FIEMAP_EXTENT_MERGED) {
            for (uint64_t at = 0; at < e->fe_length; at += PROBE_BLOCK_SIZE) {
                int block = (int)((e->fe_logical + at) / PROBE_BLOCK_SIZE);
                check(ioctl(fd, FIBMAP, &block), "FIBMAP verification of merged extent");
                if (block <= 0 || (uint64_t)block * PROBE_BLOCK_SIZE != e->fe_physical + at)
                    fail("FIBMAP disagrees with merged FIEMAP extent");
            }
        }
        cursor += e->fe_length;
    }
    if (cursor != PROBE_SIZE || !(map->fm_extents[map->fm_mapped_extents - 1].fe_flags & FIEMAP_EXTENT_LAST))
        fail("Extent coverage is incomplete");
    verify_pin(fd);
    if (!strcmp(argv[1], "digest-raw") || !strcmp(argv[1], "digest-header")) {
        digest_raw(map, !strcmp(argv[1], "digest-header") ? PROBE_BLOCK_SIZE : PROBE_SIZE);
        verify_pin(fd);
        free(map);
        close(fd);
        close(dir);
        return 0;
    }
    printf("image %" PRIu64 " %" PRIu64 " %u %u %u\n", (uint64_t)st.st_ino,
           (uint64_t)st.st_size, major(st.st_dev), minor(st.st_dev), map->fm_mapped_extents);
    for (uint32_t i = 0; i < map->fm_mapped_extents; ++i) {
        const struct fiemap_extent *e = &map->fm_extents[i];
        printf("extent %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", (uint64_t)e->fe_logical,
               (uint64_t)e->fe_physical, (uint64_t)e->fe_length);
    }
    free(map);
    close(fd);
    close(dir);
    return 0;
}

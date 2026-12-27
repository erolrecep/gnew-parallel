/**
 * @file fd.c
 * @brief Poison-on-Close File Descriptor Wrapper & Spill I/O Primitives (Rule #2)
 */

#include "gnewp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

void gnp_fd_close(GNP_Fd* fd) {
    if (!fd) return;
    int r = fd->raw;
    fd->raw = -1; /* Poison immediately before syscall to prevent double-close races */
    if (r >= 0) {
        int saved_errno = errno;
        (void)close(r);
        errno = saved_errno;
    }
}

int gnp_fd_set_nonblock(GNP_Fd fd) {
    if (!gnp_fd_valid(fd)) return -1;
    int flags = fcntl(fd.raw, F_GETFL, 0);
    if (flags < 0) return -1;
    if (fcntl(fd.raw, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    return 0;
}

int gnp_fd_unread_bytes(GNP_Fd fd, size_t* out_bytes) {
    if (!out_bytes) return -1;
    *out_bytes = 0;
    if (!gnp_fd_valid(fd)) return -1;
#if defined(FIONREAD)
    int avail = 0;
    if (ioctl(fd.raw, FIONREAD, &avail) != 0) {
        return -1;
    }
    *out_bytes = (avail > 0) ? (size_t)avail : 0;
    return 0;
#else
    return -1;
#endif
}

static int fd_set_cloexec(int raw) {
    int flags = fcntl(raw, F_GETFD, 0);
    if (flags < 0) return -1;
    return fcntl(raw, F_SETFD, flags | FD_CLOEXEC);
}

#if defined(__linux__) && defined(F_SETPIPE_SZ)
static size_t linux_pipe_max_size(void) {
    static size_t cached = 0;
    if (cached > 0) return cached;
    size_t max_sz = 1024ULL * 1024ULL;
    FILE* fp = fopen("/proc/sys/fs/pipe-max-size", "r");
    if (fp) {
        unsigned long long v = 0;
        if (fscanf(fp, "%llu", &v) == 1 && v >= 65536ULL) {
            max_sz = (size_t)v;
        }
        fclose(fp);
    }
    cached = max_sz;
    return cached;
}
#endif

int gnp_pipe_open(GNP_Fd* out_read, GNP_Fd* out_write, bool nonblock_read, bool nonblock_write) {
    return gnp_pipe_open_sized(out_read, out_write, nonblock_read, nonblock_write, 1024ULL * 1024ULL);
}

int gnp_pipe_open_sized(GNP_Fd* out_read, GNP_Fd* out_write, bool nonblock_read, bool nonblock_write, size_t hint_bytes) {
    if (!out_read || !out_write) return -1;
    *out_read  = GNP_FD_INVALID;
    *out_write = GNP_FD_INVALID;

    int fds[2] = { -1, -1 };
#if defined(__linux__)
    if (pipe2(fds, O_CLOEXEC) != 0) {
        return -1;
    }
#else
    (void)hint_bytes;
    if (pipe(fds) != 0) {
        return -1;
    }
    if (fd_set_cloexec(fds[0]) != 0 || fd_set_cloexec(fds[1]) != 0) {
        (void)close(fds[0]);
        (void)close(fds[1]);
        return -1;
    }
#endif

    GNP_Fd r = { .raw = fds[0] };
    GNP_Fd w = { .raw = fds[1] };

    if (nonblock_read && gnp_fd_set_nonblock(r) != 0) {
        gnp_fd_close(&r);
        gnp_fd_close(&w);
        return -1;
    }
    if (nonblock_write && gnp_fd_set_nonblock(w) != 0) {
        gnp_fd_close(&r);
        gnp_fd_close(&w);
        return -1;
    }

    /* Hint pipe buffer sized to --block (clamped to [64 KiB, pipe-max-size]) on Linux */
#if defined(__linux__) && defined(F_SETPIPE_SZ)
    {
        size_t pipe_max = linux_pipe_max_size();
        size_t sz = hint_bytes;
        if (sz < 65536ULL) sz = 65536ULL;
        if (sz > pipe_max) sz = pipe_max;
        (void)fcntl(w.raw, F_SETPIPE_SZ, (int)sz);
    }
#endif

    *out_read  = r;
    *out_write = w;
    return 0;
}

int gnp_temp_spill_open(GNP_Fd* out_fd) {
    if (!out_fd) return -1;
    *out_fd = GNP_FD_INVALID;

    const char* tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }

    char path[512];
    size_t dlen = strlen(tmpdir);
    if (dlen + 24 >= sizeof(path)) {
        tmpdir = "/tmp";
        dlen = 4;
    }
    memcpy(path, tmpdir, dlen);
    if (dlen > 0 && path[dlen - 1] == '/') {
        dlen--;
    }
    const char suffix[] = "/gnewp_spill_XXXXXX";
    memcpy(path + dlen, suffix, sizeof(suffix));

    int raw = mkstemp(path);
    if (raw < 0) {
        return -1;
    }
    /* Immediately unlink so kernel reclaims inode automatically on exit/crash */
    (void)unlink(path);
    if (fd_set_cloexec(raw) != 0) {
        (void)close(raw);
        return -1;
    }

    out_fd->raw = raw;
    return 0;
}

int gnp_fd_write_all(int raw_fd, const uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(raw_fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

int gnp_fd_copy_to(GNP_Fd src_fd, int dst_raw_fd, uint8_t* scratch, size_t scratch_cap) {
    if (!gnp_fd_valid(src_fd) || !scratch || scratch_cap == 0) return -1;
    if (lseek(src_fd.raw, 0, SEEK_SET) < 0) return -1;

#if defined(__linux__)
    struct stat src_st;
    struct stat dst_st;
    if (fstat(src_fd.raw, &src_st) == 0 && S_ISREG(src_st.st_mode) &&
        fstat(dst_raw_fd, &dst_st) == 0 && S_ISFIFO(dst_st.st_mode)) {
        loff_t off = 0;
        loff_t total = (loff_t)src_st.st_size;
        bool tried_any = false;
        while (off < total) {
            size_t want = (size_t)(total - off);
            if (want > 1024ULL * 1024ULL) want = 1024ULL * 1024ULL;
            ssize_t s = splice(src_fd.raw, &off, dst_raw_fd, nullptr, want, SPLICE_F_MOVE);
            if (s > 0) {
                tried_any = true;
                continue;
            }
            if (s == 0) {
                return 0;
            }
            if (errno == EINTR) continue;
            if (!tried_any && (errno == EINVAL || errno == ENOSYS)) {
                break; /* Seamless fallback to userspace read/write loop */
            }
            return -1;
        }
        if (off >= total) {
            return 0;
        }
        if (lseek(src_fd.raw, 0, SEEK_SET) < 0) return -1;
    }
#endif

    while (true) {
        ssize_t r = read(src_fd.raw, scratch, scratch_cap);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        if (gnp_fd_write_all(dst_raw_fd, scratch, (size_t)r) != 0) {
            return -1;
        }
    }
    return 0;
}

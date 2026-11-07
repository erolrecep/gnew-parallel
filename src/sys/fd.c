/**
 * @file fd.c
 * @brief Poison-on-Close File Descriptor Wrapper & Spill I/O Primitives (Rule #2)
 */

#include "gnewp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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

int gnp_pipe_open(GNP_Fd* out_read, GNP_Fd* out_write, bool nonblock_read, bool nonblock_write) {
    if (!out_read || !out_write) return -1;
    *out_read  = GNP_FD_INVALID;
    *out_write = GNP_FD_INVALID;

    int fds[2] = { -1, -1 };
#if defined(__linux__)
    if (pipe2(fds, O_CLOEXEC) != 0) {
        return -1;
    }
#else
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

    /* Hint larger pipe buffer on Linux for --pipe throughput */
#if defined(__linux__) && defined(F_SETPIPE_SZ)
    (void)fcntl(w.raw, F_SETPIPE_SZ, 1024 * 1024);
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

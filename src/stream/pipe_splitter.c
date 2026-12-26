/**
 * @file pipe_splitter.c
 * @brief SIMD-Accelerated Zero-Copy Stream & File Record Splitter (--pipe)
 *
 * Uses RCRE HAL (ARM NEON / x86 AVX2) find_byte to align arbitrary --block
 * byte chunks onto exact newline, custom --recend, FASTA ('\n>'), or 4-line
 * FASTQ record boundaries, with zero-copy mmap fast path on regular files.
 */

#include "gnewp.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

size_t gnp_find_record_cut(const uint8_t* buf,
                           size_t available,
                           size_t target_block,
                           GNP_SplitMode mode,
                           RCRE_Slice rec_end) {
    if (!buf || available == 0) {
        return 0;
    }

    if (mode == GNP_SPLIT_FASTQ) {
        /* Atomic 4-line FASTQ blocks: count complete 4-line records up to target_block,
         * or if a single 4-line record exceeds target_block, scan forward to complete it. */
        size_t limit = (target_block < available) ? target_block : available;
        size_t pos = 0;
        size_t last_complete_rec = 0;
        size_t lines_in_rec = 0;

        while (pos < available) {
            size_t rel = rcre_hal.find_byte(buf + pos, available - pos, '\n');
            if (rel == RCRE_NPOS) break;
            pos += rel + 1;
            lines_in_rec++;
            if (lines_in_rec == 4) {
                last_complete_rec = pos;
                lines_in_rec = 0;
                if (pos >= limit) {
                    return last_complete_rec;
                }
            }
        }
        return last_complete_rec;
    }

    if (mode == GNP_SPLIT_FASTA) {
        /* FASTA records begin with '>' at offset 0 or right after '\n' */
        size_t search_from = (target_block < available) ? target_block : available;
        /* Scan backward from search_from for "\n>" first so chunk <= target_block */
        size_t i = search_from;
        while (i > 1) {
            i--;
            if (buf[i] == '>' && buf[i - 1] == '\n') {
                return i; /* Cut right after '\n', leaving '>' for next chunk */
            }
        }
        /* Single huge sequence > target_block: scan forward with SIMD for next "\n>" */
        size_t pos = search_from;
        while (pos + 1 < available) {
            size_t rel = rcre_hal.find_byte(buf + pos, available - pos - 1, '\n');
            if (rel == RCRE_NPOS) break;
            size_t nl = pos + rel;
            if (nl + 1 < available && buf[nl + 1] == '>') {
                return nl + 1;
            }
            pos = nl + 1;
        }
        return 0;
    }

    /* Default line or custom --recend delimiter mode */
    if (rec_end.len == 0) {
        rec_end = rcre_slice_from_cstr("\n");
    }

    size_t cap = (target_block < available) ? target_block : available;
    if (rec_end.len == 1) {
        uint8_t d = rec_end.data[0];
        /* Scan backward from cap to nearest delimiter (typically <= 100 bytes!) */
        size_t k = cap;
        while (k > 0) {
            k--;
            if (buf[k] == d) {
                return k + 1;
            }
        }
        /* No delimiter inside [0..cap): record is longer than target_block; SIMD scan forward! */
        size_t fwd = rcre_hal.find_byte(buf + cap, available - cap, d);
        if (fwd != RCRE_NPOS) {
            return cap + fwd + 1;
        }
        return 0;
    }

    /* Multi-byte rec_end */
    if (cap >= rec_end.len) {
        size_t k = cap - rec_end.len + 1;
        while (k > 0) {
            k--;
            if (memcmp(buf + k, rec_end.data, rec_end.len) == 0) {
                return k + rec_end.len;
            }
        }
    }
    size_t start_off = (cap >= rec_end.len) ? (cap - rec_end.len + 1) : 0;
    RCRE_Slice tail = rcre_slice_from_parts(buf + start_off, available - start_off);
    RCRE_SlicePair sp = rcre_slice_split_once(tail, rec_end);
    if (sp.found) {
        return start_off + sp.head.len + rec_end.len;
    }
    return 0;
}

struct GNP_PipeReader {
    int            fd;
    size_t         block_bytes;
    GNP_SplitMode  mode;
    RCRE_Slice     rec_end;

    /* Zero-copy mmap path for regular seekable files */
    bool           is_mmap;
    const uint8_t* mmap_base;
    size_t         mmap_size;
    size_t         mmap_off;

    /* Streaming buffer path for pipes / sockets (growable for oversized records) */
    uint8_t*       stream_buf;
    size_t         stream_cap;
    size_t         stream_len;
    size_t         stream_consumed;
    bool           hit_eof;
};

GNP_PipeReader* gnp_pipe_reader_open(int stdin_fd,
                                     size_t block_bytes,
                                     GNP_SplitMode mode,
                                     RCRE_Slice rec_end,
                                     RCRE_Arena* perm_arena) {
    if (!perm_arena) return nullptr;
    /* Honor the requested --block as the cut target (GNU parity, even < 4 KiB),
       but floor the read buffer at 4 KiB to avoid pathological read() storms. */
    size_t buf_bytes = (block_bytes < 4096) ? 4096 : block_bytes;

    GNP_PipeReader* pr = (GNP_PipeReader*)rcre_arena_alloc(perm_arena, sizeof(GNP_PipeReader), 64);
    if (!pr) return nullptr;
    memset(pr, 0, sizeof(*pr));

    pr->fd          = stdin_fd;
    pr->block_bytes = block_bytes;
    pr->mode        = mode;
    pr->rec_end     = (rec_end.len > 0) ? rec_end : rcre_slice_from_cstr("\n");

    /* Attempt zero-copy mmap when stdin is a regular seekable file */
    struct stat st;
    if (fstat(stdin_fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        off_t cur = lseek(stdin_fd, 0, SEEK_CUR);
        if (cur >= 0 && cur < st.st_size) {
            void* mapped = mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, stdin_fd, 0);
            if (mapped != MAP_FAILED) {
#if defined(MADV_SEQUENTIAL)
                (void)madvise(mapped, (size_t)st.st_size, MADV_SEQUENTIAL);
#endif
                pr->is_mmap   = true;
                pr->mmap_base = (const uint8_t*)mapped;
                pr->mmap_size = (size_t)st.st_size;
                pr->mmap_off  = (size_t)cur;
                return pr;
            }
        } else if (cur >= st.st_size) {
            pr->hit_eof = true;
            return pr;
        }
    }

    /* Streaming buffer for live pipes */
    pr->stream_cap = buf_bytes * 2;
    pr->stream_buf = (uint8_t*)malloc(pr->stream_cap);
    if (!pr->stream_buf) {
        return nullptr;
    }
    return pr;
}

int gnp_pipe_reader_next(GNP_PipeReader* pr, GNP_PipeChunk* out_chunk) {
    if (!pr || !out_chunk) return -1;
    out_chunk->data = nullptr;
    out_chunk->len  = 0;
    out_chunk->eof  = false;

    if (pr->is_mmap) {
        if (pr->mmap_off >= pr->mmap_size) {
            out_chunk->eof = true;
            return 0;
        }
        size_t avail = pr->mmap_size - pr->mmap_off;
        size_t cut = 0;
        if (avail <= pr->block_bytes) {
            cut = avail;
        } else {
            cut = gnp_find_record_cut(pr->mmap_base + pr->mmap_off,
                                      avail, pr->block_bytes, pr->mode, pr->rec_end);
            if (cut == 0) {
                cut = avail; /* Remainder has no further delimiter -> emit rest of file */
            }
        }
        out_chunk->data = pr->mmap_base + pr->mmap_off;
        out_chunk->len  = cut;
        pr->mmap_off   += cut;
        return 0;
    }

    /* Discard previously consumed prefix in stream_buf */
    if (pr->stream_consumed > 0) {
        size_t rem = pr->stream_len - pr->stream_consumed;
        if (rem > 0) {
            memmove(pr->stream_buf, pr->stream_buf + pr->stream_consumed, rem);
        }
        pr->stream_len      = rem;
        pr->stream_consumed = 0;
    }

    /* Fill up to at least block_bytes (or until a complete record cut is found) */
    while (true) {
        if (!pr->hit_eof && pr->stream_len < pr->block_bytes) {
            ssize_t r = read(pr->fd, pr->stream_buf + pr->stream_len, pr->stream_cap - pr->stream_len);
            if (r < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (r == 0) {
                pr->hit_eof = true;
            } else {
                pr->stream_len += (size_t)r;
                continue;
            }
        }

        if (pr->stream_len == 0) {
            out_chunk->eof = true;
            return 0;
        }

        if (pr->hit_eof && pr->stream_len <= pr->block_bytes) {
            out_chunk->data     = pr->stream_buf;
            out_chunk->len      = pr->stream_len;
            pr->stream_consumed = pr->stream_len;
            return 0;
        }

        size_t cut = gnp_find_record_cut(pr->stream_buf, pr->stream_len,
                                         pr->block_bytes, pr->mode, pr->rec_end);
        if (cut > 0) {
            out_chunk->data     = pr->stream_buf;
            out_chunk->len      = cut;
            pr->stream_consumed = cut;
            return 0;
        }

        if (pr->hit_eof) {
            out_chunk->data     = pr->stream_buf;
            out_chunk->len      = pr->stream_len;
            pr->stream_consumed = pr->stream_len;
            return 0;
        }

        /* Single record exceeds current buffer -> grow stream_buf to fit whole record */
        if (pr->stream_len == pr->stream_cap) {
            size_t next_cap = pr->stream_cap * 2;
            uint8_t* grown = (uint8_t*)realloc(pr->stream_buf, next_cap);
            if (!grown) return -1;
            pr->stream_buf = grown;
            pr->stream_cap = next_cap;
        }

        ssize_t r = read(pr->fd, pr->stream_buf + pr->stream_len, pr->stream_cap - pr->stream_len);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) {
            pr->hit_eof = true;
        } else {
            pr->stream_len += (size_t)r;
        }
    }
}

bool gnp_pipe_reader_is_zero_copy(const GNP_PipeReader* pr) {
    return pr != nullptr && pr->is_mmap;
}

void gnp_pipe_reader_release_chunk(GNP_PipeReader* pr, const uint8_t* data, size_t len) {
    if (!pr || !pr->is_mmap || !pr->mmap_base || !data || len == 0) {
        return;
    }
    if (data < pr->mmap_base) {
        return;
    }
    size_t off = (size_t)(data - pr->mmap_base);
    if (off > pr->mmap_size || len > pr->mmap_size - off) {
        return;
    }
#if defined(MADV_DONTNEED)
    long raw_page = sysconf(_SC_PAGESIZE);
    size_t page = (raw_page > 0) ? (size_t)raw_page : 4096ULL;
    uintptr_t raw_start     = (uintptr_t)data;
    uintptr_t raw_end       = raw_start + len;
    uintptr_t aligned_start = (raw_start + page - 1) & ~(uintptr_t)(page - 1);
    uintptr_t aligned_end   = raw_end & ~(uintptr_t)(page - 1);
    /* Strictly interior pages only so boundary pages shared with adjacent chunks stay hot */
    if (aligned_end > aligned_start) {
        (void)madvise((void*)aligned_start, (size_t)(aligned_end - aligned_start), MADV_DONTNEED);
    }
#else
    (void)off;
#endif
}

void gnp_pipe_reader_close(GNP_PipeReader* pr) {
    if (!pr) return;
    if (pr->is_mmap && pr->mmap_base) {
        (void)munmap((void*)(uintptr_t)pr->mmap_base, pr->mmap_size);
        pr->mmap_base = nullptr;
    }
    if (pr->stream_buf) {
        free(pr->stream_buf);
        pr->stream_buf = nullptr;
    }
}

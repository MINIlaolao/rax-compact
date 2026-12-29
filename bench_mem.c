#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <sys/time.h>

#include "rax.h"
#include "rax_bench_malloc.h"

/* ---------------- Exact Allocator Accounting Implementation ---------------- */

#define BENCH_MAGIC 0x5241584D454D3131ULL

typedef struct BenchAllocHdr {
    uint64_t magic;
    size_t req_size;
} BenchAllocHdr;

static raxBenchMemStats g_mem = {0};

/* Approximate jemalloc 5.x x86_64 size class rounding (slab-based: no per-object
 * header for small/medium objects, rounded to jemalloc size classes). */
static size_t jemalloc_size_class(size_t sz) {
    if (sz == 0) return 8;
    if (sz <= 8) return 8;
    if (sz <= 128) return (sz + 15) & ~(size_t)15;
    if (sz <= 256) return (sz + 31) & ~(size_t)31;
    if (sz <= 512) return (sz + 63) & ~(size_t)63;
    if (sz <= 1024) return (sz + 127) & ~(size_t)127;
    if (sz <= 2048) return (sz + 255) & ~(size_t)255;
    if (sz <= 4096) return (sz + 511) & ~(size_t)511;
    if (sz <= 8192) return (sz + 1023) & ~(size_t)1023;
    if (sz <= 16384) return (sz + 2047) & ~(size_t)2047;
    return (sz + 4095) & ~(size_t)4095;
}

/* Realistic glibc ptmalloc2 x86_64 chunk size: 8-byte size field + 16-byte
 * alignment, minimum chunk size 32 bytes. */
static size_t glibc_chunk_size(size_t sz) {
    if (sz <= 24) return 32;
    return (sz + 8 + 15) & ~(size_t)15;
}

static void mem_account_add(size_t sz) {
    g_mem.live_allocs++;
    if (g_mem.live_allocs > g_mem.peak_allocs) g_mem.peak_allocs = g_mem.live_allocs;
    g_mem.live_req_bytes += sz;
    if (g_mem.live_req_bytes > g_mem.peak_req_bytes) g_mem.peak_req_bytes = g_mem.live_req_bytes;
    g_mem.live_je_bytes += jemalloc_size_class(sz);
    if (g_mem.live_je_bytes > g_mem.peak_je_bytes) g_mem.peak_je_bytes = g_mem.live_je_bytes;
    g_mem.live_glibc_bytes += glibc_chunk_size(sz);
    if (g_mem.live_glibc_bytes > g_mem.peak_glibc_bytes) g_mem.peak_glibc_bytes = g_mem.live_glibc_bytes;
}

static void mem_account_sub(size_t sz) {
    assert(g_mem.live_allocs > 0);
    g_mem.live_allocs--;
    assert(g_mem.live_req_bytes >= sz);
    g_mem.live_req_bytes -= sz;
    g_mem.live_je_bytes -= jemalloc_size_class(sz);
    g_mem.live_glibc_bytes -= glibc_chunk_size(sz);
}

void *rax_bench_malloc(size_t size) {
    BenchAllocHdr *hdr = (BenchAllocHdr *)malloc(sizeof(BenchAllocHdr) + size);
    if (!hdr) return NULL;
    hdr->magic = BENCH_MAGIC;
    hdr->req_size = size;
    g_mem.total_allocs++;
    mem_account_add(size);
    return (void *)(hdr + 1);
}

void *rax_bench_realloc(void *ptr, size_t size) {
    if (ptr == NULL) return rax_bench_malloc(size);
    if (size == 0) {
        rax_bench_free(ptr);
        return NULL;
    }
    BenchAllocHdr *old_hdr = ((BenchAllocHdr *)ptr) - 1;
    assert(old_hdr->magic == BENCH_MAGIC);
    size_t old_size = old_hdr->req_size;
    BenchAllocHdr *new_hdr = (BenchAllocHdr *)realloc(old_hdr, sizeof(BenchAllocHdr) + size);
    if (!new_hdr) return NULL;
    new_hdr->magic = BENCH_MAGIC;
    new_hdr->req_size = size;
    g_mem.total_reallocs++;
    mem_account_sub(old_size);
    mem_account_add(size);
    return (void *)(new_hdr + 1);
}

void rax_bench_free(void *ptr) {
    if (ptr == NULL) return;
    BenchAllocHdr *hdr = ((BenchAllocHdr *)ptr) - 1;
    assert(hdr->magic == BENCH_MAGIC);
    size_t old_size = hdr->req_size;
    hdr->magic = 0;
    g_mem.total_frees++;
    mem_account_sub(old_size);
    free(hdr);
}

void rax_bench_mem_reset(void) {
    memset(&g_mem, 0, sizeof(g_mem));
}

raxBenchMemStats rax_bench_mem_get_stats(void) {
    return g_mem;
}

/* ---------------- Timing & Deterministic PRNG ---------------- */

static double now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;
static void rng_seed(uint64_t s) { g_rng = s; }
static uint64_t rng_next(void) {
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* ---------------- Workload Dataset Builder ---------------- */

typedef struct KeyBuf {
    unsigned char **keys;
    uint16_t *lens;
    void **vals;
    size_t count;
    size_t raw_key_bytes;
    int null_values;
} KeyBuf;

static void keybuf_free(KeyBuf *kb) {
    for (size_t i = 0; i < kb->count; i++) free(kb->keys[i]);
    free(kb->keys);
    free(kb->lens);
    free(kb->vals);
}

typedef enum WorkloadKind {
    W_SEQ_INT_NONNULL,
    W_SEQ_INT_NULL,
    W_REDIS_PREFIXED,
    W_RANDOM_BIN16,
    W_RANDOM_BIN16_NULL,
    W_URL_PATHS,
    W_SHORT_DENSE,
    W_CHURN_DEL70,
    W_LONG_PREFIX_256B
} WorkloadKind;

static KeyBuf build_workload(WorkloadKind kind, size_t n) {
    KeyBuf kb;
    memset(&kb, 0, sizeof(kb));
    kb.count = n;
    kb.keys = (unsigned char **)malloc(sizeof(unsigned char *) * n);
    kb.lens = (uint16_t *)malloc(sizeof(uint16_t) * n);
    kb.vals = (void **)malloc(sizeof(void *) * n);
    kb.null_values = (kind == W_SEQ_INT_NULL || kind == W_RANDOM_BIN16_NULL);

    rng_seed(0x123456789ABCDEF0ULL + (uint64_t)kind * 997ULL);
    static const char *prefixes[] = {"user", "order", "cache", "sess", "metric", "stream", "job", "lock"};
    static const char *subparts[] = {"profile", "items", "state", "meta", "token", "audit", "events", "cfg"};
    static const char alnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";

    unsigned char tmp[300];
    for (size_t i = 0; i < n; i++) {
        size_t len = 0;
        switch (kind) {
            case W_SEQ_INT_NONNULL:
            case W_SEQ_INT_NULL:
                len = (size_t)snprintf((char *)tmp, sizeof(tmp), "%08zu", i);
                break;
            case W_REDIS_PREFIXED:
            case W_CHURN_DEL70: {
                uint64_t r = rng_next();
                len = (size_t)snprintf((char *)tmp, sizeof(tmp), "%s:%05llu:%s:%06zu",
                    prefixes[r & 7], (unsigned long long)((r >> 3) % 50000),
                    subparts[(r >> 20) & 7], i);
                break;
            }
            case W_RANDOM_BIN16:
            case W_RANDOM_BIN16_NULL: {
                uint64_t r1 = rng_next();
                uint64_t r2 = rng_next();
                memcpy(tmp, &r1, 8);
                memcpy(tmp + 8, &r2, 8);
                /* Ensure uniqueness by stamping low 4 bytes with i if needed?
                 * 128-bit splitmix64 has zero collisions for n<=100k, and
                 * deliberately includes 0x00 bytes occasionally. */
                if ((i & 31) == 0) tmp[5] = 0x00;
                len = 16;
                break;
            }
            case W_URL_PATHS: {
                uint64_t r = rng_next();
                len = (size_t)snprintf((char *)tmp, sizeof(tmp),
                    "https://api.service.internal/v2/org_%03llu/proj_%02llu/items/%06zu/%s",
                    (unsigned long long)(r % 120),
                    (unsigned long long)((r >> 10) % 24),
                    i,
                    subparts[(r >> 18) & 7]);
                break;
            }
            case W_SHORT_DENSE: {
                /* 6..8-char deterministic unique base36 keys with high branching. */
                uint64_t v = (uint64_t)i * 2654435761ULL;
                len = 6 + (size_t)(v & 1);
                tmp[0] = (unsigned char)alnum[(v >> 16) % 36];
                tmp[1] = (unsigned char)alnum[(v >> 22) % 36];
                if (len == 7) tmp[2] = (unsigned char)alnum[(v >> 28) % 36];
                /* Last 4 chars encode i uniquely in base-36 (36^4 = 1,679,616). */
                size_t x = i;
                for (size_t k = 0; k < 4; k++) {
                    tmp[len - 1 - k] = (unsigned char)alnum[x % 36];
                    x /= 36;
                }
                break;
            }
            case W_LONG_PREFIX_256B: {
                /* 256-byte hierarchical keys sharing a 240-byte common prefix. */
                memset(tmp, 'p', 240);
                len = 240 + (size_t)snprintf((char *)tmp + 240, sizeof(tmp) - 240,
                    "/grp%02zu/item%06zu", i % 50, i);
                break;
            }
        }
        kb.keys[i] = (unsigned char *)malloc(len);
        memcpy(kb.keys[i], tmp, len);
        kb.lens[i] = (uint16_t)len;
        kb.raw_key_bytes += len;
        if (kb.null_values) {
            kb.vals[i] = NULL;
        } else {
            /* Full 64-bit high-bit & odd arbitrary pointer values (no 32-bit gaming). */
            kb.vals[i] = (void *)(uintptr_t)(0xFFFF800012340001ULL ^ ((uint64_t)i * 0x9E3779B97F4A7C15ULL));
        }
    }
    return kb;
}

/* ---------------- Correctness & Measurement Runner ---------------- */

static int lex_cmp(const unsigned char *a, size_t alen, const unsigned char *b, size_t blen) {
    size_t m = alen < blen ? alen : blen;
    int c = memcmp(a, b, m);
    if (c != 0) return c;
    if (alen < blen) return -1;
    if (alen > blen) return 1;
    return 0;
}

static int run_workload(const char *name, WorkloadKind kind, size_t n,
                        uint64_t *sum_req, uint64_t *sum_je, uint64_t *sum_glibc) {
    KeyBuf kb = build_workload(kind, n);
    rax_bench_mem_reset();

    rax *rt = raxNew();
    if (!rt) {
        fprintf(stderr, "[%s] raxNew failed\n", name);
        keybuf_free(&kb);
        return 1;
    }

    double t0 = now_ms();
    size_t inserted = 0;
    for (size_t i = 0; i < kb.count; i++) {
        int r = raxInsert(rt, kb.keys[i], kb.lens[i], kb.vals[i], NULL);
        if (r == 1) inserted++;
    }
    double insert_ms = now_ms() - t0;

    size_t active_keys = inserted;
    size_t active_raw_bytes = kb.raw_key_bytes;
    unsigned char *deleted_flags = (unsigned char *)calloc(kb.count, 1);

    if (kind == W_CHURN_DEL70) {
        active_raw_bytes = 0;
        for (size_t i = 0; i < kb.count; i++) {
            if ((i % 10) < 7) {
                void *oldv = NULL;
                int ok = raxRemove(rt, kb.keys[i], kb.lens[i], &oldv);
                if (!ok || oldv != kb.vals[i]) {
                    fprintf(stderr, "[%s] raxRemove mismatch at %zu\n", name, i);
                    return 1;
                }
                deleted_flags[i] = 1;
                active_keys--;
            } else {
                active_raw_bytes += kb.lens[i];
            }
        }
    }

    raxBenchMemStats st = rax_bench_mem_get_stats();

    if (raxSize(rt) != active_keys) {
        fprintf(stderr, "[%s] raxSize mismatch: got %llu expected %zu\n",
                name, (unsigned long long)raxSize(rt), active_keys);
        return 1;
    }

    /* Verify every key lookup (hit + miss) */
    double t1 = now_ms();
    for (size_t i = 0; i < kb.count; i++) {
        void *v = raxFind(rt, kb.keys[i], kb.lens[i]);
        if (deleted_flags[i]) {
            if (v != raxNotFound) {
                fprintf(stderr, "[%s] deleted key still found at %zu\n", name, i);
                return 1;
            }
        } else {
            if (v == raxNotFound || v != kb.vals[i]) {
                fprintf(stderr, "[%s] find mismatch at %zu: got %p expected %p\n",
                        name, i, v, kb.vals[i]);
                return 1;
            }
        }
    }
    double find_hit_ms = now_ms() - t1;

    /* Miss lookup timing */
    unsigned char missbuf[320];
    double t2 = now_ms();
    for (size_t i = 0; i < kb.count; i++) {
        size_t l = kb.lens[i];
        memcpy(missbuf, kb.keys[i], l);
        missbuf[l] = 0xFF;
        void *v = raxFind(rt, missbuf, l + 1);
        if (v != raxNotFound) {
            fprintf(stderr, "[%s] unexpected hit on miss key at %zu\n", name, i);
            return 1;
        }
    }
    double find_miss_ms = now_ms() - t2;

    /* Forward iteration verification & timing */
    double t3 = now_ms();
    raxIterator it;
    raxStart(&it, rt);
    if (!raxSeek(&it, "^", NULL, 0)) {
        fprintf(stderr, "[%s] raxSeek(^) failed\n", name);
        return 1;
    }
    unsigned char prev_key[320];
    size_t prev_len = 0;
    int has_prev = 0;
    size_t fwd_count = 0;
    while (raxNext(&it)) {
        if (has_prev) {
            if (lex_cmp(prev_key, prev_len, it.key, it.key_len) >= 0) {
                fprintf(stderr, "[%s] forward iterator out of order at %zu\n", name, fwd_count);
                return 1;
            }
        }
        assert(it.key_len < sizeof(prev_key));
        memcpy(prev_key, it.key, it.key_len);
        prev_len = it.key_len;
        has_prev = 1;
        fwd_count++;
    }
    double iter_ms = now_ms() - t3;

    if (fwd_count != active_keys) {
        fprintf(stderr, "[%s] forward iter count %zu != %zu\n", name, fwd_count, active_keys);
        return 1;
    }

    /* Reverse iteration verification & timing */
    double t4 = now_ms();
    if (!raxSeek(&it, "$", NULL, 0)) {
        fprintf(stderr, "[%s] raxSeek($) failed\n", name);
        return 1;
    }
    has_prev = 0;
    size_t rev_count = 0;
    while (raxPrev(&it)) {
        if (has_prev) {
            if (lex_cmp(prev_key, prev_len, it.key, it.key_len) <= 0) {
                fprintf(stderr, "[%s] reverse iterator out of order at %zu\n", name, rev_count);
                return 1;
            }
        }
        assert(it.key_len < sizeof(prev_key));
        memcpy(prev_key, it.key, it.key_len);
        prev_len = it.key_len;
        has_prev = 1;
        rev_count++;
    }
    double rev_ms = now_ms() - t4;
    raxStop(&it);
    if (rev_count != active_keys) {
        fprintf(stderr, "[%s] reverse iter count %zu != %zu\n", name, rev_count, active_keys);
        return 1;
    }

    /* Free and verify zero memory leaks */
    raxFree(rt);
    raxBenchMemStats after = rax_bench_mem_get_stats();
    if (after.live_allocs != 0 || after.live_req_bytes != 0) {
        fprintf(stderr, "[%s] MEMORY LEAK: live_allocs=%llu live_req_bytes=%llu\n",
                name, (unsigned long long)after.live_allocs, (unsigned long long)after.live_req_bytes);
        return 1;
    }

    uint64_t raw_payload = (uint64_t)active_raw_bytes + (kb.null_values ? 0 : (uint64_t)active_keys * sizeof(void *));
    double req_bpk = (double)st.live_req_bytes / (double)active_keys;
    double je_bpk = (double)st.live_je_bytes / (double)active_keys;
    double glibc_bpk = (double)st.live_glibc_bytes / (double)active_keys;
    double ratio = (double)st.live_je_bytes / (double)raw_payload;

    printf("%-20s | %7zu | %8llu | %7.2f | %7.2f | %7.2f | %5.2fx | %6.1f | %6.1f | %6.1f | %6.1f | %6.1f\n",
           name, active_keys, (unsigned long long)st.live_allocs,
           req_bpk, je_bpk, glibc_bpk, ratio,
           insert_ms, find_hit_ms, find_miss_ms, iter_ms, rev_ms);

    *sum_req += st.live_req_bytes;
    *sum_je += st.live_je_bytes;
    *sum_glibc += st.live_glibc_bytes;

    free(deleted_flags);
    keybuf_free(&kb);
    return 0;
}

int main(int argc, char **argv) {
    int quick = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quick") == 0) quick = 1;
    }

    size_t scale = quick ? 10 : 1;
    printf("%-20s | %7s | %8s | %7s | %7s | %7s | %6s | %6s | %6s | %6s | %6s | %6s\n",
           "workload", "keys", "allocs", "reqB/k", "jeB/k", "glB/k", "je/raw",
           "ins_ms", "hit_ms", "mis_ms", "itr_ms", "rev_ms");
    printf("---------------------+---------+----------+---------+---------+---------+--------+--------+--------+--------+--------+-------\n");

    uint64_t sum_req = 0, sum_je = 0, sum_glibc = 0;
    int err = 0;
    err |= run_workload("W1_seq_int_nonnull",  W_SEQ_INT_NONNULL,  100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W2_seq_int_null",     W_SEQ_INT_NULL,     100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W3_redis_prefixed",   W_REDIS_PREFIXED,   100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W4_random_bin16",     W_RANDOM_BIN16,     100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W5_random_bin16_nul", W_RANDOM_BIN16_NULL,100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W6_url_paths",        W_URL_PATHS,         50000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W7_short_dense",      W_SHORT_DENSE,      100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W8_churn_del70",      W_CHURN_DEL70,      100000 / scale, &sum_req, &sum_je, &sum_glibc);
    err |= run_workload("W9_long_prefix_256B", W_LONG_PREFIX_256B,  10000 / scale, &sum_req, &sum_je, &sum_glibc);

    printf("---------------------+---------+----------+---------+---------+---------+--------+--------+--------+--------+--------+-------\n");
    printf("TOTAL_BYTES: req=%llu  jemalloc=%llu  glibc=%llu  (%.2f MB / %.2f MB / %.2f MB)\n",
           (unsigned long long)sum_req,
           (unsigned long long)sum_je,
           (unsigned long long)sum_glibc,
           (double)sum_req / (1024.0 * 1024.0),
           (double)sum_je / (1024.0 * 1024.0),
           (double)sum_glibc / (1024.0 * 1024.0));

    if (err) {
        fprintf(stderr, "BENCH FAILED!\n");
        return 1;
    }
    return 0;
}

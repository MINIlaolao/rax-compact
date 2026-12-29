#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <malloc.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rax.h"

/* Real Linux allocator accounting using malloc_usable_size() + /proc/self/status VmRSS.
 * Works natively with BOTH glibc malloc AND LD_PRELOAD=libjemalloc.so.2! */

static double now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static uint64_t read_vmrss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    uint64_t kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            sscanf(line + 6, "%llu", (unsigned long long *)&kb);
            break;
        }
    }
    fclose(f);
    return kb;
}

/* Intercept rax allocations WITHOUT adding any wrapper header so glibc/jemalloc
 * allocates the EXACT real block size! Track exact usable bytes via malloc_usable_size(). */
static uint64_t g_allocs = 0;
static uint64_t g_usable_bytes = 0;

void *real_rax_malloc(size_t sz) {
    void *p = malloc(sz);
    if (p) {
        g_allocs++;
        g_usable_bytes += malloc_usable_size(p);
    }
    return p;
}

void *real_rax_realloc(void *ptr, size_t sz) {
    if (ptr == NULL) return real_rax_malloc(sz);
    if (sz == 0) {
        g_allocs--;
        g_usable_bytes -= malloc_usable_size(ptr);
        free(ptr);
        return NULL;
    }
    size_t old_u = malloc_usable_size(ptr);
    void *np = realloc(ptr, sz);
    if (!np) return NULL;
    g_usable_bytes = g_usable_bytes - old_u + malloc_usable_size(np);
    return np;
}

void real_rax_free(void *ptr) {
    if (!ptr) return;
    g_allocs--;
    g_usable_bytes -= malloc_usable_size(ptr);
    free(ptr);
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;
static void rng_seed(uint64_t s) { g_rng = s; }
static uint64_t rng_next(void) {
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

typedef enum {
    W_SEQ_INT_NONNULL, W_SEQ_INT_NULL, W_REDIS_PREFIXED,
    W_RANDOM_BIN16, W_RANDOM_BIN16_NULL, W_URL_PATHS,
    W_SHORT_DENSE, W_CHURN_DEL70, W_LONG_PREFIX_256B
} WorkloadKind;

typedef struct {
    unsigned char **keys;
    uint16_t *lens;
    void **vals;
    size_t count;
    size_t raw_key_bytes;
    int null_values;
} KeyBuf;

static KeyBuf build_workload(WorkloadKind kind, size_t n) {
    KeyBuf kb = {0};
    kb.count = n;
    kb.keys = malloc(sizeof(unsigned char *) * n);
    kb.lens = malloc(sizeof(uint16_t) * n);
    kb.vals = malloc(sizeof(void *) * n);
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
                uint64_t r1 = rng_next(), r2 = rng_next();
                memcpy(tmp, &r1, 8);
                memcpy(tmp + 8, &r2, 8);
                if ((i & 31) == 0) tmp[5] = 0x00;
                len = 16;
                break;
            }
            case W_URL_PATHS: {
                uint64_t r = rng_next();
                len = (size_t)snprintf((char *)tmp, sizeof(tmp),
                    "https://api.service.internal/v2/org_%03llu/proj_%02llu/items/%06zu/%s",
                    (unsigned long long)(r % 120), (unsigned long long)((r >> 10) % 24),
                    i, subparts[(r >> 18) & 7]);
                break;
            }
            case W_SHORT_DENSE: {
                uint64_t v = (uint64_t)i * 2654435761ULL;
                len = 6 + (size_t)(v & 1);
                tmp[0] = (unsigned char)alnum[(v >> 16) % 36];
                tmp[1] = (unsigned char)alnum[(v >> 22) % 36];
                if (len == 7) tmp[2] = (unsigned char)alnum[(v >> 28) % 36];
                size_t x = i;
                for (size_t k = 0; k < 4; k++) {
                    tmp[len - 1 - k] = (unsigned char)alnum[x % 36];
                    x /= 36;
                }
                break;
            }
            case W_LONG_PREFIX_256B: {
                memset(tmp, 'p', 240);
                len = 240 + (size_t)snprintf((char *)tmp + 240, sizeof(tmp) - 240,
                    "/grp%02zu/item%06zu", i % 50, i);
                break;
            }
        }
        kb.keys[i] = malloc(len);
        memcpy(kb.keys[i], tmp, len);
        kb.lens[i] = (uint16_t)len;
        kb.raw_key_bytes += len;
        kb.vals[i] = kb.null_values ? NULL :
            (void *)(uintptr_t)(0xFFFF800012340001ULL ^ ((uint64_t)i * 0x9E3779B97F4A7C15ULL));
    }
    return kb;
}

static void keybuf_free(KeyBuf *kb) {
    for (size_t i = 0; i < kb->count; i++) free(kb->keys[i]);
    free(kb->keys); free(kb->lens); free(kb->vals);
}

static void run_one(const char *name, WorkloadKind kind, size_t n,
                    uint64_t *tot_usable, uint64_t *tot_rss_kb) {
    int fds[2];
    assert(pipe(fds) == 0);
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid > 0) {
        close(fds[1]);
        uint64_t res[2] = {0, 0};
        ssize_t got = read(fds[0], res, sizeof(res));
        close(fds[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        assert(WIFEXITED(st) && WEXITSTATUS(st) == 0 && got == (ssize_t)sizeof(res));
        *tot_usable += res[0];
        *tot_rss_kb += res[1];
        return;
    }
    close(fds[0]);
    KeyBuf kb = build_workload(kind, n);
    g_allocs = 0; g_usable_bytes = 0;
    uint64_t rss_before = read_vmrss_kb();

    rax *rt = raxNew();
    assert(rt != NULL);

    double t0 = now_ms();
    for (size_t i = 0; i < kb.count; i++) {
        assert(raxInsert(rt, kb.keys[i], kb.lens[i], kb.vals[i], NULL) == 1);
    }
    double ins_ms = now_ms() - t0;

    size_t active = kb.count;
    unsigned char *del = calloc(kb.count, 1);
    if (kind == W_CHURN_DEL70) {
        for (size_t i = 0; i < kb.count; i++) {
            if ((i % 10) < 7) {
                void *oldv = NULL;
                assert(raxRemove(rt, kb.keys[i], kb.lens[i], &oldv) == 1 && oldv == kb.vals[i]);
                del[i] = 1;
                active--;
            }
        }
    }

    uint64_t rss_after = read_vmrss_kb();
    uint64_t rss_delta_kb = rss_after > rss_before ? (rss_after - rss_before) : 0;
    uint64_t usable = g_usable_bytes;
    uint64_t allocs = g_allocs;

    double t1 = now_ms();
    for (size_t i = 0; i < kb.count; i++) {
        void *v = raxFind(rt, kb.keys[i], kb.lens[i]);
        if (del[i]) assert(v == raxNotFound);
        else assert(v == kb.vals[i]);
    }
    double hit_ms = now_ms() - t1;

    unsigned char missbuf[320];
    double t2 = now_ms();
    for (size_t i = 0; i < kb.count; i++) {
        memcpy(missbuf, kb.keys[i], kb.lens[i]);
        missbuf[kb.lens[i]] = 0xFF;
        assert(raxFind(rt, missbuf, kb.lens[i] + 1) == raxNotFound);
    }
    double mis_ms = now_ms() - t2;

    double t3 = now_ms();
    raxIterator it; raxStart(&it, rt);
    assert(raxSeek(&it, "^", NULL, 0));
    size_t cnt = 0;
    while (raxNext(&it)) cnt++;
    double fwd_ms = now_ms() - t3;
    assert(cnt == active);

    double t4 = now_ms();
    assert(raxSeek(&it, "$", NULL, 0));
    cnt = 0;
    while (raxPrev(&it)) cnt++;
    double rev_ms = now_ms() - t4;
    assert(cnt == active);
    raxStop(&it);

    raxFree(rt);
    assert(g_allocs == 0 && g_usable_bytes == 0);
    free(del);
    keybuf_free(&kb);

    printf("%-20s | %7zu | %8llu | %8.2f | %8.2f | %6.1f | %6.1f | %6.1f | %6.1f | %6.1f\n",
           name, active, (unsigned long long)allocs,
           (double)usable / (double)active,
           (double)(rss_delta_kb * 1024ULL) / (double)active,
           ins_ms, hit_ms, mis_ms, fwd_ms, rev_ms);
    fflush(stdout);

    uint64_t res[2] = {usable, rss_delta_kb};
    ssize_t wr = write(fds[1], res, sizeof(res));
    (void)wr;
    close(fds[1]);
    _exit(0);
}

int main(void) {
    printf("%-20s | %7s | %8s | %8s | %8s | %6s | %6s | %6s | %6s | %6s\n",
           "workload", "keys", "allocs", "usabB/k", "rssB/k",
           "ins_ms", "hit_ms", "mis_ms", "fwd_ms", "rev_ms");
    printf("---------------------+---------+----------+----------+----------+--------+--------+--------+--------+-------\n");
    uint64_t tot_usable = 0, tot_rss_kb = 0;
    run_one("W1_seq_int_nonnull",  W_SEQ_INT_NONNULL,  100000, &tot_usable, &tot_rss_kb);
    run_one("W2_seq_int_null",     W_SEQ_INT_NULL,     100000, &tot_usable, &tot_rss_kb);
    run_one("W3_redis_prefixed",   W_REDIS_PREFIXED,   100000, &tot_usable, &tot_rss_kb);
    run_one("W4_random_bin16",     W_RANDOM_BIN16,     100000, &tot_usable, &tot_rss_kb);
    run_one("W5_random_bin16_nul", W_RANDOM_BIN16_NULL,100000, &tot_usable, &tot_rss_kb);
    run_one("W6_url_paths",        W_URL_PATHS,         50000, &tot_usable, &tot_rss_kb);
    run_one("W7_short_dense",      W_SHORT_DENSE,      100000, &tot_usable, &tot_rss_kb);
    run_one("W8_churn_del70",      W_CHURN_DEL70,      100000, &tot_usable, &tot_rss_kb);
    run_one("W9_long_prefix_256B", W_LONG_PREFIX_256B,  10000, &tot_usable, &tot_rss_kb);
    printf("---------------------+---------+----------+----------+----------+--------+--------+--------+--------+-------\n");
    printf("TOTAL: usable=%.2f MB (%llu B)  sum_rss_delta=%.2f MB (%llu KB)\n",
           (double)tot_usable / (1024.0 * 1024.0), (unsigned long long)tot_usable,
           (double)tot_rss_kb / 1024.0, (unsigned long long)tot_rss_kb);
    return 0;
}

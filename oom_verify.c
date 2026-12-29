#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <assert.h>

#include "rax.h"

/* Deterministic OOM-injection allocator + leak tracker. */
static int g_oom_enabled = 0;
static int g_oom_countdown = -1;
static int g_oom_hit = 0;
static int64_t g_live_allocs = 0;

void *oomv_malloc(size_t sz) {
    if (g_oom_enabled) {
        if (g_oom_countdown == 0) {
            g_oom_hit = 1;
            return NULL;
        }
        if (g_oom_countdown > 0) g_oom_countdown--;
    }
    void *p = malloc(sz);
    if (p) g_live_allocs++;
    return p;
}

void *oomv_realloc(void *ptr, size_t sz) {
    if (g_oom_enabled) {
        if (g_oom_countdown == 0) {
            g_oom_hit = 1;
            return NULL;
        }
        if (g_oom_countdown > 0) g_oom_countdown--;
    }
    if (ptr == NULL) {
        void *p = malloc(sz);
        if (p) g_live_allocs++;
        return p;
    }
    if (sz == 0) {
        g_live_allocs--;
        free(ptr);
        return NULL;
    }
    return realloc(ptr, sz);
}

void oomv_free(void *ptr) {
    if (!ptr) return;
    g_live_allocs--;
    free(ptr);
}

static int verify_tree(rax *t, const char **keys, int *present, size_t n) {
    size_t expected = 0;
    for (size_t i = 0; i < n; i++) {
        void *v = raxFind(t, (unsigned char *)keys[i], strlen(keys[i]));
        if (present[i]) {
            expected++;
            if (v != (void *)(uintptr_t)(i + 1)) {
                fprintf(stderr, "OOM verify: missing/wrong key %s\n", keys[i]);
                return 1;
            }
        } else {
            if (v != raxNotFound) {
                fprintf(stderr, "OOM verify: phantom key %s\n", keys[i]);
                return 1;
            }
        }
    }
    if (raxSize(t) != expected) {
        fprintf(stderr, "OOM verify: size %llu != %zu\n",
                (unsigned long long)raxSize(t), expected);
        return 1;
    }
    /* Full forward + reverse iteration with OOM disabled */
    int saved = g_oom_enabled;
    g_oom_enabled = 0;
    raxIterator it;
    raxStart(&it, t);
    if (!raxSeek(&it, "^", NULL, 0)) { raxStop(&it); g_oom_enabled = saved; return 1; }
    size_t cnt = 0;
    while (raxNext(&it)) cnt++;
    if (cnt != expected) {
        fprintf(stderr, "OOM verify: fwd iter %zu != %zu\n", cnt, expected);
        raxStop(&it); g_oom_enabled = saved; return 1;
    }
    if (!raxSeek(&it, "$", NULL, 0)) { raxStop(&it); g_oom_enabled = saved; return 1; }
    cnt = 0;
    while (raxPrev(&it)) cnt++;
    raxStop(&it);
    g_oom_enabled = saved;
    if (cnt != expected) {
        fprintf(stderr, "OOM verify: rev iter %zu != %zu\n", cnt, expected);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    int strict = 0;
    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "--strict") == 0) strict = 1;
    }
    static const char *keys_base[] = {
        "alligator","alien","baloon","chromodynamic","romane","romanus",
        "romulus","rubens","ruber","rubicon","rubicundus","all","rub","ba"
    };
    static const char *keys_strict[] = {
        "alligator","alien","baloon","chromodynamic","romane","romanus",
        "romulus","rubens","ruber","rubicon","rubicundus","all","rub","ba",
        "a","al","alli","allig","alligat","z","zz","zzz",""
    };
    const char **keys = strict ? keys_strict : keys_base;
    const size_t n = strict ? (sizeof(keys_strict) / sizeof(keys_strict[0]))
                            : (sizeof(keys_base) / sizeof(keys_base[0]));

    /* Exhaustive single-point OOM fault injection across first 250 allocations */
    int total_oom_triggers = 0;
    for (int fail_at = 0; fail_at < 250; fail_at++) {
        int present[32] = {0};
        g_live_allocs = 0;
        g_oom_enabled = 1;
        g_oom_countdown = fail_at;
        g_oom_hit = 0;

        rax *t = raxNew();
        if (!t) {
            assert(g_live_allocs == 0);
            if (g_oom_hit) total_oom_triggers++;
            continue;
        }
        for (size_t i = 0; i < n; i++) {
            errno = 0;
            int r = raxInsert(t, (unsigned char *)keys[i], strlen(keys[i]),
                              (void *)(uintptr_t)(i + 1), NULL);
            if (r == 1) {
                present[i] = 1;
            } else {
                if (errno != ENOMEM) {
                    fprintf(stderr, "fail_at=%d key=%s failed without ENOMEM\n", fail_at, keys[i]);
                    return 1;
                }
            }
            if (verify_tree(t, keys, present, n)) return 1;
        }
        /* Also test deletions under OOM */
        for (size_t i = 0; i < n; i += 2) {
            if (present[i]) {
                int r = raxRemove(t, (unsigned char *)keys[i], strlen(keys[i]), NULL);
                if (r != 1) {
                    fprintf(stderr, "fail_at=%d remove failed for %s\n", fail_at, keys[i]);
                    return 1;
                }
                present[i] = 0;
                if (verify_tree(t, keys, present, n)) return 1;
            }
        }
        g_oom_enabled = 0;
        raxFree(t);
        if (g_live_allocs != 0) {
            fprintf(stderr, "fail_at=%d LEAKED %lld allocs!\n", fail_at, (long long)g_live_allocs);
            return 1;
        }
        if (g_oom_hit) total_oom_triggers++;
    }
    /* Verify iterator OOM during raxNext key-buffer growth does NOT poison EOF
     * and cleanly recovers once memory is available again. */
    {
        g_oom_enabled = 0;
        g_live_allocs = 0;
        rax *t = raxNew();
        assert(t != NULL);
        unsigned char longk[200];
        memset(longk, 'b', sizeof(longk));
        assert(raxInsert(t, (unsigned char *)"a", 1, (void *)1, NULL) == 1);
        assert(raxInsert(t, longk, sizeof(longk), (void *)2, NULL) == 1);

        raxIterator it;
        raxStart(&it, t);
        assert(raxSeek(&it, "^", NULL, 0) == 1);
        assert(raxNext(&it) == 1 && it.key_len == 1 && it.key[0] == 'a');

        /* Fail the very next allocation (it->key realloc when stepping to 200B key). */
        g_oom_enabled = 1;
        g_oom_countdown = 0;
        g_oom_hit = 0;
        errno = 0;
        int r = raxNext(&it);
        if (r != 0 || errno != ENOMEM || !g_oom_hit || raxEOF(&it)) {
            fprintf(stderr, "Iterator OOM recovery failed: r=%d errno=%d hit=%d eof=%d\n",
                    r, errno, g_oom_hit, raxEOF(&it));
            return 1;
        }
        /* Re-enable allocations: iterator must resume cleanly to the 200B key. */
        g_oom_enabled = 0;
        if (raxNext(&it) != 1 || it.key_len != sizeof(longk) ||
            memcmp(it.key, longk, sizeof(longk)) != 0 || it.data != (void *)2) {
            fprintf(stderr, "Iterator failed to recover after OOM\n");
            return 1;
        }
        assert(raxNext(&it) == 0 && raxEOF(&it));
        raxStop(&it);
        raxFree(t);
        assert(g_live_allocs == 0);
    }

    printf("OOM verify OK! (%d fault injection points + iterator OOM recovery verified with 0 leaks)\n", total_oom_triggers);
    return 0;
}

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#include "rax.h"

typedef struct RefEntry {
    unsigned char *k;
    size_t len;
    void *val;
} RefEntry;

typedef struct RefMap {
    RefEntry *arr;
    size_t len;
    size_t cap;
} RefMap;

static int cmp_bytes(const unsigned char *a, size_t alen, const unsigned char *b, size_t blen) {
    size_t m = alen < blen ? alen : blen;
    int c = m ? memcmp(a, b, m) : 0;
    if (c != 0) return c;
    if (alen < blen) return -1;
    if (alen > blen) return 1;
    return 0;
}

static size_t ref_lower_bound(RefMap *m, const unsigned char *k, size_t len, int *exact) {
    size_t lo = 0, hi = m->len;
    *exact = 0;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = cmp_bytes(m->arr[mid].k, m->arr[mid].len, k, len);
        if (c < 0) lo = mid + 1;
        else {
            if (c == 0) *exact = 1;
            hi = mid;
        }
    }
    return lo;
}

static int ref_insert(RefMap *m, const unsigned char *k, size_t len, void *val, void **old, int overwrite) {
    int exact = 0;
    size_t pos = ref_lower_bound(m, k, len, &exact);
    if (exact) {
        if (old) *old = m->arr[pos].val;
        if (overwrite) m->arr[pos].val = val;
        return 0;
    }
    if (m->len == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 64;
        m->arr = (RefEntry *)realloc(m->arr, m->cap * sizeof(RefEntry));
    }
    memmove(m->arr + pos + 1, m->arr + pos, (m->len - pos) * sizeof(RefEntry));
    m->arr[pos].k = (unsigned char *)malloc(len ? len : 1);
    if (len) memcpy(m->arr[pos].k, k, len);
    m->arr[pos].len = len;
    m->arr[pos].val = val;
    m->len++;
    return 1;
}

static int ref_remove(RefMap *m, const unsigned char *k, size_t len, void **old) {
    int exact = 0;
    size_t pos = ref_lower_bound(m, k, len, &exact);
    if (!exact) return 0;
    if (old) *old = m->arr[pos].val;
    free(m->arr[pos].k);
    memmove(m->arr + pos, m->arr + pos + 1, (m->len - pos - 1) * sizeof(RefEntry));
    m->len--;
    return 1;
}

static void ref_free(RefMap *m) {
    for (size_t i = 0; i < m->len; i++) free(m->arr[i].k);
    free(m->arr);
    m->arr = NULL; m->len = m->cap = 0;
}

static uint64_t g_s = 0xCAFEBABE12345678ULL;
static uint64_t xrand(void) {
    uint64_t z = (g_s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static int verify_seek_op(rax *rt, RefMap *rm, const char *op, unsigned char *k, size_t len) {
    raxIterator it;
    raxStart(&it, rt);
    if (!raxSeek(&it, op, k, len)) {
        fprintf(stderr, "raxSeek(%s) failed!\n", op);
        raxStop(&it);
        return 1;
    }

    int expected_idx = -1;
    if (rm->len > 0) {
        if (strcmp(op, "^") == 0) expected_idx = 0;
        else if (strcmp(op, "$") == 0) expected_idx = (int)rm->len - 1;
        else {
            int exact = 0;
            size_t lb = ref_lower_bound(rm, k, len, &exact);
            if (strcmp(op, "==") == 0) expected_idx = exact ? (int)lb : -1;
            else if (strcmp(op, ">=") == 0) expected_idx = (lb < rm->len) ? (int)lb : -1;
            else if (strcmp(op, ">") == 0) {
                size_t idx = exact ? lb + 1 : lb;
                expected_idx = (idx < rm->len) ? (int)idx : -1;
            } else if (strcmp(op, "<=") == 0) {
                if (exact) expected_idx = (int)lb;
                else expected_idx = (lb > 0) ? (int)lb - 1 : -1;
            } else if (strcmp(op, "<") == 0) {
                expected_idx = (lb > 0) ? (int)lb - 1 : -1;
            }
        }
    }

    int ok_next = raxNext(&it);
    if (expected_idx == -1) {
        if (ok_next != 0 || !raxEOF(&it)) {
            fprintf(stderr, "seek %s expected EOF, got item\n", op);
            raxStop(&it);
            return 1;
        }
    } else {
        if (!ok_next) {
            fprintf(stderr, "seek %s expected idx %d, got EOF\n", op, expected_idx);
            raxStop(&it);
            return 1;
        }
        if (cmp_bytes(it.key, it.key_len, rm->arr[expected_idx].k, rm->arr[expected_idx].len) != 0 ||
            it.data != rm->arr[expected_idx].val) {
            fprintf(stderr, "seek %s mismatch at idx %d\n", op, expected_idx);
            raxStop(&it);
            return 1;
        }
        /* Step up to 5 forward then check */
        int cur = expected_idx;
        for (int step = 0; step < 5; step++) {
            int n = raxNext(&it);
            cur++;
            if (cur >= (int)rm->len) {
                if (n != 0) { fprintf(stderr, "expected fwd EOF\n"); raxStop(&it); return 1; }
                break;
            }
            if (!n || cmp_bytes(it.key, it.key_len, rm->arr[cur].k, rm->arr[cur].len) != 0 ||
                it.data != rm->arr[cur].val) {
                fprintf(stderr, "fwd step mismatch after seek %s\n", op);
                raxStop(&it);
                return 1;
            }
        }
    }
    raxStop(&it);
    return 0;
}

static size_t g_cb_count = 0;
static void count_free_cb(void *v) {
    assert(v != NULL);
    g_cb_count++;
}

int main(void) {
    rax *rt = raxNew();
    RefMap rm = {0};

    /* Phase 1: Edge cases: empty key, 0x00 bytes, 0xFF bytes, prefix chains, NULL<->non-NULL transitions */
    unsigned char edge_keys[][8] = {
        {0}, {0x00}, {0x00, 0x00}, {0x00, 0xFF}, {0xFF}, {0xFF, 0x00},
        {'a'}, {'a','b'}, {'a','b','c'}, {'a','b','c','d'}, {'a','b','d'}
    };
    size_t edge_lens[] = {0, 1, 2, 2, 1, 2, 1, 2, 3, 4, 3};
    size_t nedges = sizeof(edge_lens) / sizeof(edge_lens[0]);

    for (size_t i = 0; i < nedges; i++) {
        void *v = (i % 3 == 0) ? NULL : (void *)(uintptr_t)(0x1000 + i * 2 + 1);
        int r1 = raxInsert(rt, edge_keys[i], edge_lens[i], v, NULL);
        int r2 = ref_insert(&rm, edge_keys[i], edge_lens[i], v, NULL, 1);
        assert(r1 == r2);
    }
    /* Flip NULL <-> non-NULL via overwrite and tryInsert */
    for (size_t i = 0; i < nedges; i++) {
        void *o1 = (void *)0xDEAD, *o2 = (void *)0xDEAD;
        void *nv = (i % 2 == 0) ? (void *)(uintptr_t)(0x2000 + i) : NULL;
        int r1 = raxTryInsert(rt, edge_keys[i], edge_lens[i], nv, &o1);
        int r2 = ref_insert(&rm, edge_keys[i], edge_lens[i], nv, &o2, 0);
        assert(r1 == r2 && o1 == o2);
        r1 = raxInsert(rt, edge_keys[i], edge_lens[i], nv, &o1);
        r2 = ref_insert(&rm, edge_keys[i], edge_lens[i], nv, &o2, 1);
        assert(r1 == r2 && o1 == o2);
    }

    /* Phase 2: Randomized differential fuzz (20,000 ops across mixed charsets & binary keys) */
    static const char *ops[] = {"==", ">=", ">", "<=", "<", "^", "$"};
    unsigned char kbuf[96];

    for (int iter = 0; iter < 20000; iter++) {
        uint64_t r = xrand();
        /* Generate key with controlled alphabet & length to trigger splits/merges/deep chains */
        size_t klen;
        int mode = (int)(r % 4);
        if (mode == 0) {
            klen = (size_t)((r >> 4) % 8);
            for (size_t j = 0; j < klen; j++) kbuf[j] = (unsigned char)('a' + (xrand() % 4));
        } else if (mode == 1) {
            klen = 1 + (size_t)((r >> 4) % 40);
            for (size_t j = 0; j < klen; j++) kbuf[j] = (unsigned char)('0' + (xrand() % 3));
        } else if (mode == 2) {
            klen = (size_t)((r >> 4) % 24);
            for (size_t j = 0; j < klen; j++) kbuf[j] = (unsigned char)(xrand() & 0xFF);
        } else if (rm.len > 0) {
            /* Pick existing key to exercise overwrites / deletes / exact seeks */
            size_t pick = (size_t)(xrand() % rm.len);
            klen = rm.arr[pick].len;
            if (klen) memcpy(kbuf, rm.arr[pick].k, klen);
        } else {
            klen = 0;
        }

        int action = (int)((r >> 16) % 10);
        if (action < 4) {
            void *val = ((r >> 24) % 3 == 0) ? NULL : (void *)(uintptr_t)((xrand() | 1ULL) & 0xFFFFFFFFULL);
            void *o1 = NULL, *o2 = NULL;
            int overwrite = (action != 3);
            int r1 = overwrite ? raxInsert(rt, kbuf, klen, val, &o1)
                               : raxTryInsert(rt, kbuf, klen, val, &o1);
            int r2 = ref_insert(&rm, kbuf, klen, val, &o2, overwrite);
            if (r1 != r2 || o1 != o2) {
                fprintf(stderr, "iter %d insert mismatch: r1=%d r2=%d o1=%p o2=%p\n", iter, r1, r2, o1, o2);
                return 1;
            }
        } else if (action < 7) {
            void *o1 = NULL, *o2 = NULL;
            int r1 = raxRemove(rt, kbuf, klen, &o1);
            int r2 = ref_remove(&rm, kbuf, klen, &o2);
            if (r1 != r2 || o1 != o2) {
                fprintf(stderr, "iter %d remove mismatch: r1=%d r2=%d o1=%p o2=%p\n", iter, r1, r2, o1, o2);
                return 1;
            }
        } else {
            int exact = 0;
            size_t pos = ref_lower_bound(&rm, kbuf, klen, &exact);
            void *v = raxFind(rt, kbuf, klen);
            if (exact) {
                if (v == raxNotFound || v != rm.arr[pos].val) {
                    fprintf(stderr, "iter %d find mismatch\n", iter);
                    return 1;
                }
            } else {
                if (v != raxNotFound) {
                    fprintf(stderr, "iter %d phantom find\n", iter);
                    return 1;
                }
            }
        }

        if (raxSize(rt) != rm.len) {
            fprintf(stderr, "iter %d size mismatch: %llu != %zu\n",
                    iter, (unsigned long long)raxSize(rt), rm.len);
            return 1;
        }

        if ((iter % 40) == 0) {
            for (int o = 0; o < 7; o++) {
                if (verify_seek_op(rt, &rm, ops[o], kbuf, klen)) return 1;
            }
        }
    }

    /* Full bidirectional iteration check */
    raxIterator it;
    raxStart(&it, rt);
    assert(raxSeek(&it, "^", NULL, 0));
    for (size_t i = 0; i < rm.len; i++) {
        assert(raxNext(&it) == 1);
        assert(cmp_bytes(it.key, it.key_len, rm.arr[i].k, rm.arr[i].len) == 0);
        assert(it.data == rm.arr[i].val);
        assert(raxCompare(&it, "==", rm.arr[i].k, rm.arr[i].len) == 1);
        assert(raxCompare(&it, "=", rm.arr[i].k, rm.arr[i].len) == 0);
        assert(raxCompare(&it, "=x", rm.arr[i].k, rm.arr[i].len) == 0);
        assert(raxCompare(&it, ">x", rm.arr[i].k, rm.arr[i].len) == 0);
        assert(raxCompare(&it, "", rm.arr[i].k, rm.arr[i].len) == 0);
    }
    assert(raxNext(&it) == 0 && raxEOF(&it));

    assert(raxSeek(&it, "$", NULL, 0));
    for (size_t i = rm.len; i > 0; i--) {
        assert(raxPrev(&it) == 1);
        assert(cmp_bytes(it.key, it.key_len, rm.arr[i - 1].k, rm.arr[i - 1].len) == 0);
        assert(it.data == rm.arr[i - 1].val);
    }
    assert(raxPrev(&it) == 0 && raxEOF(&it));

    /* RandomWalk smoke check */
    if (rm.len > 0) {
        assert(raxSeek(&it, "^", NULL, 0));
        assert(raxNext(&it) == 1);
        for (int w = 0; w < 100; w++) {
            assert(raxRandomWalk(&it, 0) == 1);
            void *v = raxFind(rt, it.key, it.key_len);
            assert(v != raxNotFound && v == it.data);
        }
    }
    raxStop(&it);

    /* FreeWithCallback verification */
    size_t expected_nonnull = 0;
    for (size_t i = 0; i < rm.len; i++) {
        if (rm.arr[i].val != NULL) expected_nonnull++;
    }
    g_cb_count = 0;
    raxFreeWithCallback(rt, count_free_cb);
    if (g_cb_count != expected_nonnull) {
        fprintf(stderr, "raxFreeWithCallback count %zu != expected %zu\n", g_cb_count, expected_nonnull);
        return 1;
    }
    ref_free(&rm);
    printf("Differential fuzz OK! (20000 ops + all seek ops + callback verified)\n");
    return 0;
}

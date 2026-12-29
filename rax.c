/* Rax -- A radix tree implementation.
 *
 * Version 1.2 -- 7 February 2019
 *
 * Copyright (c) 2017-2019, Salvatore Sanfilippo <antirez at gmail dot com>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define RAX_SSE2
#endif
#include "rax.h"

#ifndef RAX_MALLOC_INCLUDE
#define RAX_MALLOC_INCLUDE "rax_malloc.h"
#endif

#include RAX_MALLOC_INCLUDE

/* This is a special pointer that is guaranteed to never have the same value
 * of a radix tree node. It's used in order to report "not found" error without
 * requiring the function to have multiple return values. */
void *raxNotFound = (void*)"rax-not-found-pointer";

/* -------------------------------- Debugging ------------------------------ */

/* Turn debugging messages on/off by compiling with RAX_DEBUG_MSG macro on.
 * When RAX_DEBUG_MSG is defined by default Rax operations will emit a lot
 * of debugging info to the standard output, however you can still turn
 * debugging on/off in order to enable it only when you suspect there is an
 * operation causing a bug using the function raxSetDebugMsg(). */
#ifdef RAX_DEBUG_MSG
#define debugf(...)                                                            \
    if (raxDebugMsg) {                                                         \
        printf("%s:%s:%d:\t", __FILE__, __FUNCTION__, __LINE__);               \
        printf(__VA_ARGS__);                                                   \
        fflush(stdout);                                                        \
    }

#else
#define debugf(...)
#endif

/* By default log debug info if RAX_DEBUG_MSG is defined. */
static int raxDebugMsg = 1;

/* When debug messages are enabled, turn them on/off dynamically. By
 * default they are enabled. Set the state to 0 to disable, and 1 to
 * re-enable. */
void raxSetDebugMsg(int onoff) {
    raxDebugMsg = onoff;
}

/* A bytewise, path-compressed radix tree with sorted leaf blocks.
 *
 * Routing payload holds the parent, children[], increasing lower bounds for children
 * 1..size-1, common prefix. Child zero also accepts end-of-string. Grouping
 * adjacent byte ranges avoids splitting a sparse 256-way fanout into lots of
 * tiny allocations. Each branch consumes only its own prefix. The pivot
 * byte remains in its child's key because a range may span many bytes.
 * Only branches need parent links. An optional size_t after the eight-byte
 * header extends large prefixes. All pointer arrays precede byte streams.
 *
 * Leaf payload holds an optional presence mask, values, a common prefix,
 * then fixed-stride suffixes or a stream of (shared,tail,bytes).
 * shared counts bytes AFTER the common prefix, relative to the previous key.
 * A tag carries 3 shared bits and 5 tail bits, with byte escapes at 7/31.
 * Long suffixes get singleton blocks with the whole suffix in the prefix. This
 * bounds scratch space independently of key length, including during OOM.
 */
enum { LEAF, BRANCH, CURSOR };
enum { NO_VALUES, DENSE, SPARSE };
#define BLOCK_KEYS RAX_BLOCK_KEYS
#define SHORT_KEY RAX_ITER_STATIC_LEN
#if BLOCK_KEYS > 32 || SHORT_KEY > 255
#error "Block mask and length extensions require at most 32 keys of 255 bytes"
#endif

typedef unsigned char byte;
typedef struct {
    const byte *key;
    size_t len;
    void *value;
} Entry;

typedef struct {
    Entry rows[BLOCK_KEYS+1];
    byte keys[BLOCK_KEYS][SHORT_KEY];
} Scratch;

static inline size_t extension(size_t len) {
    return len < UINT16_MAX ? 0 : sizeof(size_t);
}

static inline void setPrefix(raxNode *n, size_t len) {
    n->prefix = len < UINT16_MAX ? (uint16_t)len : UINT16_MAX;
    if (n->prefix == UINT16_MAX) memcpy(n+1,&len,sizeof(len));
}

static inline size_t prefixLen(raxNode *n) {
    if (n->prefix != UINT16_MAX) return n->prefix;
    size_t len;
    memcpy(&len,n+1,sizeof(len));
    return len;
}

static inline byte *payload(raxNode *n) {
    return (byte *)(n+1)+extension(n->prefix);
}

static inline raxNode **links(raxNode *n) {
    return (raxNode **)payload(n);
}

static inline raxNode **children(raxNode *n) {
    return links(n)+1;
}

static inline raxNode *parentOf(raxNode *n) {
    return links(n)[0];
}

static inline byte *bounds(raxNode *n) {
    return (byte *)(children(n)+n->size);
}

static inline byte *branchPrefix(raxNode *n) {
    return bounds(n)+n->size-1;
}

static inline int compare(const byte *a, size_t alen, const byte *b, size_t blen) {
    size_t len = alen < blen ? alen : blen;
    int cmp = len ? memcmp(a,b,len) : 0;
    return cmp ? cmp : (alen > blen) - (alen < blen);
}

static size_t common(const byte *a, size_t alen, const byte *b, size_t blen) {
    size_t len = alen < blen ? alen : blen, i = 0;
    while (i < len && a[i] == b[i]) i++;
    return i;
}

static inline unsigned popcount(uint32_t mask) {
    mask -= (mask >> 1) & 0x55555555u;
    mask = (mask & 0x33333333u) + ((mask >> 2) & 0x33333333u);
    return (((mask + (mask >> 4)) & 0x0f0f0f0fu) * 0x01010101u) >> 24;
}

/* End-of-key sorts before byte zero. */
static inline unsigned route(raxNode *n, const byte *s, size_t len) {
    if (len <= prefixLen(n) || n->size == 1) return 0;
    unsigned c = s[prefixLen(n)], i = 0;
    byte *p = bounds(n);
    unsigned count = n->size-1;
    /* Contiguous pivot ranges have a direct byte-to-slot mapping. */
    if (p[count-1]-p[0] == (int)count-1) {
        if (c < p[0]) return 0;
        if (c >= p[count-1]) return count;
        return c-p[0]+1;
    }
#ifdef RAX_SSE2
    /* Multiway branches have a parent slot and at least two child pointers.
     * A short pivot vector can therefore be loaded right-aligned without
     * reading outside the allocation, even when the prefix is empty. */
    if (count <= 32) {
        __m128i target = _mm_set1_epi8((char)c);
        __m128i pivots = _mm_loadu_si128((const __m128i *)(p+count-16));
        unsigned mask = _mm_movemask_epi8(_mm_cmpeq_epi8(
                              _mm_min_epu8(pivots,target),pivots));
        if (count > 16) {
            pivots = _mm_loadu_si128((const __m128i *)p);
            unsigned first = _mm_movemask_epi8(_mm_cmpeq_epi8(
                                _mm_min_epu8(pivots,target),pivots));
            mask = first | (mask << (count-16));
        } else {
            mask >>= 16-count;
        }
        return popcount(mask);
    }
#endif
    if (count > 16) {
        unsigned hi = count;
        while (i < hi) {
            unsigned mid = (i+hi)/2;
            if (p[mid] <= c) i = mid+1;
            else hi = mid;
        }
    } else {
        while (i < count && p[i] <= c) i++;
    }
    return i;
}

static raxNode *newBranch(unsigned count, const byte *prefix, size_t len) {
    size_t base = sizeof(raxNode)+extension(len)+(count+1)*sizeof(raxNode*)+count-1;
    if (len > SIZE_MAX-base) return NULL;
    raxNode *n = rax_malloc(base+len);
    if (!n) return NULL;
    memset(n,0,sizeof(*n));
    n->kind = BRANCH;
    n->iscompr = len != 0;
    setPrefix(n,len);
    n->size = (uint16_t)count;
    if (len && prefix) memcpy(branchPrefix(n),prefix,len);
    return n;
}

static void attach(rax *rt, raxNode *parent, unsigned slot, raxNode *n) {
    if (parent) children(parent)[slot] = n;
    else rt->head = n;
    if (n->kind == BRANCH) links(n)[0] = parent;
}

static unsigned childIndex(raxNode *parent, raxNode *child) {
    unsigned i = 0;
    while (children(parent)[i] != child) i++;
    return i;
}

/* Repair branch backlinks only after a successful replacement. */
static void adopt(raxNode *n) {
    for (unsigned i = 0; i < n->size; i++) {
        raxNode *child = children(n)[i];
        if (child->kind == BRANCH) links(child)[0] = n;
    }
}

/* Expand the parent's ranges if the split consumed no new bytes. Both
 * children already exclude the common prefix. Nothing can fail after
 * publishing the branch. */
static int split(rax *rt, raxNode *parent, unsigned slot, size_t depth,
                 const byte *rightKey, raxNode *left, raxNode *right) {
    int expand = parent && !depth;
    raxNode *n = expand ? newBranch(parent->size+1,branchPrefix(parent),prefixLen(parent))
                        : newBranch(2,rightKey,depth);
    if (!n) return 0;
    if (expand) {
        raxNode *grand = parentOf(parent);
        unsigned after = parent->size-slot-1;
        memcpy(children(n),children(parent),slot*sizeof(raxNode*));
        memcpy(children(n)+slot+2,children(parent)+slot+1,after*sizeof(raxNode*));
        memcpy(bounds(n),bounds(parent),slot);
        memcpy(bounds(n)+slot+1,bounds(parent)+slot,after);
        attach(rt,grand,grand ? childIndex(grand,parent) : 0,n);
        rax_free(parent);
    } else {
        attach(rt,parent,slot,n);
        slot = 0;
        rt->numnodes++;
    }
    bounds(n)[slot] = rightKey[depth];
    children(n)[slot] = left;
    children(n)[slot+1] = right;
    adopt(n);
    rt->numnodes++;
    debugf("split at %zu, %u children\n",depth,n->size);
    return 1;
}

static inline uint32_t maskOf(raxNode *n) {
    uint32_t mask;
    memcpy(&mask,payload(n),sizeof(mask));
    return mask;
}

/* The sparse mask leaves 64-bit pointers unaligned. */
static inline byte *valueSlot(raxNode *n, unsigned i) {
    if (n->values == NO_VALUES) return NULL;
    if (n->values == DENSE) return payload(n)+i*sizeof(void*);
    uint32_t mask = maskOf(n), bit = UINT32_C(1) << i;
    if (!(mask & bit)) return NULL;
    return payload(n)+sizeof(mask)+popcount(mask & (bit-1))*sizeof(void*);
}

static inline void *valueAt(raxNode *n, unsigned i) {
    byte *slot = valueSlot(n,i);
    void *value = NULL;
    if (slot) memcpy(&value,slot,sizeof(value));
    return value;
}

static inline byte *leafPrefix(raxNode *n) {
    byte *p = (byte *)payload(n);
    if (n->values == DENSE) return p+n->size*sizeof(void*);
    if (n->values == NO_VALUES) return p;
    return p+sizeof(uint32_t)+popcount(maskOf(n))*sizeof(void*);
}

static inline byte *readRecord(byte *p, unsigned *shared, unsigned *tail) {
    unsigned tag = *p++;
    *shared = tag >> 5;
    *tail = tag & 31;
    if (*shared == 7) *shared = *p++;
    if (*tail == 31) *tail = *p++;
    return p;
}

static inline byte *emit(byte *p, unsigned shared, const byte *s, unsigned tail) {
    *p++ = (byte)(((shared < 7 ? shared : 7) << 5) | (tail < 31 ? tail : 31));
    if (shared >= 7) *p++ = (byte)shared;
    if (tail >= 31) *p++ = (byte)tail;
    if (tail) memcpy(p,s,tail);
    return p+tail;
}

/* For two-byte strides whose high nibbles are constant, keep those
 * nibbles once and store one ordered byte per pair. */
static inline byte pairBase(const byte *p) {
    return (byte)((p[0] & 0xf0) | (p[1] >> 4));
}

static inline byte pairCode(const byte *p) {
    return (byte)((p[0] << 4) | (p[1] & 15));
}

static inline void decodePair(byte *dst, const byte *stream, unsigned i) {
    byte code = stream[i+1];
    dst[0] = (byte)((stream[0] & 0xf0) | (code >> 4));
    dst[1] = (byte)((stream[0] << 4) | (code & 15));
}

/* When shrinking in place, retain the previous base prefix and permit
 * the previous stride. Removing a record can only increase its successor's
 * tail by bytes taken from that record. At most one extra length byte is
 * needed, covered by the removed header (a longer shared length already
 * had its own extension). Thus even a failed shrink realloc is harmless. */
static raxNode *pack(Entry *rows, unsigned count, raxNode *reuse) {
    size_t base = 0, encoded = 0;
    unsigned nonnull = 0, width = 0;
    uint32_t mask = 0;
    byte shared[BLOCK_KEYS];
    if (count) {
        Entry *last = rows+count-1;
        base = count == 1 ? rows->len : reuse ? prefixLen(reuse) :
               common(rows->key,rows->len,last->key,last->len);
        width = (unsigned)(rows->len-base);
    }
    for (unsigned i = 0; i < count; i++) {
        Entry *e = rows+i;
        if (e->value) {
            mask |= UINT32_C(1) << i;
            nonnull++;
        }
        if (e->len-base != width) width = 0;
        size_t lcp = i && e[-1].len && e->len ? common(e[-1].key+base,e[-1].len-base,
                                e->key+base,e->len-base) : 0;
        size_t tail = e->len-base-lcp;
        shared[i] = (byte)lcp;
        encoded += 1 + (lcp >= 7) + (tail >= 31) + tail;
    }
    int pair = width == 2;
    byte high = 0;
    if (pair) {
        high = pairBase(rows->key+base);
        for (unsigned i = 1; i < count; i++) {
            if (pairBase(rows[i].key+base) != high) { pair = 0; break; }
        }
    }
    if (count == 1) encoded = 0;
    if (pair) encoded = 1+count;
    else if (width && width*count <= encoded) encoded = width*count;
    else width = 0;
    unsigned mode = !nonnull ? NO_VALUES :
                    (count-nonnull)*sizeof(void*) > sizeof(mask) ? SPARSE : DENSE;
    size_t overhead = sizeof(raxNode)+extension(base)+encoded+
                      (mode == DENSE ? count : nonnull)*sizeof(void*)+
                      (mode == SPARSE ? sizeof(mask) : 0);
    if (base > SIZE_MAX-overhead) return NULL;
    size_t bytes = base+overhead;
    raxNode *n = reuse ? reuse : rax_malloc(bytes);
    if (!n) return NULL;
    memset(n,0,sizeof(*n));
    n->size = (uint16_t)count;
    setPrefix(n,base);
    n->values = (byte)mode;
    n->width = (byte)width;
    n->pair = pair;
    n->encoded = (uint16_t)encoded;
    n->iskey = count != 0;
    n->iscompr = base != 0;
    n->isnull = nonnull == 0;
    byte *p = (byte *)payload(n);
    if (mode == SPARSE) {
        memcpy(p,&mask,sizeof(mask));
        p += sizeof(mask);
    }
    if (mode != NO_VALUES) {
        for (unsigned i = 0; i < count; i++) {
            if (mode == SPARSE && !rows[i].value) continue;
            memcpy(p,&rows[i].value,sizeof(void*));
            p += sizeof(void*);
        }
    }
    if (base) memcpy(p,rows->key,base);
    p += base;
    if (pair) *p++ = high;
    for (unsigned i = 0; count > 1 && i < count; i++) {
        unsigned lcp = width ? 0 : shared[i];
        unsigned tail = (unsigned)(rows[i].len-base-lcp);
        const byte *s = tail ? rows[i].key+base+lcp : NULL;
        if (pair) {
            *p++ = pairCode(s);
        } else if (width) {
            memcpy(p,s,width);
            p += width;
        } else {
            p = emit(p,lcp,s,tail);
        }
    }
    assert((size_t)(p-(byte *)n) == bytes);
    if (reuse) {
        raxNode *smaller = rax_realloc(n,bytes);
        if (smaller) n = smaller;
    }
    return n;
}

/* Decode into bounded local storage. A long singleton borrows its bytes
 * from the old block until the replacement is completely constructed. */
static void unpack(raxNode *n, Scratch *tmp, unsigned start) {
    byte *base = leafPrefix(n), *p = base+prefixLen(n);
    for (unsigned i = 0; i < n->size; i++) {
        Entry *row = tmp->rows+start+i;
        row->value = valueAt(n,i);
        if (n->size == 1) {
            row->key = base;
            row->len = prefixLen(n);
            return;
        }
        byte *key = tmp->keys[start+i];
        unsigned shared = 0, tail = n->width;
        if (!tail) p = readRecord(p,&shared,&tail);
        size_t copied = prefixLen(n)+shared;
        if (copied) memcpy(key,shared ? row[-1].key : base,copied);
        if (n->pair) decodePair(key+copied,p,i);
        else if (tail) memcpy(key+copied,p,tail);
        row->key = key;
        row->len = copied+tail;
        if (!n->pair) p += tail;
    }
}

typedef struct {
    byte *record;
    unsigned matched;
} Hint;

/* Lower bound without expanding the front-coded stream. After passing an
 * entry we know exactly how many bytes matched. A longer shared prefix
 * preserves that comparison, and a shorter one passes the search key. */
static inline unsigned lowerBound(raxNode *n, const byte *s, size_t len,
                                  int *exact, Hint *hint) {
    *exact = 0;
    byte *p = leafPrefix(n);
    size_t base = prefixLen(n);
    if (base) {
        size_t min = base < len ? base : len;
        int cmp = min ? memcmp(p,s,min) : 0;
        if (cmp < 0) return n->size;
        if (cmp > 0 || len < base) return 0;
        p += base;
        s += base;
        len -= base;
    }
    if (n->size == 1) {
        *exact = !len;
        return len != 0;
    }
    if (hint) hint->record = p;
    if (n->width) {
        unsigned lo = 0, hi = n->size, width = n->width;
        if (n->pair) {
            if (hint && (len != 2 || pairBase(s) != *p)) hint->record = NULL;
            while (lo < hi) {
                unsigned mid = (hi+lo)/2;
                byte key[2];
                decodePair(key,p,mid);
                int c = compare(key,2,s,len);
                if (!c) { *exact = 1; return mid; }
                if (c < 0) lo = mid+1;
                else hi = mid;
            }
            return lo;
        }
        if (width == 2 && len == 2) {
            unsigned target = (s[0]<<8) | s[1];
            while (lo < hi) {
                unsigned mid = (hi+lo)/2;
                unsigned word = (p[2*mid]<<8) | p[2*mid+1];
                if (word == target) { *exact = 1; return mid; }
                if (word < target) lo = mid+1;
                else hi = mid;
            }
            return lo;
        }
        while (lo < hi) {
            unsigned mid = (hi+lo)/2;
            int c = compare(p+mid*width,width,s,len);
            if (!c) { *exact = 1; return mid; }
            if (c < 0) lo = mid+1;
            else hi = mid;
        }
        return lo;
    }
    size_t matched = 0;
    unsigned i = 0;
    for (; i < n->size; i++) {
        byte *record = p;
        unsigned previous = (unsigned)matched;
        unsigned shared, tail;
        p = readRecord(p,&shared,&tail);
        if (shared < matched) {
            p = record;
            break;
        }
        if (shared == matched) {
            unsigned j = 0;
            while (j < tail && matched < len && p[j] == s[matched]) {
                j++;
                matched++;
            }
            if (matched == len || (j < tail && p[j] > s[matched])) {
                *exact = matched == len && j == tail;
                p = record;
                matched = previous;
                break;
            }
        }
        p += tail;
    }
    if (hint) {
        hint->record = p;
        hint->matched = (unsigned)matched;
    }
    return i;
}

/* Equality does not need an insertion point. Search compact pairs as
 * bytes, and narrow fixed strides by their leading byte before comparing
 * full suffixes. For front coding, track the matched prefix as for lower
 * bound, with a single comparison for the likely exact tail. */
static inline void *findInLeaf(raxNode *n, const byte *s, size_t len) {
    size_t base = prefixLen(n);
    unsigned width = n->width;
    if (len < base || (width && len-base != width)) return raxNotFound;
    byte *p = leafPrefix(n);
    if (base) {
        if (base == 1 ? *p != *s : memcmp(p,s,base)) return raxNotFound;
        p += base;
        s += base;
        len -= base;
    }
    unsigned count = n->size;
    if (count <= 1) return count && !len ? valueAt(n,0) : raxNotFound;
    if (n->pair) {
        if (pairBase(s) != *p++) return raxNotFound;
        byte *match = memchr(p,pairCode(s),count);
        return match ? valueAt(n,(unsigned)(match-p)) : raxNotFound;
    }
    if (width) {
        /* Upper-bound the first byte without a data-dependent branch at
         * each probe. Equal first bytes form one contiguous run. */
        unsigned lo = 0, span = count;
        while (span > 1) {
            unsigned half = span/2;
            unsigned probe = lo+half;
            lo = p[probe*width] <= s[0] ? probe : lo;
            span -= half;
        }
        for (;;) {
            byte *key = p+lo*width;
            if (*key != *s) break;
            if (!memcmp(key,s,width)) return valueAt(n,lo);
            if (!lo) break;
            lo--;
        }
        return raxNotFound;
    }
    unsigned matched = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned shared, tail;
        p = readRecord(p,&shared,&tail);
        if (shared < matched) break;
        if (shared == matched) {
            if (!tail) {
                if (!len) return valueAt(n,i);
            } else if (matched == len || *p > s[matched]) {
                break;
            } else if (*p == s[matched]) {
                if (len-matched == tail && !memcmp(p,s+matched,tail))
                    return valueAt(n,i);
                unsigned j = 1;
                matched++;
                while (j < tail && matched < len && p[j] == s[matched]) {
                    j++;
                    matched++;
                }
                if (matched == len || (j < tail && p[j] > s[matched])) break;
            }
        }
        p += tail;
    }
    return raxNotFound;
}

void *raxFind(rax *rt, unsigned char *s, size_t len) {
    raxNode *n = rt->head;
    while (n->kind == BRANCH) {
        size_t d = prefixLen(n);
        if (d && (len < d || (d == 1 ? *branchPrefix(n) != *s :
                             memcmp(branchPrefix(n),s,d)))) return raxNotFound;
        n = children(n)[route(n,s,len)];
        if (d) { s += d; len -= d; }
    }
    return findInLeaf(n,s,len);
}

rax *raxNew(void) {
    rax *rt = rax_malloc(sizeof(*rt));
    if (rt) {
        rt->head = pack(NULL,0,NULL);
        if (rt->head) {
            rt->numele = 0;
            rt->numnodes = 1;
            return rt;
        }
        rax_free(rt);
    }
    errno = ENOMEM;
    return NULL;
}

uint64_t raxSize(rax *rt) {
    return rt->numele;
}

/* Destructive postorder. The branch's remaining count doubles as its
 * traversal position, so freeing deep prefix chains cannot run out of stack. */
static void releaseTree(raxNode *n, void (*cb)(void *)) {
    raxNode *parent = NULL;
    while (n) {
        if (n->kind == BRANCH && n->size) {
            parent = n;
            n = children(n)[--n->size];
            continue;
        }
        if (n->kind == BRANCH) parent = parentOf(n);
        else if (cb) {
            for (unsigned i = 0; i < n->size; i++) {
                void *value = valueAt(n,i);
                if (value) cb(value);
            }
        }
        rax_free(n);
        n = parent;
    }
}

void raxFreeWithCallback(rax *rt, void (*cb)(void *)) {
    releaseTree(rt->head,cb);
    rax_free(rt);
}

void raxFree(rax *rt) {
    raxFreeWithCallback(rt,NULL);
}

/* Split on the differing byte nearest the median, never cutting through
 * keys that have the same byte at the decision point. */
static unsigned partitionRows(Entry *rows, unsigned count, size_t *depth) {
    Entry *last = rows+count-1;
    size_t d = *depth = common(rows->key,rows->len,last->key,last->len);
    unsigned mid = count/2, lo = mid, hi = mid+1;
    byte pivot = rows[mid].key[d];
    while (lo && rows[lo-1].len > d && rows[lo-1].key[d] == pivot) lo--;
    while (hi < count && rows[hi].key[d] == pivot) hi++;
    return lo && (hi == count || count-lo <= hi) ? lo : hi;
}

static void consume(Entry *rows, unsigned count, size_t depth) {
    for (unsigned i = 0; i < count; i++) {
        rows[i].key += depth;
        rows[i].len -= depth;
    }
}

/* A long key can land inside a short-key block. Peel off sibling ranges
 * until the remaining suffix fits the scratch space or stands alone.
 * The old leaf stays live (and owns any borrowed singleton) throughout. */
static raxNode *isolateLong(Entry *rows, unsigned count, unsigned pos,
                            unsigned *nodes) {
    struct Part {
        Entry *rows;
        unsigned count;
        const byte *right;
        size_t depth;
        int left;
    } parts[BLOCK_KEYS];
    unsigned levels = 0;
    while (count > 1 && (rows[pos].len > SHORT_KEY || count > BLOCK_KEYS)) {
        struct Part *part = parts+levels++;
        unsigned cut = partitionRows(rows,count,&part->depth);
        part->right = rows[cut].key;
        consume(rows,count,part->depth);
        part->left = pos >= cut;
        if (part->left) {
            part->rows = rows;
            part->count = cut;
            pos -= cut;
            rows += cut;
            count -= cut;
        } else {
            part->rows = rows+cut;
            part->count = count-cut;
            count = cut;
        }
    }
    rax privateTree;
    privateTree.head = pack(rows,count,NULL);
    if (!privateTree.head) return NULL;
    privateTree.numnodes = 1;
    while (levels) {
        struct Part *part = parts+--levels;
        raxNode *sibling = pack(part->rows,part->count,NULL);
        raxNode *subtree = privateTree.head;
        if (!sibling || !split(&privateTree,NULL,0,part->depth,part->right,
                               part->left ? sibling : subtree,
                               part->left ? subtree : sibling)) {
            if (sibling) rax_free(sibling);
            releaseTree(subtree,NULL);
            return NULL;
        }
    }
    *nodes = (unsigned)privateTree.numnodes;
    return privateTree.head;
}

/* The common case needs only two copies of untouched stream spans.
 * Inserting a key changes at most the following entry's LCP. Its new
 * LCP cannot be smaller, since the new key lies between the neighbors. */
static raxNode *spliceEntry(raxNode *n, Entry *e, unsigned pos, Hint *hint) {
    byte *base = leafPrefix(n);
    byte *start = base+prefixLen(n);
    byte *end = start+n->encoded;
    const byte *suffix = e->key+prefixLen(n);
    unsigned length = (unsigned)(e->len-prefixLen(n));
    byte buf[2*(SHORT_KEY+3)];
    byte *before, *after, *out = buf;
    if (n->pair) {
        before = after = start+1+pos;
        *out++ = pairCode(suffix);
    } else if (n->width) {
        before = after = start+pos*n->width;
        memcpy(out,suffix,length);
        out += length;
    } else {
        before = after = hint->record;
        unsigned matched = hint->matched;
        out = emit(out,matched,suffix+matched,length-matched);
        if (before < end) {
            unsigned shared, tail;
            byte *next = readRecord(before,&shared,&tail);
            if (shared == matched) {
                unsigned delta = (unsigned)common(suffix+shared,length-shared,next,tail);
                if (delta) {
                    out = emit(out,shared+delta,next+delta,tail-delta);
                    after = next+tail;
                }
            }
        }
    }
    size_t bytes = (size_t)(end-(byte *)n)-(after-before)+(out-buf);
    if (n->values == DENSE) bytes += sizeof(void*);
    raxNode *dst = rax_malloc(bytes);
    if (!dst) return NULL;
    *dst = *n;
    dst->size++;
    dst->encoded = (uint16_t)(n->encoded-(after-before)+(out-buf));
    if (n->values == DENSE) {
        void **vals = (void **)payload(dst);
        void **old = (void **)payload(n);
        memcpy(vals,old,pos*sizeof(void*));
        vals[pos] = e->value;
        memcpy(vals+pos+1,old+pos,(n->size-pos)*sizeof(void*));
    }
    byte *p = leafPrefix(dst);
    memcpy(p,base,before-base);
    p += before-base;
    memcpy(p,buf,out-buf);
    memcpy(p+(out-buf),after,end-after);
    return dst;
}

static int insert(rax *rt, byte *s, size_t len, void *value, void **old,
                  int overwrite) {
    raxNode *n = rt->head, *parent = NULL;
    unsigned slot = 0;
    if (!len) s = (byte *)""; /* Also support NULL as the empty key. */
    while (n->kind == BRANCH) {
        byte *prefix = branchPrefix(n);
        size_t d = prefixLen(n);
        if (len < d || (d && memcmp(s,prefix,d))) {
            size_t depth = common(prefix,d,s,len);
            int first = depth == len || s[depth] < prefix[depth];
            Entry added = {s+depth,len-depth,value};
            raxNode *leaf = pack(&added,1,NULL);
            if (!leaf) goto oom;
            raxNode *trim = n;
            if (depth) {
                trim = newBranch(n->size,prefix+depth,d-depth);
                if (!trim) { rax_free(leaf); goto oom; }
                memcpy(children(trim),children(n),n->size*sizeof(raxNode*)+n->size-1);
            }
            if (!split(rt,parent,slot,depth,first ? prefix : s,
                       first ? leaf : trim,first ? trim : leaf)) {
                if (depth) rax_free(trim);
                rax_free(leaf);
                goto oom;
            }
            if (depth) {
                adopt(trim);
                rax_free(n);
            }
            rt->numele++;
            return 1;
        }
        parent = n;
        slot = route(n,s,len);
        n = children(n)[slot];
        s += d;
        len -= d;
    }
    Entry added = {s,len,value};
    int exact;
    Hint hint = {NULL,0};
    unsigned pos = lowerBound(n,s,len,&exact,&hint);
    if (!exact && hint.record && n->size && n->size < BLOCK_KEYS &&
        len <= SHORT_KEY && (!n->width || len-prefixLen(n) == n->width) &&
        (value ? n->values == DENSE : n->values == NO_VALUES)) {
        raxNode *dst = spliceEntry(n,&added,pos,&hint);
        if (!dst) goto oom;
        attach(rt,parent,slot,dst);
        rax_free(n);
        rt->numele++;
        return 1;
    }
    if (exact) {
        void *previous = valueAt(n,pos);
        if (old) *old = previous;
        errno = 0;
        if (!overwrite || value == previous) return 0;
        if (value && previous) {
            memcpy(valueSlot(n,pos),&value,sizeof(value));
            return 0;
        }
    }
    Scratch tmp;
    Entry *rows = tmp.rows;
    unpack(n,&tmp,0);
    unsigned count = n->size;
    if (!exact) {
        memmove(rows+pos+1,rows+pos,(count-pos)*sizeof(*rows));
        count++;
    }
    rows[pos] = added;
    raxNode *replacement;
    if (count > 1 && (len > SHORT_KEY || prefixLen(n) > SHORT_KEY)) {
        unsigned longpos = len > SHORT_KEY ? pos : 1-pos;
        unsigned nodes;
        replacement = isolateLong(rows,count,longpos,&nodes);
        if (!replacement) goto oom;
        rt->numnodes += nodes-1;
        attach(rt,parent,slot,replacement);
    } else if (count <= BLOCK_KEYS) {
        replacement = pack(rows,count,NULL);
        if (!replacement) goto oom;
        attach(rt,parent,slot,replacement);
    } else {
        size_t depth;
        unsigned cut = partitionRows(rows,count,&depth);
        const byte *rightKey = rows[cut].key;
        consume(rows,count,depth);
        raxNode *left = pack(rows,cut,NULL);
        if (!left) goto oom;
        raxNode *right = pack(rows+cut,count-cut,NULL);
        if (!right || !split(rt,parent,slot,depth,rightKey,left,right)) {
            rax_free(left);
            if (right) rax_free(right);
            goto oom;
        }
    }
    rax_free(n);
    if (!exact) rt->numele++;
    return !exact;
oom:
    errno = ENOMEM;
    return 0;
}

int raxInsert(rax *rt, byte *s, size_t len, void *value, void **old) {
    return insert(rt,s,len,value,old,1);
}

int raxTryInsert(rax *rt, byte *s, size_t len, void *value, void **old) {
    return insert(rt,s,len,value,old,0);
}

/* Fuse the last child with its parent when the new suffixes still fit.
 * If allocation fails, or a multi-key block would exceed the scratch
 * limit, a unary branch keeps the shared bytes without allocating. */
static raxNode *prepend(raxNode *branch, raxNode *child) {
    size_t d = prefixLen(branch), len = prefixLen(child);
    if (!d) return child;
    size_t total = d+len;
    raxNode *n;
    if (child->kind == BRANCH) {
        n = newBranch(child->size,NULL,total);
        if (!n) return NULL;
        memcpy(children(n),children(child),child->size*sizeof(raxNode*)+child->size-1);
        memcpy(branchPrefix(n),branchPrefix(branch),d);
        memcpy(branchPrefix(n)+d,branchPrefix(child),len);
        adopt(n);
    } else {
        byte *base = leafPrefix(child);
        size_t values = (size_t)(base-payload(child));
        if (child->size > 1) {
            if (total > SHORT_KEY) return NULL;
            if (child->width) {
                if (total+child->width > SHORT_KEY) return NULL;
            } else {
                byte *p = base+len;
                for (unsigned i = 0; i < child->size; i++) {
                    unsigned shared, tail;
                    p = readRecord(p,&shared,&tail);
                    if (total+shared+tail > SHORT_KEY) return NULL;
                    p += tail;
                }
            }
        }
        n = rax_malloc(sizeof(*n)+extension(total)+values+total+child->encoded);
        if (!n) return NULL;
        *n = *child;
        setPrefix(n,total);
        n->iscompr = 1;
        memcpy(payload(n),payload(child),values);
        memcpy(payload(n)+values,branchPrefix(branch),d);
        memcpy(payload(n)+values+d,base,len+child->encoded);
    }
    rax_free(child);
    return n;
}

/* Remove a child and its pivot. The surviving side takes over its range. */
static void dropChild(rax *rt, raxNode *n, unsigned slot) {
    rt->numnodes--;
    while (n->size == 1) {
        raxNode *parent = parentOf(n);
        if (!parent) {
            memset(n,0,sizeof(*n)); /* Empty root even under persistent OOM. */
            raxNode *empty = rax_realloc(n,sizeof(*n));
            if (empty) rt->head = empty;
            return;
        }
        slot = childIndex(parent,n);
        rax_free(n);
        rt->numnodes--;
        n = parent;
    }
    raxNode *parent = parentOf(n);
    unsigned index = parent ? childIndex(parent,n) : 0;
    if (n->size == 2) {
        raxNode *only = prepend(n,children(n)[1-slot]);
        if (only) {
            attach(rt,parent,index,only);
            rax_free(n);
            rt->numnodes--;
            return;
        }
    }
    byte *p = bounds(n);
    unsigned pivot = slot ? slot-1 : 0;
    memmove(children(n)+slot,children(n)+slot+1,(n->size-slot-1)*sizeof(raxNode*));
    memmove(p+pivot,p+pivot+1,n->size-2-pivot+prefixLen(n));
    n->size--;
    memmove(bounds(n),p,n->size-1+prefixLen(n));
    size_t bytes = (size_t)(branchPrefix(n)-(byte *)n)+prefixLen(n);
    raxNode *smaller = rax_realloc(n,bytes);
    if (smaller) {
        attach(rt,parent,index,smaller);
        adopt(smaller);
    }
}

int raxRemove(rax *rt, byte *s, size_t len, void **old) {
    raxNode *parent = NULL, *n = rt->head;
    unsigned slot = 0;
    while (n->kind == BRANCH) {
        size_t d = prefixLen(n);
        if (d && (len < d || memcmp(branchPrefix(n),s,d))) return 0;
        parent = n;
        slot = route(n,s,len);
        n = children(n)[slot];
        if (d) { s += d; len -= d; }
    }
    int exact;
    unsigned pos = lowerBound(n,s,len,&exact,NULL);
    if (!exact) return 0;
    if (old) *old = valueAt(n,pos);
    rt->numele--;
    if (n->size == 1 && parent) {
        rax_free(n);
        dropChild(rt,parent,slot);
        return 1;
    }
    Scratch tmp;
    unsigned count = n->size-1;
    /* Leave headroom for the next insert to avoid oscillating at capacity.
     * Decode a candidate pair in key order, keeping the surviving rows of
     * n contiguous so a failed merge needs no second decode. */
    raxNode *sibling = NULL;
    unsigned start = 0, first = slot;
    if (parent && count <= BLOCK_KEYS/2) {
        for (unsigned side = 0; side < 2; side++) {
            if ((!side && !slot) || (side && slot+1 == parent->size)) continue;
            unsigned other = side ? slot+1 : slot-1;
            raxNode *sib = children(parent)[other];
            if (sib->kind != LEAF || prefixLen(sib) > SHORT_KEY ||
                count+sib->size > BLOCK_KEYS*7/8) continue;
            sibling = sib;
            if (!side) {
                start = sib->size;
                first = other;
            }
            unpack(sib,&tmp,side ? n->size : 0);
            break;
        }
    }
    unpack(n,&tmp,start);
    Entry *rows = tmp.rows+start;
    unsigned after = count-pos;
    if (sibling && !start) after += sibling->size;
    memmove(rows+pos,rows+pos+1,after*sizeof(Entry));
    if (sibling) {
        raxNode *merged = pack(tmp.rows,count+sibling->size,NULL);
        if (merged) {
            children(parent)[first] = merged;
            rax_free(n);
            rax_free(sibling);
            dropChild(rt,parent,first+1);
            return 1;
        }
    }
    attach(rt,parent,slot,pack(rows,count,n));
    return 1;
}

void raxStart(raxIterator *it, rax *rt) {
    memset(it,0,sizeof(*it));
    it->flags = RAX_ITER_EOF;
    it->rt = rt;
    it->key = it->key_static_string;
    it->key_max = sizeof(it->key_static_string);
    it->cursor.kind = CURSOR;
    it->cursor.iskey = 1;
    it->cursor.size = 1;
}

void raxStop(raxIterator *it) {
    if (it->key != it->key_static_string) rax_free(it->key);
}

int raxEOF(raxIterator *it) {
    return it->flags & RAX_ITER_EOF;
}

/* No cursor field changes until the last fallible operation succeeds.
 * Growth within a block can happen when a longer suffix follows a short
 * key. Preserve the already decoded bytes when leaving static storage. */
static int reserveKey(raxIterator *it, size_t need) {
    if (need <= it->key_max) return 1;
    int local = it->key == it->key_static_string;
    byte *key = rax_realloc(local ? NULL : it->key,need);
    if (!key) {
        errno = ENOMEM;
        return 0;
    }
    if (local) memcpy(key,it->key,it->key_len);
    it->key = key;
    it->key_max = need;
    return 1;
}

static inline void setRecord(raxIterator *it, unsigned index, byte *next, size_t len) {
    it->next = next;
    it->key_len = len;
    it->index = index;
    it->data = valueAt(it->block,index);
    it->cursor.isnull = it->data == NULL;
}

static inline int advanceRecord(raxIterator *it, raxNode *n, unsigned index) {
    unsigned shared = 0, tail = n->width;
    byte *p = it->next;
    if (!tail) p = readRecord(p,&shared,&tail);
    size_t start = it->depth+prefixLen(n)+shared;
    if (start+tail > it->key_max && !reserveKey(it,start+tail)) return 0;
    if (n->pair) decodePair(it->key+start,p,index);
    else if (tail) memcpy(it->key+start,p,tail);
    setRecord(it,index,n->pair ? p : p+tail,start+tail);
    return 1;
}

/* Build offsets lazily on the first reverse step. Recover just the bytes
 * not shared with the current key, walking backwards to their owners. */
static int retreatRecord(raxIterator *it, raxNode *n, unsigned index) {
    size_t base = it->depth+prefixLen(n);
    byte *start = leafPrefix(n)+prefixLen(n);
    unsigned shared = 0, tail = n->width;
    byte *p;
    uint16_t offsets[BLOCK_KEYS];
    if (tail) {
        p = n->pair ? start : start+index*tail;
    } else {
        if (!it->indexed) {
            p = start;
            for (unsigned i = 0; i < n->size; i++) {
                offsets[i] = (uint16_t)(p-start);
                p = readRecord(p,&shared,&tail);
                p += tail;
            }
        }
        unsigned off = it->indexed ? it->offsets[index] : offsets[index];
        p = readRecord(start+off,&shared,&tail);
    }
    size_t len = base+shared+tail;
    if (len > it->key_max && !reserveKey(it,len)) return 0;
    if (!n->width && !it->indexed) {
        memcpy(it->offsets,offsets,n->size*sizeof(*offsets));
        it->indexed = n->size;
    }
    if (n->pair) decodePair(it->key+base,p,index);
    else if (tail) memcpy(it->key+base+shared,p,tail);
    setRecord(it,index,n->pair ? p : p+tail,len);
    if (shared) {
        unsigned keep, unused;
        readRecord(start+it->offsets[index+1],&keep,&unused);
        while (shared > keep) {
            unsigned need = shared;
            p = readRecord(start+it->offsets[--index],&shared,&tail);
            if (shared < need) memcpy(it->key+base+shared,p,need-shared);
            else shared = need;
        }
    }
    return 1;
}

/* Parent links let a seek finish all comparisons (even against it->key)
 * before reconstructing the path. Only the target record determines the
 * required capacity. */
static int position(raxIterator *it, raxNode *parent, unsigned slot,
                    raxNode *n, unsigned index, size_t depth) {
    byte *base = leafPrefix(n), *start = base+prefixLen(n);
    byte *p = n->pair ? start : start+index*n->width;
    size_t prefix = depth+prefixLen(n);
    unsigned shared = 0, tail = n->width;
    if (!tail && n->size > 1) {
        for (unsigned i = 0; i <= index; i++) {
            p = readRecord(p,&shared,&tail);
            if (i < index) p += tail;
        }
    }
    size_t len = prefix+shared+tail;
    if (!reserveKey(it,len)) return 0;
    it->parent = parent;
    it->child = slot;
    it->block = n;
    it->depth = depth;
    it->indexed = 0;
    it->node = &it->cursor;
    size_t off = depth;
    for (raxNode *a = parent; off; a = parentOf(a)) {
        size_t d = prefixLen(a);
        off -= d;
        if (d) memcpy(it->key+off,branchPrefix(a),d);
    }
    if (prefixLen(n)) memcpy(it->key+depth,base,prefixLen(n));
    if (shared) {
        /* An earlier tail can be longer than the sought key. Only its
         * contribution to the final shared prefix fits the buffer. */
        byte *q = start;
        for (unsigned i = 0; i < index; i++) {
            unsigned skip, bytes;
            q = readRecord(q,&skip,&bytes);
            if (skip < shared) {
                unsigned take = bytes < shared-skip ? bytes : shared-skip;
                if (take) memcpy(it->key+prefix+skip,q,take);
            }
            q += bytes;
        }
    }
    if (n->pair) decodePair(it->key+prefix,p,index);
    else if (tail) memcpy(it->key+prefix+shared,p,tail);
    setRecord(it,index,n->pair ? p : p+tail,len);
    return 1;
}

/* The callback visits physical nodes, excluding the root. A relocated
 * branch also changes the upward links of its immediate branch children. */
static raxNode *visit(raxIterator *it, raxNode *parent, unsigned slot) {
    raxNode *n = children(parent)[slot];
    if (it->node_cb && it->node_cb(&n)) {
        attach(it->rt,parent,slot,n);
        if (n->kind == BRANCH) adopt(n);
    }
    return n;
}

static int neighbor(raxIterator *it, raxNode *parent, unsigned slot, size_t depth, int forward) {
    while (parent) {
        if (forward ? slot+1 < parent->size : slot > 0) {
            slot = forward ? slot+1 : slot-1;
            raxNode *n = forward ? visit(it,parent,slot) : children(parent)[slot];
            while (n->kind == BRANCH) {
                depth += prefixLen(n);
                parent = n;
                slot = forward ? 0 : n->size-1;
                n = forward ? visit(it,parent,slot) : children(parent)[slot];
            }
            return position(it,parent,slot,n,forward ? 0 : n->size-1,depth);
        }
        raxNode *child = parent;
        depth -= prefixLen(child);
        parent = parentOf(child);
        if (parent) slot = childIndex(parent,child);
    }
    it->flags |= RAX_ITER_EOF;
    return 1;
}

static int seek(raxIterator *it, const char *op, byte *s, size_t len) {
    char dir = op ? op[0] : 0;
    int edge = dir == '^' ? -1 : dir == '$' ? 1 : 0;
    if (!edge && dir != '=' && dir != '>' && dir != '<') {
        errno = 0;
        return 0;
    }
    it->flags = (it->flags & RAX_ITER_SAFE) | RAX_ITER_JUST_SEEKED;
    if (!it->rt->numele) {
        it->flags |= RAX_ITER_EOF;
        return 1;
    }
    /* Delay changing the key buffer: s may be it->key, even if its old
     * physical block was deleted before this seek. */
    raxNode *parent = NULL, *n = it->rt->head;
    unsigned slot = 0;
    size_t depth = 0;
    while (n->kind == BRANCH) {
        if (!edge && prefixLen(n)) {
            size_t min = len < prefixLen(n) ? len : prefixLen(n);
            int c = min ? memcmp(s,branchPrefix(n),min) : 0;
            if (c) edge = c < 0 ? -1 : 1;
            else if (len < prefixLen(n)) edge = -1;
        }
        parent = n;
        slot = edge < 0 ? 0u : edge > 0 ? (unsigned)(n->size-1) : route(n,s,len);
        size_t d = prefixLen(n);
        if (!edge && d) { s += d; len -= d; }
        depth += d;
        n = dir == '^' ? visit(it,parent,slot) : children(parent)[slot];
    }
    if (dir == '^' || dir == '$')
        return position(it,parent,slot,n,dir == '^' ? 0 : n->size-1,depth);
    int exact = 0;
    unsigned pos = edge < 0 ? 0 : edge > 0 ? n->size : lowerBound(n,s,len,&exact,NULL);
    if (dir == '=') {
        if (!exact) { it->flags |= RAX_ITER_EOF; return 1; }
    } else if (dir == '<') {
        if (!exact || op[1] != '=') {
            if (!pos) return neighbor(it,parent,slot,depth,0);
            pos--;
        }
    } else {
        if (exact && op[1] != '=') pos++;
        if (pos == n->size) return neighbor(it,parent,slot,depth,1);
    }
    return position(it,parent,slot,n,pos,depth);
}

int raxSeek(raxIterator *it, const char *op, byte *s, size_t len) {
    int flags = it->flags;
    if (seek(it,op,s,len)) return 1;
    it->flags = flags;
    return 0;
}

static inline int step(raxIterator *it, int forward) {
    if (it->flags & RAX_ITER_EOF) { errno = 0; return 0; }
    if (it->flags & RAX_ITER_SAFE) {
        int first = it->flags & RAX_ITER_JUST_SEEKED;
        const char *op = forward ? (first ? ">=" : ">") : (first ? "<=" : "<");
        if (!raxSeek(it,op,it->key,it->key_len)) return 0;
        it->flags &= ~RAX_ITER_JUST_SEEKED;
    } else if (it->flags & RAX_ITER_JUST_SEEKED) {
        it->flags &= ~RAX_ITER_JUST_SEEKED;
        return 1;
    } else {
        raxNode *n = it->block;
        unsigned i = it->index;
        if (forward && i+1 < n->size) return advanceRecord(it,n,i+1);
        if (!forward && i) return retreatRecord(it,n,i-1);
        if (!neighbor(it,it->parent,it->child,it->depth,forward)) return 0;
    }
    if (it->flags & RAX_ITER_EOF) { errno = 0; return 0; }
    return 1;
}

int raxNext(raxIterator *it) { return step(it,1); }
int raxPrev(raxIterator *it) { return step(it,0); }

int raxRandomWalk(raxIterator *it, size_t steps) {
    if (!it->rt->numele) {
        it->flags |= RAX_ITER_EOF;
        return 0;
    }
    if (!steps) steps = 1 + rand() % (2*(1+(size_t)log((double)it->rt->numele)));
    raxNode *n = it->rt->head, *parent = NULL;
    unsigned slot = 0;
    if (!(it->flags & RAX_ITER_EOF)) {
        if (it->flags & RAX_ITER_SAFE) {
            size_t len = it->key_len;
            byte *s = it->key;
            while (n->kind == BRANCH) {
                size_t d = prefixLen(n);
                if (len < d || (d && memcmp(branchPrefix(n),s,d))) break;
                parent = n;
                slot = route(n,s,len);
                n = children(n)[slot];
                s += d;
                len -= d;
            }
        } else {
            n = it->block;
            parent = it->parent;
            slot = it->child;
        }
    }
    do {
        if (n->kind == LEAF && parent) n = parent;
        while (n->kind == BRANCH) {
            parent = parentOf(n);
            slot = rand() % (n->size+(parent != NULL));
            if (slot == n->size) n = parent;
            else {
                parent = n;
                n = children(n)[slot];
            }
        }
    } while (--steps);
    size_t depth = 0;
    for (raxNode *a = parent; a; a = parentOf(a)) depth += prefixLen(a);
    if (!position(it,parent,slot,n,rand()%n->size,depth)) return 0;
    it->flags &= RAX_ITER_SAFE;
    return 1;
}

int raxCompare(raxIterator *it, const char *op, byte *key, size_t len) {
    if (!op || !op[0]) return 0;
    if (op[0] == '=') {
        if (op[1] != '=' || op[2]) return 0;
    } else if (op[0] == '>' || op[0] == '<') {
        if (op[1] && (op[1] != '=' || op[2])) return 0;
    } else return 0;
    int c = compare(it->key,it->key_len,key,len);
    if (!c) return op[1] == '=';
    return c > 0 ? op[0] == '>' : op[0] == '<';
}

void raxSetData(raxNode *n, void *data) {
    if (n->kind == CURSOR) {
        raxIterator *it = (raxIterator *)((byte *)n - offsetof(raxIterator,cursor));
        int flags = it->flags;
        /* A safe cursor can outlive its key. Do not resurrect a deletion. */
        if (flags & RAX_ITER_SAFE) {
            if (!raxSeek(it,"==",it->key,it->key_len)) return;
            int missing = raxEOF(it);
            it->flags = flags;
            if (missing) { errno = ENOENT; return; }
        }
        errno = 0;
        int inserted = raxInsert(it->rt,it->key,it->key_len,data,NULL);
        if (!inserted && errno == ENOMEM) return;
        /* An overwrite may have moved the block. The unchanged length
         * guarantees that refreshing the cursor needs no allocation. */
        raxSeek(it,"==",it->key,it->key_len);
        it->flags = flags;
    } else if (n->kind == LEAF && n->size == 1 && n->values == DENSE) {
        memcpy(valueSlot(n,0),&data,sizeof(data));
        n->isnull = data == NULL;
    } else {
        /* A multi-key physical block does not identify a single value. */
        errno = EINVAL;
    }
}

unsigned long raxTouch(raxNode *root) {
    unsigned long sum = 0;
    raxNode *n = root, *parent = NULL;
    unsigned slot = 0;
    if (root->kind == CURSOR) {
        raxIterator *it = (raxIterator *)((byte *)root - offsetof(raxIterator,cursor));
        return (unsigned long)(uintptr_t)it->data;
    }
    for (;;) {
        if (n->kind == BRANCH) {
            parent = n;
            slot = 0;
            n = children(n)[0];
            continue;
        }
        for (unsigned i = 0; i < n->size; i++)
            sum += (unsigned long)(uintptr_t)valueAt(n,i);
        while (parent && ++slot == parent->size) {
            if (parent == root) return sum;
            n = parent;
            parent = parentOf(n);
            slot = childIndex(parent,n);
        }
        if (!parent) return sum;
        sum += bounds(parent)[slot-1];
        n = children(parent)[slot];
    }
}

void raxShow(rax *rt) {
    raxIterator it;
    raxStart(&it,rt);
    printf("rax: %llu keys, %llu nodes\n",(unsigned long long)rt->numele,
           (unsigned long long)rt->numnodes);
    if (raxSeek(&it,"^",NULL,0)) {
        while (raxNext(&it)) {
            if (!it.index) printf("  block (%u keys, %zu shared bytes)\n",
                                  it.block->size,prefixLen(it.block));
            printf("    \"");
            for (size_t i = 0; i < it.key_len; i++) {
                unsigned c = it.key[i];
                if (c >= 32 && c < 127 && c != '"' && c != '\\') putchar(c);
                else printf("\\x%02x",c);
            }
            printf("\" -> %p\n",it.data);
        }
    }
    raxStop(&it);
}

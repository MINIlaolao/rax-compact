# Rax — Compact Relative-Prefix Hybrid Fork

A memory-compressed, source-compatible fork of [`antirez/rax`](https://github.com/antirez/rax) (ANSI C99 radix tree used in Redis) that cuts real Linux memory usage by **58%–74%** while speeding up lookups and iteration, licensed under the original **BSD 2-Clause** license.

---

## Real Linux Benchmark Results

Measured on **Ubuntu 22.04 x86_64**, **GCC 11.4.0** (`-O2 -std=c99`), across **9 workloads (690,000 live keys total)** with **full 64-bit arbitrary high-bit `void *` values** (no small-integer pointer compression) and `fork()`-isolated processes per workload to prevent cross-workload allocator reuse bias.

### Aggregate Totals (Upstream `1927550` vs This Fork)

| Allocator (Real Linux) | Metric | Upstream `antirez/rax` | This Fork | Reduction |
|---|---|---:|---:|---:|
| **glibc 2.35** | `malloc_usable_size` | 41.42 MB | **10.71 MB** | **−74.15%** (3.87× smaller) |
| **glibc 2.35** | True OS `VmRSS` delta | 62.41 MB | **17.97 MB** | **−71.21%** (3.47× smaller) |
| **jemalloc 5.2.1** (`LD_PRELOAD`) | `malloc_usable_size` | 32.37 MB | **11.30 MB** | **−65.11%** (2.87× smaller) |
| **jemalloc 5.2.1** (`LD_PRELOAD`) | True OS `VmRSS` delta | 46.70 MB | **19.68 MB** | **−57.86%** (2.37× smaller) |
| **Heap allocations** | Live `malloc` count | 1,284,485 | **37,884** | **−97.05%** (33.9× fewer) |

### Per-Workload Breakdown (Real Linux glibc 2.35 & jemalloc 5.2.1)

| Workload | Live Keys | glibc usable B/k (Up → New) | glibc `VmRSS` B/k (Up → New) | jemalloc usable B/k (Up → New) | jemalloc `VmRSS` B/k (Up → New) | Fwd Iter (glibc ms) |
|---|---:|---:|---:|---:|---:|---:|
| `W1_seq_int_nonnull` (8B seq + 8B ptr) | 100,000 | 35.58 → **10.85** | 46.90 → **14.91** | 26.67 → **10.36** | 35.35 → **15.52** | 3.6 → **1.4** |
| `W2_seq_int_null` (8B seq + `NULL`) | 100,000 | 35.58 → **2.85** | 46.90 → **6.80** | 18.67 → **2.36** | 28.43 → **7.91** | 3.8 → **1.2** |
| `W3_redis_prefixed` (24–40B keys) | 100,000 | 76.99 → **24.45** | 100.97 → **31.13** | 67.17 → **26.35** | 78.77 → **33.63** | 18.2 → **3.0** |
| `W4_random_bin16` (16B rand + 8B ptr) | 100,000 | 78.93 → **24.19** | 107.23 → **34.49** | 63.49 → **26.14** | 75.82 → **34.41** | 23.7 → **2.8** |
| `W5_random_bin16_nul` (16B rand + `NULL`) | 100,000 | 78.91 → **16.14** | 107.23 → **26.46** | 55.46 → **17.30** | 67.95 → **23.67** | 19.3 → **2.5** |
| `W6_url_paths` (45–80B URLs) | 50,000 | 67.19 → **21.40** | 93.80 → **29.82** | 68.97 → **22.99** | 84.54 → **31.95** | 4.8 → **1.7** |
| `W7_short_dense` (6–7B dense alnum) | 100,000 | 63.92 → **14.05** | 88.31 → **24.49** | 48.35 → **14.84** | 67.30 → **29.00** | 15.1 → **1.8** |
| `W8_churn_del70` (100k ins, 70% del) | 30,000 | 80.41 → **25.95** | 336.55 → **103.77** | 66.05 → **27.49** | 262.83 → **140.08** | 5.6 → **1.0** |
| `W9_long_prefix_256B` (240B shared prefix) | 10,000 | 66.68 → **12.33** | 90.52 → **40.96** | 53.52 → **13.53** | 149.50 → **42.19** | 0.6 → **0.1** |

**Aggregate latency (real Linux glibc 2.35, 9 workloads combined):**
- **Insert:** `351.6 ms` → **`318.3 ms`** (−9.5%)
- **Find hit:** `165.4 ms` → **`125.9 ms`** (−23.9%)
- **Find miss:** `162.0 ms` → **`118.5 ms`** (−26.9%)
- **Forward iteration:** `94.7 ms` → **`14.5 ms`** (**6.5× faster**)
- **Reverse iteration:** `91.9 ms` → **`21.0 ms`** (**4.4× faster**)

*(Under jemalloc 5.2.1, `W3_redis_prefixed` insert/hit can be slightly slower than upstream due to block splits/re-encoding on mixed-length keys, while `W1`/`W2`/`W4`/`W5`/`W6`/`W9` and all iteration workloads are substantially faster.)*

---

## How It Works

Upstream `rax` allocates an empty terminal `[]` node and an 8-byte child pointer for almost every leaf key, pads headers/characters to pointer alignment despite using `memcpy`, and pays a heap allocation header on every tiny node (~2.3 allocations per key).

This fork replaces the internal representation with a **two-tier relative-prefix hybrid** while keeping every heap allocation strictly routed through `rax_malloc` / `rax_realloc` / `rax_free` (no hidden pools, no pointer-bit tagging, full 64-bit `void *` fidelity):

```text
  [BRANCH: 8B hdr | parent* | child[0..k-1]* | range pivots[0..k-2] | relative prefix]
                                  |
        +-------------------------+-------------------------+
        v                                                   v
  [LEAF: up to 32 sorted relative suffixes]           [BRANCH: relative prefix only]
    - 8B hdr + optional value section:
        * NO_VALUES (0 B when all NULL)
        * SPARSE    (32-bit mask + packed non-NULL void*)
        * DENSE     (contiguous void* array)
    - leaf-local relative common prefix
    - compact suffix stream: fixed-stride, 2-byte pairs, or 3+5-bit front-coded (LCP, tail)
```

Key architectural choices:
1. **Relative prefixes everywhere:** Each `BRANCH` stores only the prefix segment added below its parent, and each `LEAF` stores only the remaining suffix. A 240-byte shared prefix across 10,000 keys (`W9_long_prefix_256B`) is stored **once** in the root, never repeated in interior nodes or leaves.
2. **Range-partitioned routing:** Adjacent byte ranges share child blocks instead of creating sparse 256-way fanouts; small pivot scans use SSE2 on x86-64 with an identical portable scalar fallback.
3. **32-key front-coded leaf blocks with automatic merge:** Eliminates ~97% of heap allocations, compresses adjacent keys via LCP front-coding (or fixed-stride / 2-byte pairs when smaller), and merges under-filled sibling blocks on deletion (`W8_churn_del70`).
4. **Hardened iterator & OOM semantics:**
   - Full `RAX_ITER_SAFE` support across `raxNext`, `raxPrev`, `raxRandomWalk`, and `raxSetData` (re-locating from root on saved key; `raxSetData` on a deleted key sets `ENOENT` instead of resurrecting it).
   - Recoverable iterator OOM: allocation failure during `raxNext`/`raxPrev`/`raxRandomWalk` restores prior cursor state and does **not** poison `RAX_ITER_EOF`.
   - Cached per-block record offsets for fast `raxPrev` reverse traversal.
   - Fixes an upstream OOM bug in `raxGenericInsert` where failing to extend an existing terminal key could delete the existing key.

---

## Verification

All checks run clean with zero warnings (`gcc -O2 -std=c99 -Wall -Wextra -Wpedantic -Werror`):

- **Linux GCC 11.4.0 ASan + UBSan + LSan** (`-fsanitize=address,undefined`):
  - Upstream unit & regression suite (`rax-test --units --regression`)
  - 20,000-op randomized differential fuzz oracle (`diff_fuzz`, checking all 7 seek operators, `raxCompare`, `raxTryInsert`, `raxFreeWithCallback`, empty keys, embedded `\0`/`0xFF`)
  - 37-point deterministic single-fault OOM injection + iterator OOM recovery (`oom_verify --strict`, 0 leaks)
  - `RAX_ITER_SAFE` + `raxSetData` + `raxRandomWalk` + `raxNodeCallback` relocation tests
  - Portable **non-SSE2 scalar path** verified under ASan + UBSan
- **Upstream fuzz suite (`rax-test --fuzz`)**: 100k + 1M random op cycles across all 5 key generators + 20,000 iterator fuzz cycles — `OK! \o/`
- **Windows MSVC 14.50 (`/O2 /W3` + `/fsanitize=address`)**: 6/6 gates in `verify.bat` + `rax-test --hugekey` (>512 MiB key)

---

## Compatibility & Caveats

- **Public C API:** All exported functions in `rax.h` (`raxNew`, `raxInsert`, `raxTryInsert`, `raxRemove`, `raxFind`, `raxFree`, `raxFreeWithCallback`, `raxStart`, `raxSeek`, `raxNext`, `raxPrev`, `raxRandomWalk`, `raxCompare`, `raxStop`, `raxEOF`, `raxShow`, `raxSize`, `raxTouch`, `raxSetDebugMsg`, `raxSetData`) are preserved.
- **ABI / internal layout:** `raxNode` and `raxIterator` internal layouts have changed. Consumers must recompile against the new `rax.h`. Code that directly parses upstream `raxNode` byte layouts (outside the public API) is not compatible.
- **`raxSetData` & `raxNodeCallback`:** `raxSetData(it.node, data)` updates the iterator's current key cleanly. On a raw physical `raxNode *` received from `raxNodeCallback`, only single-key blocks with allocated value storage can be updated in place (multi-key blocks return `EINVAL`). `raxNodeCallback` visits physical branch/leaf allocations (excluding root) during forward traversal.
- **Allocator hook:** Uses the standard `RAX_MALLOC_INCLUDE` (`rax_malloc.h`) mechanism; every allocation goes through `rax_malloc` / `rax_realloc` / `rax_free`.

---

## Quick Start & Reproducing Benchmarks

```bash
# Build and run unit, regression, differential fuzz, and strict OOM tests
make test

# Run AddressSanitizer + UndefinedBehaviorSanitizer suite
make asan

# Run portable allocator-model benchmark (9 workloads)
make bench

# Run real Linux glibc VmRSS + malloc_usable_size benchmark
make bench-linux

# Run with real jemalloc (Ubuntu/Debian: sudo apt install libjemalloc2)
LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 ./bench_linux_rss
```

On Windows (MSVC x64 Developer Prompt):
```bat
verify.bat
```

---

## License

BSD 2-Clause License — see [COPYING](COPYING). Original Rax copyright (c) 2017–2019 Salvatore Sanfilippo (`antirez`).

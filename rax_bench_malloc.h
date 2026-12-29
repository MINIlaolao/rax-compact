#ifndef RAX_ALLOC_H
#define RAX_ALLOC_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct raxBenchMemStats {
    uint64_t live_allocs;
    uint64_t peak_allocs;
    uint64_t total_allocs;
    uint64_t total_reallocs;
    uint64_t total_frees;
    uint64_t live_req_bytes;
    uint64_t peak_req_bytes;
    uint64_t live_je_bytes;
    uint64_t peak_je_bytes;
    uint64_t live_glibc_bytes;
    uint64_t peak_glibc_bytes;
} raxBenchMemStats;

void *rax_bench_malloc(size_t size);
void *rax_bench_realloc(void *ptr, size_t size);
void rax_bench_free(void *ptr);
void rax_bench_mem_reset(void);
raxBenchMemStats rax_bench_mem_get_stats(void);

#define rax_malloc rax_bench_malloc
#define rax_realloc rax_bench_realloc
#define rax_free rax_bench_free

#endif

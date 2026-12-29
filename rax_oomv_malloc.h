#ifndef RAX_ALLOC_H
#define RAX_ALLOC_H
#include <stddef.h>
void *oomv_malloc(size_t sz);
void *oomv_realloc(void *ptr, size_t sz);
void oomv_free(void *ptr);
#define rax_malloc oomv_malloc
#define rax_realloc oomv_realloc
#define rax_free oomv_free
#endif

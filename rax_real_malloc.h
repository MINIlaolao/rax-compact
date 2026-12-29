#ifndef RAX_ALLOC_H
#define RAX_ALLOC_H
#include <stddef.h>
void *real_rax_malloc(size_t sz);
void *real_rax_realloc(void *ptr, size_t sz);
void real_rax_free(void *ptr);
#define rax_malloc real_rax_malloc
#define rax_realloc real_rax_realloc
#define rax_free real_rax_free
#endif

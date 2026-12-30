/* glue.c - makes glibc safe to call from FreeRTOS tasks, and provides DMA memory.
 *
 * If the tick suspends a task inside malloc(), the lock it holds stays taken, and
 * a higher priority task that calls malloc() then waits for ever: FreeRTOS thinks
 * it is running, so the first task never gets to continue. Hence: no tick there. */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "sim_hw.h"

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);
int __real_vprintf(const char *, va_list);
int __real_puts(const char *);
int __real_putchar(int);

#define GUARDED(type, expr) ({ sim_sig_t s_; sim_sig_block(&s_); type r_ = (expr); int e_ = errno; \
                               sim_sig_restore(&s_); errno = e_; r_; })

/* ---- DMA memory: first fit in the simulated DRAM ---- */

typedef struct block { uint32_t size, used; struct block *next; uint32_t pad; } block_t; /* 16 bytes */
#define ARENA ((block_t *)(uintptr_t)SIM_DRAM_BASE)

static bool in_arena(const void *p)
{
    return (uintptr_t)p - SIM_DRAM_BASE < SIM_DRAM_SIZE;
}

static void *arena_alloc(size_t size)
{
    if (!size || size > SIM_DRAM_SIZE) {
        return NULL;
    }
    size = (size + 15) & ~15u;
    if (!ARENA->size) {
        *ARENA = (block_t) {.size = SIM_DRAM_SIZE - sizeof(block_t)};
    }
    for (block_t *b = ARENA; b; b = b->next) {
        while (!b->used && b->next && !b->next->used) {     /* merge as we go */
            b->size += sizeof(block_t) + b->next->size;
            b->next = b->next->next;
        }
        if (b->used || b->size < size) {
            continue;
        }
        if (b->size >= size + 2 * sizeof(block_t)) {
            block_t *n = (block_t *)((uint8_t *)(b + 1) + size);
            *n = (block_t) {.size = b->size - size - sizeof(block_t), .next = b->next};
            b->next = n;
            b->size = size;
        }
        b->used = 1;
        return b + 1;
    }
    return NULL;
}

static size_t arena_size(void *p)
{
    return ((block_t *)p - 1)->size;
}

/* ---- libc ---- */

void *__wrap_malloc(size_t n)
{
    return GUARDED(void *, __real_malloc(n));
}

void *__wrap_calloc(size_t n, size_t m)
{
    return GUARDED(void *, __real_calloc(n, m));
}

void __wrap_free(void *p)
{
    if (!p) {
        return;
    }
    sim_sig_t s;
    int e = errno;
    sim_sig_block(&s);
    if (in_arena(p)) {
        ((block_t *)p - 1)->used = 0;
    } else {
        __real_free(p);
    }
    sim_sig_restore(&s);
    errno = e;
}

void *__wrap_realloc(void *p, size_t n)
{
    if (!in_arena(p)) {
        return GUARDED(void *, __real_realloc(p, n));
    }
    void *q = GUARDED(void *, arena_alloc(n));
    if (q) {
        memcpy(q, p, arena_size(p) < n ? arena_size(p) : n);
        __wrap_free(p);
    }
    return q;
}

int __wrap_vprintf(const char *fmt, va_list ap)
{
    return GUARDED(int, __real_vprintf(fmt, ap));
}

int __wrap_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = __wrap_vprintf(fmt, ap);
    va_end(ap);
    return n;
}

int __wrap_puts(const char *s)
{
    return GUARDED(int, __real_puts(s));
}

int __wrap_putchar(int c)
{
    return GUARDED(int, __real_putchar(c));
}

/* ---- esp_heap_caps.h ---- */

void *__wrap_heap_caps_malloc(size_t n, uint32_t caps)
{
    return caps & MALLOC_CAP_DMA ? GUARDED(void *, arena_alloc(n)) : __wrap_malloc(n);
}

void *__wrap_heap_caps_calloc(size_t n, size_t m, uint32_t caps)
{
    size_t size;
    if (__builtin_mul_overflow(n, m, &size)) {
        return NULL;
    }
    void *p = __wrap_heap_caps_malloc(size, caps);
    return p ? memset(p, 0, size) : NULL;
}

void *__wrap_heap_caps_realloc(void *p, size_t n, uint32_t caps)
{
    if (!p) {
        return __wrap_heap_caps_malloc(n, caps);
    }
    return __wrap_realloc(p, n);
}

void __wrap_heap_caps_free(void *p)
{
    __wrap_free(p);
}

/* Both allocators align to 16 bytes, which covers everything the ESP32's DMA needs. */
void *__wrap_heap_caps_aligned_alloc(size_t align, size_t n, uint32_t caps)
{
    return align <= 16 ? __wrap_heap_caps_malloc(n, caps) : NULL;
}

void *__wrap_heap_caps_aligned_calloc(size_t align, size_t n, size_t m, uint32_t caps)
{
    return align <= 16 ? __wrap_heap_caps_calloc(n, m, caps) : NULL;
}

void __wrap_heap_caps_aligned_free(void *p)
{
    __wrap_free(p);
}

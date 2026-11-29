#include "util/ringbuf.h"

#include <stdlib.h>
#include <string.h>

int vf_ring_init(VfRing *r, unsigned min_capacity)
{
    if (!r) return -1;
    memset(r, 0, sizeof *r);
    if (min_capacity == 0 || min_capacity > (1u << 30)) return -1;
    unsigned cap = 1;
    while (cap < min_capacity) cap <<= 1;
    r->buf = (float *)calloc(cap, sizeof(float));
    if (!r->buf) return -1;
    r->cap = cap;
    r->mask = cap - 1;
    atomic_init(&r->write_pos, 0);
    atomic_init(&r->read_pos, 0);
    return 0;
}

void vf_ring_free(VfRing *r)
{
    if (!r) return;
    free(r->buf);
    r->buf = NULL;
    r->cap = 0;
    r->mask = 0;
}

unsigned vf_ring_available(const VfRing *r)
{
    if (!r || r->cap == 0) return 0;
    unsigned rd = atomic_load_explicit(&((VfRing *)r)->read_pos, memory_order_acquire);
    for (int tries = 0; tries < 4; tries++) {
        unsigned w = atomic_load_explicit(&((VfRing *)r)->write_pos, memory_order_acquire);
        unsigned rd2 = atomic_load_explicit(&((VfRing *)r)->read_pos, memory_order_acquire);
        if (rd == rd2) {
            unsigned used = w - rd;
            return used > r->cap ? 0u : used;
        }
        rd = rd2;
    }
    unsigned w = atomic_load_explicit(&((VfRing *)r)->write_pos, memory_order_acquire);
    unsigned used = w - rd;
    return used > r->cap ? 0u : used;
}

unsigned vf_ring_space(const VfRing *r)
{
    if (!r || r->cap == 0) return 0;
    unsigned avail = vf_ring_available(r);
    return avail <= r->cap ? r->cap - avail : 0u;
}

unsigned vf_ring_write(VfRing *r, const float *src, unsigned n)
{
    if (!r || !r->buf || !src || n == 0) return 0;
    unsigned w = atomic_load_explicit(&r->write_pos, memory_order_relaxed);
    unsigned rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    unsigned used = w - rd;
    if (used > r->cap || r->cap - used < n) return 0;
    const unsigned at = w & r->mask, first = n < r->cap - at ? n : r->cap - at;   /* n <= cap: checked above */
    memcpy(r->buf + at, src, first * sizeof(float));
    if (n > first) memcpy(r->buf, src + first, (n - first) * sizeof(float));
    atomic_store_explicit(&r->write_pos, w + n, memory_order_release);
    return n;
}

unsigned vf_ring_read(VfRing *r, float *dst, unsigned n)
{
    if (!r || !r->buf || n == 0) return 0;
    unsigned rd = atomic_load_explicit(&r->read_pos, memory_order_relaxed);
    unsigned w = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    unsigned avail = w - rd;
    if (avail > r->cap) avail = r->cap;             /* keeps copies in bounds */
    if (n > avail) n = avail;
    if (n == 0) return 0;
    if (dst) {
        const unsigned at = rd & r->mask, first = n < r->cap - at ? n : r->cap - at;
        memcpy(dst, r->buf + at, first * sizeof(float));
        if (n > first) memcpy(dst + first, r->buf, (n - first) * sizeof(float));
    }
    atomic_store_explicit(&r->read_pos, rd + n, memory_order_release);
    return n;
}

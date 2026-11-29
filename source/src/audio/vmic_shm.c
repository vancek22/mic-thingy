#include "audio/vmic_shm.h"

#include <string.h>

static int valid_cap(uint32_t cap)
{
    return cap >= VF_VMIC_MIN_CAP && cap <= VF_VMIC_MAX_CAP && (cap & (cap - 1u)) == 0;
}

size_t vf_vmic_shm_size(unsigned capacity)
{
    if (capacity > VF_VMIC_MAX_CAP) return 0;
    const size_t hdr = offsetof(VfVmicShared, data);
    if ((size_t)capacity > (SIZE_MAX - hdr) / sizeof(float)) return 0;
    return hdr + (size_t)capacity * sizeof(float);
}

void vf_vmic_shm_init(VfVmicShared *s, unsigned capacity, unsigned rate)
{
    const size_t sz = vf_vmic_shm_size(capacity);
    if (!s || sz == 0) return;
    memset(s, 0, sz);
    s->magic = VF_VMIC_MAGIC;
    s->version = VF_VMIC_VERSION;
    s->capacity = capacity;
    s->rate = rate;
    atomic_init(&s->write_pos, 0);
    atomic_init(&s->read_pos, 0);
    atomic_init(&s->underruns, 0);
    atomic_init(&s->overruns, 0);
    atomic_init(&s->client_alive, 0);
}

int vf_vmic_shm_valid(const VfVmicShared *s)
{
    if (!s) return 0;
    const uint32_t cap = s->capacity;
    return s->magic == VF_VMIC_MAGIC && s->version == VF_VMIC_VERSION &&
           valid_cap(cap) && s->rate > 0u;
}

unsigned vf_vmic_shm_level(const VfVmicShared *s)
{
    if (!s) return 0;
    const uint32_t cap = s->capacity;
    if (!valid_cap(cap)) return 0;
    uint32_t r = atomic_load_explicit((_Atomic uint32_t *)&s->read_pos, memory_order_acquire);
    for (int tries = 0; tries < 4; tries++) {
        const uint32_t w = atomic_load_explicit((_Atomic uint32_t *)&s->write_pos, memory_order_acquire);
        const uint32_t r2 = atomic_load_explicit((_Atomic uint32_t *)&s->read_pos, memory_order_acquire);
        if (r == r2) {
            const uint32_t used = w - r;
            return used > cap ? 0u : used;
        }
        r = r2;
    }
    const uint32_t w = atomic_load_explicit((_Atomic uint32_t *)&s->write_pos, memory_order_acquire);
    const uint32_t used = w - r;
    return used > cap ? 0u : used;
}

unsigned vf_vmic_shm_write(VfVmicShared *s, const float *src, unsigned n)
{
    if (!s || n == 0 || !src) return 0;
    const uint32_t cap = s->capacity;
    if (!valid_cap(cap)) return 0;
    const uint32_t w = atomic_load_explicit(&s->write_pos, memory_order_relaxed);
    const uint32_t r = atomic_load_explicit(&s->read_pos, memory_order_acquire);
    const uint32_t used = w - r;
    if (used > cap || cap - used < n) {
        atomic_fetch_add_explicit(&s->overruns, 1, memory_order_relaxed);
        return 0;
    }
    const uint32_t mask = cap - 1u;
    for (unsigned i = 0; i < n; i++) s->data[(w + i) & mask] = src[i];
    atomic_store_explicit(&s->write_pos, w + n, memory_order_release);
    atomic_fetch_add_explicit(&s->client_alive, 1, memory_order_relaxed);
    return n;
}

void vf_vmic_shm_consume(VfVmicShared *s, float *dst, unsigned n)
{
    if (!dst || n == 0) return;
    if (!s) {
        memset(dst, 0, (size_t)n * sizeof *dst);
        return;
    }
    const uint32_t cap = s->capacity;
    if (!valid_cap(cap)) {
        memset(dst, 0, (size_t)n * sizeof *dst);
        return;
    }
    const uint32_t r = atomic_load_explicit(&s->read_pos, memory_order_relaxed);
    const uint32_t w = atomic_load_explicit(&s->write_pos, memory_order_acquire);
    uint32_t avail = w - r;
    if (avail > cap) avail = cap;
    const uint32_t mask = cap - 1u;
    const uint32_t got = avail < n ? avail : n;
    for (uint32_t i = 0; i < got; i++) dst[i] = s->data[(r + i) & mask];
    if (got < n) {
        memset(dst + got, 0, (size_t)(n - got) * sizeof *dst);
        atomic_fetch_add_explicit(&s->underruns, 1, memory_order_relaxed);
    }
    atomic_store_explicit(&s->read_pos, r + got, memory_order_release);
}

#ifndef OVNFS_ROUTE_FILTER_H
#define OVNFS_ROUTE_FILTER_H

#include <stdbool.h>
#include "ovnfs_shm_abi.h"

/* The path counter and an independent two-bit blocked Bloom signature. */
typedef struct {
    uint32_t word, mask, bucket;
} OvnfsRouteFilter;

static inline OvnfsRouteFilter ovnfs_route_filter(const char *p, size_t n) {
    uint64_t h = ovnfs_path_hash(p, n);
    uint32_t bucket = ovnfs_bucket_of(h);
    h = (h ^ (h >> 33)) * UINT64_C(0xff51afd7ed558ccd);
    h = (h ^ (h >> 33)) * UINT64_C(0xc4ceb9fe1a85ec53);
    h ^= h >> 33;
    uint32_t a = (uint32_t)(h >> 12) & 31u, b = (a + 1u + (uint32_t)((h >> 17) % 31u)) & 31u;
    return (OvnfsRouteFilter){(uint32_t)h & 4095u, (1u << a) | (1u << b), bucket};
}

/* Only absence in the same generation is evidence. Neither a reset block
 * nor a Bloom hit proves anything about a route approved before that point. */
static inline bool ovnfs_route_clean(uint64_t current, uint32_t open_generation, uint32_t mask) {
    return (uint32_t)(current >> 32) == open_generation && ((uint32_t)current & mask) != mask;
}
#endif

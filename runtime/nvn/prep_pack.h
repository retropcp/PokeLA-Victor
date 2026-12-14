// Startup-only accelerator for the individual, content-addressed shader caches.
// Returned records are caller-owned. Outside preparation both operations are no-ops.
#pragma once
#include <stdint.h>
#include <stddef.h>
enum { PACK_GAME = 1, PACK_TRANSLATION, PACK_SPIRV };
void *prep_pack_get(unsigned kind, uint64_t key, size_t *size, size_t padding);
void prep_pack_put(unsigned kind, uint64_t key, const void *data, size_t size, const void *tail, size_t extra);

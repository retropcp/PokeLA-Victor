// Included by shader_prep.c. Read one file sequentially on a cold HDD. Retain the
// original caches as fallback on cancellation, stale builds, corruption or OOM.
#include "prep_pack.h"
#ifndef PACK_PATH
#define PACK_PATH "cache/shader_startup.bin"
#endif
#define PACK_LIMIT (320u << 20)
#define PACK_BUCKETS 8192
#define PACK_RECORD_LIMIT 32768
typedef struct { uint64_t key, checksum; uint32_t kind, size; } PackHeader;
typedef struct { PackHeader h; size_t offset; unsigned next; } PackEntry;
static struct {
    unsigned char *bytes;
    size_t used, capacity, original;
    unsigned heads[PACK_BUCKETS], count, hits;
    PackEntry entries[PACK_RECORD_LIMIT + 1];
    bool active;
} pack;
static pthread_mutex_t pack_lock = PTHREAD_MUTEX_INITIALIZER;

// One multiply per word, including the length so a truncated final word
// cannot be mistaken for the same bytes followed by zeroes.
static uint64_t pack_checksum(const unsigned char *p, size_t n, uint64_t key, unsigned kind) {
    uint64_t h = ((key ^ 0xcbf29ce484222325ull) * 0x100000001b3ull + kind) ^ ((uint64_t)n << 32);
    while (n >= 8) {
        uint64_t word;
        memcpy(&word, p, 8);
        h = (h ^ word) * 0x100000001b3ull;
        p += 8;
        n -= 8;
    }
    while (n--) h = (h ^ *p++) * 0x100000001b3ull;
    return h;
}
static unsigned pack_bucket(uint64_t key) { return key % PACK_BUCKETS; }
static PackEntry *pack_find(unsigned kind, uint64_t key) {
    for (unsigned i = pack.heads[pack_bucket(key)]; i; i = pack.entries[i].next)
        if (pack.entries[i].h.kind == kind && pack.entries[i].h.key == key) return &pack.entries[i];
    return NULL;
}
static void pack_index(PackHeader h) {
    unsigned *head = &pack.heads[pack_bucket(h.key)];
    pack.entries[++pack.count] = (PackEntry){h, pack.used + sizeof h, *head};
    *head = pack.count;
    pack.used += sizeof h + h.size;
}
static void pack_begin(uint64_t game) {
    if (getenv("LARECOMP_NO_PREP_PACK")) return;
    pthread_mutex_lock(&pack_lock);
    char tag[128];
    snprintf(tag, sizeof tag, "startup2-%016llx-%s", (unsigned long long)game, SHADER_TRANSLATOR_ID);
    uint64_t id = shader_code_hash((const uint8_t *)tag, strlen(tag));
    FILE *f = fopen(PACK_PATH, "rb");
    long n = f && !fseek(f, 0, SEEK_END) ? ftell(f) : 0;
    if (n >= (long)sizeof id && n <= PACK_LIMIT && !fseek(f, 0, SEEK_SET)) {
        pack.bytes = malloc(n);
        if (pack.bytes && fread(pack.bytes, 1, n, f) == (size_t)n && !memcmp(pack.bytes, &id, sizeof id)) {
            pack.capacity = n;
            pack.used = sizeof id;
            while (pack.used + sizeof(PackHeader) <= (size_t)n && pack.count < PACK_RECORD_LIMIT) {
                PackHeader h;
                memcpy(&h, pack.bytes + pack.used, sizeof h);
                if (!h.size || h.size > (size_t)n - pack.used - sizeof h ||
                    h.kind < PACK_GAME || h.kind > PACK_SPIRV ||
                    h.checksum != pack_checksum(pack.bytes + pack.used + sizeof h, h.size, h.key, h.kind)) break;
                pack_index(h);
            }
            pack.original = pack.used;
        }
    }
    if (f) fclose(f);
    if (!pack.used) {
        free(pack.bytes);
        pack.bytes = malloc(1u << 20);
        if (pack.bytes) {
            pack.capacity = 1u << 20;
            memcpy(pack.bytes, &id, sizeof id);
            pack.used = sizeof id;
        }
    }
    pack.active = pack.bytes != NULL;
    pthread_mutex_unlock(&pack_lock);
}
void *prep_pack_get(unsigned kind, uint64_t key, size_t *size, size_t padding) {
    pthread_mutex_lock(&pack_lock);
    PackEntry *e = pack.active ? pack_find(kind, key) : NULL;
    void *copy = NULL;
    if (e && padding <= SIZE_MAX - e->h.size && (copy = malloc(e->h.size + padding))) {
        memcpy(copy, pack.bytes + e->offset, e->h.size);
        memset((unsigned char *)copy + e->h.size, 0, padding);
        *size = e->h.size;
        pack.hits++;
    }
    pthread_mutex_unlock(&pack_lock);
    return copy;
}
void prep_pack_put(unsigned kind, uint64_t key, const void *data, size_t size, const void *tail, size_t extra) {
    pthread_mutex_lock(&pack_lock);
    if (pack.active && size && size <= PACK_LIMIT && extra <= PACK_LIMIT - size &&
        pack.count < PACK_RECORD_LIMIT && !pack_find(kind, key)) {
        size_t end = pack.used + sizeof(PackHeader) + size + extra;
        if (end <= PACK_LIMIT && end > pack.capacity) {
            size_t cap = pack.capacity + (32u << 20);
            if (cap < end) cap = end;
            if (cap > PACK_LIMIT) cap = PACK_LIMIT;
            void *p = realloc(pack.bytes, cap);
            if (p) pack.bytes = p, pack.capacity = cap;
        }
        if (end <= pack.capacity) {
            unsigned char *dst = pack.bytes + pack.used + sizeof(PackHeader);
            memcpy(dst, data, size);
            if (extra) memcpy(dst + size, tail, extra);
            PackHeader h = {key, pack_checksum(dst, size + extra, key, kind), kind, (uint32_t)(size + extra)};
            memcpy(pack.bytes + pack.used, &h, sizeof h);
            pack_index(h);
        }
    }
    pthread_mutex_unlock(&pack_lock);
}
static void pack_end(bool complete) {
    pthread_mutex_lock(&pack_lock);
    if (pack.active) {
        LOG("[shader] startup pack: %u hits, %u records, %zu MiB\n", pack.hits, pack.count, pack.used >> 20);
        if (complete && pack.count && pack.used != pack.original && !shader_cache_write(PACK_PATH, pack.bytes, pack.used))
            LOG("[shader] could not save startup pack\n");
    }
    free(pack.bytes);
    memset(&pack, 0, sizeof pack);
    pthread_mutex_unlock(&pack_lock);
}

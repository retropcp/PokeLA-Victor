// Run from an empty temporary directory. Never touch the player's cache.
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SHADER_TRANSLATOR_ID "test"
#define LOG(...) printf(__VA_ARGS__)
static uint64_t shader_code_hash(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    while (n--) h = (h ^ *p++) * 0x100000001B3ull;
    return h;
}
static bool shader_cache_write(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    assert(f);
    bool ok = fwrite(data, 1, n, f) == n;
    return !fclose(f) && ok;
}
#define PACK_PATH "test_shader_startup.tmp"
#include "../runtime/nvn/prep_pack.inc"

int main(void) {
    size_t n;
    FILE *fresh = fopen(PACK_PATH, "wbx");
    assert(fresh);
    fclose(fresh);
    pack_begin(1);
    assert(!prep_pack_get(PACK_GAME, 12, &n, 0));
    prep_pack_put(PACK_GAME, 12, "abc", 3, NULL, 0);
    prep_pack_put(PACK_GAME, 12, "xyz", 3, NULL, 0);
    prep_pack_put(PACK_SPIRV, 12, "ab", 2, "cd", 2);
    prep_pack_put(PACK_GAME, 12 + PACK_BUCKETS, "other", 5, NULL, 0);
    prep_pack_put(PACK_GAME, 42, "size", PACK_LIMIT, NULL, 0);
    assert(pack.count == 3);
    pack_end(true);
    assert(!prep_pack_get(PACK_GAME, 12, &n, 0));
    pack_begin(2);
    assert(!prep_pack_get(PACK_GAME, 12, &n, 0));
    pack_end(false);
    pack_begin(1);
    char *p = prep_pack_get(PACK_GAME, 12, &n, 256);
    assert(p && n == 3 && !memcmp(p, "abc", 3) && !p[3] && !p[258]);
    free(p);
    p = prep_pack_get(PACK_SPIRV, 12, &n, 0);
    assert(p && n == 4 && !memcmp(p, "abcd", 4));
    free(p);
    // A newly learned effect appends to the pack without dropping previous entries.
    prep_pack_put(PACK_SPIRV, 99, "new", 3, NULL, 0);
    pack_end(true);
    pack_begin(1);
    assert(pack.count == 4 && pack_find(PACK_SPIRV, 99) && pack_find(PACK_GAME, 12));
    pack_end(true);
    FILE *f = fopen(PACK_PATH, "r+b");
    assert(f && !fseek(f, -1, SEEK_END));
    fputc(0, f);
    fclose(f);
    pack_begin(1);
    assert(pack.count == 3 && !prep_pack_get(PACK_SPIRV, 99, &n, 0));
    pack_end(false);
    remove(PACK_PATH);
    puts("Startup pack round trip, bounds, invalidation and corruption fallback passed.");
}

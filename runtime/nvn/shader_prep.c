// Shader variant records, the recorder and first-visit counts (see shader_prep.h).
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif
#include "nvn.h"
#include "prep_pack.h"
#include "shader_prep.h"
#include "../settings.h"

uint64_t shader_code_hash(const uint8_t *code, size_t n) {  // FNV-1a, 64-bit
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    return h;
}

uint64_t shader_stage_hash(const struct NvnShaderStage *s) {
    if (!s->code_addr || !s->const_offset) return 0;
    return shader_code_hash((const uint8_t *)(uintptr_t)s->code_addr, (size_t)s->const_offset + s->const_size);
}

// ------------------------------------------------------------------ stale-program detector (shader_prep.h)
static uint32_t fp_len(const struct NvnShaderStage *s) { return s->const_offset ? s->const_offset + s->const_size : 0; }

static void fp_sample(const struct NvnShaderStage *s, uint32_t len, uint32_t w[4]) {
    const uint32_t *code = (const uint32_t *)(uintptr_t)s->code_addr;
    uint32_t n = len / 4;  // (len >= 4: checked by the caller)
    w[0] = code[n > 0x20 ? 0x20 : 0];  // the first instruction word (after the NVN header and the program header)
    w[1] = code[n / 3];
    w[2] = code[2 * (n / 3)];
    w[3] = code[n - 1];                // the last word of the constants
}

void shader_fp_check(ShaderFp *fp, const struct NvnShaderStage *s, const char *stage) {
    if (fp->state == 2) return;
    uint32_t len = fp_len(s), w[4];
    if (fp->state == 0) {
        if (!s->code_addr || len < 4) { fp->state = 2; return; }
        fp->hash = shader_stage_hash(s);
        fp->len = len;
        fp_sample(s, len, fp->w);
        fp->state = 1;
        return;
    }
    if (len == fp->len && s->code_addr) {
        fp_sample(s, len, w);
        if (!memcmp(w, fp->w, sizeof w)) return;
    }
    fp->state = 2;  // (reported once per fingerprint: no per-draw rehash after this)
    static _Atomic int logged;
    if (atomic_fetch_add(&logged, 1) < 16)
        LOG("[shader] stale program: code %" PRIx64 " was %016" PRIx64 " now %016" PRIx64 " (stage %s, %#x -> %#x bytes)\n",
            s->code_addr, fp->hash, s->code_addr && len ? shader_stage_hash(s) : 0, stage, fp->len, len);
}

uint8_t shader_topo_class(uint32_t mode) { return mode == 0 ? 0 : mode == 1 || mode == 3 ? 1 : 2; }

// ------------------------------------------------------------------ text form
// G vs=<hash> fs=<hash> f=<flags> a=<attrib,...> s=<stride/divisor,...> c=<format[:view],...> d=<depth> n=<samples>
//   m=<channel mask> b=<blend enables> B=<blend state of each target, 16 hex digits,...> k=<a2c> t=<topology> p=<fill>
// C cs=<hash> l=<x,y,z>
void shader_rec_format(const ShaderRec *r, char *out, size_t n) {
    size_t o = 0;
#define PUT(...) do { if (o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } while (0)
    if (r->kind == 'C') {
        PUT("C cs=%016" PRIx64 " l=%u,%u,%u", r->vs, r->local[0], r->local[1], r->local[2]);
        return;
    }
    PUT("G vs=%016" PRIx64 " fs=%016" PRIx64 " f=%x a=", r->vs, r->fs, r->flags);
    for (int i = 0; i < r->nattrib; i++) PUT("%s%x", i ? "," : "", r->attrib[i]);
    PUT(" s=");
    for (int i = 0; i < r->nstream; i++) PUT("%s%x/%x", i ? "," : "", r->stream[i][0], r->stream[i][1]);
    PUT(" c=");
    for (int i = 0; i < r->ncolor; i++) {
        PUT("%s%x", i ? "," : "", r->color[i]);
        if (r->cview[i]) PUT(":%x", r->cview[i]);
    }
    PUT(" d=%x n=%u m=%x b=%x B=", r->depth, r->samples, r->channel_mask, r->blend_on);
    bool first = true;
    for (int i = 0; i < 8; i++) {
        if (!((r->blend_on >> i) & 1)) continue;
        PUT("%s", first ? "" : ",");
        first = false;
        for (int k = 0; k < 8; k++) PUT("%02x", r->blend[i][k]);
    }
    PUT(" k=%u t=%u p=%u", r->a2c, r->topo, r->poly_fill);
    if (r->alpha_test) PUT(" A=%u", r->alpha_test);
#undef PUT
}

static const char *field(const char *line, const char *name) {  // value after " name=" (or at the start)
    size_t l = strlen(name);
    for (const char *p = line; (p = strstr(p, name)); p++)
        if ((p == line || p[-1] == ' ') && p[l] == '=') return p + l + 1;
    return NULL;
}

static int hex_list(const char *p, uint32_t *out, int max) {  // "a,b,c" (hex) up to a space / the end
    int n = 0;
    while (p && *p && *p != ' ' && *p != '\n' && *p != '\r' && n < max) {
        char *e;
        out[n++] = (uint32_t)strtoul(p, &e, 16);
        if (e == p) return -1;
        p = *e == ',' ? e + 1 : e;
    }
    return n;
}

bool shader_rec_parse(const char *line, ShaderRec *r) {
    memset(r, 0, sizeof *r);
    while (*line == ' ' || *line == '\t') line++;
    if (line[0] != 'G' && line[0] != 'C') return false;
    r->kind = line[0];
    const char *v;
    if (r->kind == 'C') {
        if (!(v = field(line, "cs"))) return false;
        r->vs = strtoull(v, NULL, 16);
        if (!(v = field(line, "l"))) return false;
        for (int i = 0; i < 3; i++) {  // (decimal)
            char *e;
            r->local[i] = (uint32_t)strtoul(v, &e, 10);
            if (e == v) return false;
            v = *e == ',' ? e + 1 : e;
        }
        return r->vs != 0;
    }
    if (!(v = field(line, "vs"))) return false;
    r->vs = strtoull(v, NULL, 16);
    if (!(v = field(line, "fs"))) return false;
    r->fs = strtoull(v, NULL, 16);
    if ((v = field(line, "f"))) r->flags = (uint8_t)strtoul(v, NULL, 16);
    int n = (v = field(line, "a")) ? hex_list(v, r->attrib, 16) : 0;
    if (n < 0) return false;
    r->nattrib = (uint8_t)n;
    if ((v = field(line, "s"))) {
        while (*v && *v != ' ' && r->nstream < 16) {
            char *e;
            r->stream[r->nstream][0] = (uint32_t)strtoul(v, &e, 16);
            if (*e != '/') return false;
            r->stream[r->nstream][1] = (uint32_t)strtoul(e + 1, &e, 16);
            r->nstream++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "c"))) {
        while (*v && *v != ' ' && r->ncolor < 8) {
            char *e;
            r->color[r->ncolor] = (uint32_t)strtoul(v, &e, 16);
            if (*e == ':') r->cview[r->ncolor] = (uint32_t)strtoul(e + 1, &e, 16);
            r->ncolor++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "d"))) r->depth = (uint32_t)strtoul(v, NULL, 16);
    r->samples = (v = field(line, "n")) ? (uint32_t)strtoul(v, NULL, 16) : 1;
    if (!r->samples) r->samples = 1;
    if ((v = field(line, "m"))) r->channel_mask = (uint32_t)strtoul(v, NULL, 16);
    if ((v = field(line, "b"))) r->blend_on = (uint8_t)strtoul(v, NULL, 16);
    if ((v = field(line, "B"))) {
        for (int i = 0; i < 8; i++) {
            if (!((r->blend_on >> i) & 1)) continue;
            for (int k = 0; k < 8; k++) {
                unsigned b;
                if (sscanf(v, "%2x", &b) != 1) return false;
                r->blend[i][k] = (uint8_t)b;
                v += 2;
            }
            if (*v == ',') v++;
        }
    }
    if ((v = field(line, "k"))) r->a2c = (uint8_t)strtoul(v, NULL, 16);
    r->topo = (v = field(line, "t")) ? (uint8_t)strtoul(v, NULL, 16) : 2;
    r->poly_fill = (v = field(line, "p")) ? (uint8_t)strtoul(v, NULL, 16) : 1;
    if ((v = field(line, "A"))) r->alpha_test = (uint8_t)strtoul(v, NULL, 16);
    return r->vs && r->fs;
}

// ------------------------------------------------------------------ recorder (LARECOMP_RECORD_KEYS)
static pthread_mutex_t rec_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *rec_seen;  // line hashes (open addressing, 0 = empty)
static size_t rec_cap, rec_n;

static bool seen_add(uint64_t h) {  // false: already there
    if (!h) h = 1;
    if (rec_n * 2 >= rec_cap) {
        size_t cap = rec_cap ? rec_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < rec_cap; i++)
            if (rec_seen[i]) {
                size_t j = rec_seen[i] & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = rec_seen[i];
            }
        free(rec_seen);
        rec_seen = t, rec_cap = cap;
    }
    size_t j = h & (rec_cap - 1);
    while (rec_seen[j]) {
        if (rec_seen[j] == h) return false;
        j = (j + 1) & (rec_cap - 1);
    }
    rec_seen[j] = h;
    rec_n++;
    return true;
}

static const char *rec_path(void) {
    static const char *p;
    static int done;
    if (!done) { p = getenv("LARECOMP_RECORD_KEYS"); if (p && !*p) p = NULL; done = 1; }
    return p;
}

bool shader_rec_recording(void) { return rec_path() != NULL || shader_seen_on(); }

void shader_rec_note(const ShaderRec *r) {
    shader_seen_note(r);  // (the player's own list: queued, written off this thread)
    const char *path = rec_path();
    if (!path) return;
    char line[2048];
    shader_rec_format(r, line, sizeof line);
    pthread_mutex_lock(&rec_lock);
    static bool loaded;
    if (!loaded) {  // (an earlier run's records: appended to, never repeated)
        loaded = true;
        FILE *f = fopen(path, "r");
        char l[2048];
        while (f && fgets(l, sizeof l, f)) {
            l[strcspn(l, "\r\n")] = 0;
            if (l[0] == 'G' || l[0] == 'C') seen_add(shader_code_hash((const uint8_t *)l, strlen(l)));
        }
        if (f) fclose(f);
    }
    if (seen_add(shader_code_hash((const uint8_t *)line, strlen(line)))) {
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "%s\n", line); fclose(f); }
    }
    pthread_mutex_unlock(&rec_lock);
}

// ------------------------------------------------------------------ first visits
// (once per program / pipeline / compute shader for the process: a reboot into another seed builds them again, from
// the system's shader caches)
void shader_first_visit(const char *what, uint64_t a, uint64_t b, uint64_t id) {
    static _Atomic int n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t *seen;
    static size_t cap, cnt;
    uint64_t h = id ^ (uint64_t)(uint8_t)what[1] << 56;
    if (!h) h = 1;
    pthread_mutex_lock(&lock);
    if (cnt * 2 >= cap) {
        size_t nc = cap ? cap * 2 : 1024;
        uint64_t *t = calloc(nc, sizeof *t);
        for (size_t i = 0; i < cap; i++)
            if (seen[i]) {
                size_t j = seen[i] & (nc - 1);
                while (t[j]) j = (j + 1) & (nc - 1);
                t[j] = seen[i];
            }
        free(seen);
        seen = t, cap = nc;
    }
    size_t j = h & (cap - 1);
    while (seen[j] && seen[j] != h) j = (j + 1) & (cap - 1);
    bool fresh = !seen[j];
    if (fresh) seen[j] = h, cnt++;
    pthread_mutex_unlock(&lock);
    if (!fresh) return;
    int k = ++n;
    if (b) LOG("[shader] first visit %d: %s %016" PRIx64 " %016" PRIx64 "\n", k, what, a, b);
    else LOG("[shader] first visit %d: %s %016" PRIx64 "\n", k, what, a);
}

// ------------------------------------------------------------------ index of the game files' shaders
// Every shader in the player's game files, by code hash: the BNSH containers (nn::gfx shader files) in the shader
// archives (*.bfsha), the effects (*.ptcl) and the UI archives (*.arc). Only locations are kept (file, offset).
typedef struct { uint64_t hash; uint32_t file, off, size, const_offset, const_size; } IdxEnt;
static IdxEnt *idx_tab;
static size_t idx_cap, idx_n;
typedef struct { char *path; uint8_t *mem; long long rom_off; } IdxSrc;  // a game file, (the main module's data) memory,
                                                                     // or (rom_off >= 0) a file of the RomFS image
static IdxSrc *idx_files;
static int idx_nfiles;

static void idx_add(uint64_t h, uint32_t file, uint32_t off, uint32_t size, uint32_t coff, uint32_t csize) {
    if (!h) return;
    if (idx_n * 2 >= idx_cap) {
        size_t cap = idx_cap ? idx_cap * 2 : 16384;
        IdxEnt *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < idx_cap; i++)
            if (idx_tab[i].hash) {
                size_t j = idx_tab[i].hash & (cap - 1);
                while (t[j].hash) j = (j + 1) & (cap - 1);
                t[j] = idx_tab[i];
            }
        free(idx_tab);
        idx_tab = t, idx_cap = cap;
    }
    size_t j = h & (idx_cap - 1);
    while (idx_tab[j].hash) {
        if (idx_tab[j].hash == h) return;
        j = (j + 1) & (idx_cap - 1);
    }
    idx_tab[j] = (IdxEnt){h, file, off, size, coff, csize};
    idx_n++;
}

static const IdxEnt *idx_find(uint64_t h) {
    if (!idx_cap || !h) return NULL;
    for (size_t j = h & (idx_cap - 1); idx_tab[j].hash; j = (j + 1) & (idx_cap - 1))
        if (idx_tab[j].hash == h) return &idx_tab[j];
    return NULL;
}

typedef struct { uint64_t vs, fs; uint8_t ptcl, pad[7]; } IdxProg;
static IdxProg *idx_ptab;
static size_t idx_pcap, idx_pn;

static uint64_t prog_pair_hash(uint64_t vs, uint64_t fs) {
    uint64_t h = (vs * 0x9E3779B97F4A7C15ull) ^ (fs * 0xBF58476D1CE4E5B9ull) ^ (fs >> 29);
    return h ? h : 1;
}

static void idx_prog_add(uint64_t vs, uint64_t fs, uint8_t ptcl) {
    if (!vs) return;
    if (idx_pn * 2 >= idx_pcap) {
        size_t cap = idx_pcap ? idx_pcap * 2 : 16384;
        IdxProg *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < idx_pcap; i++)
            if (idx_ptab[i].vs) {
                size_t j = prog_pair_hash(idx_ptab[i].vs, idx_ptab[i].fs) & (cap - 1);
                while (t[j].vs) j = (j + 1) & (cap - 1);
                t[j] = idx_ptab[i];
            }
        free(idx_ptab);
        idx_ptab = t, idx_pcap = cap;
    }
    size_t j = prog_pair_hash(vs, fs) & (idx_pcap - 1);
    while (idx_ptab[j].vs) {
        if (idx_ptab[j].vs == vs && idx_ptab[j].fs == fs) {
            if (ptcl) idx_ptab[j].ptcl = 1;
            return;
        }
        j = (j + 1) & (idx_pcap - 1);
    }
    idx_ptab[j] = (IdxProg){vs, fs, ptcl, {0}};
    idx_pn++;
}

static uint32_t rd32(const uint8_t *d, size_t o) { uint32_t v; memcpy(&v, d + o, 4); return v; }
static uint64_t rd64(const uint8_t *d, size_t o) { uint64_t v; memcpy(&v, d + o, 8); return v; }

// Code offsets seen in the current file (caches computed stage hash so variations reuse it)
typedef struct { uint64_t off, hash; } OffEnt;
static OffEnt *off_tab;
static size_t off_cap, off_n;
static void off_reset(void) { if (off_tab) memset(off_tab, 0, off_cap * sizeof *off_tab); off_n = 0; }
static bool off_get_or_add(uint64_t o, const uint8_t *code, uint32_t len, uint64_t *out_h) {
    o++;  // (0 = empty)
    if (off_n * 2 >= off_cap) {
        size_t cap = off_cap ? off_cap * 2 : 4096;
        OffEnt *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < off_cap; i++)
            if (off_tab[i].off) {
                size_t j = (off_tab[i].off * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1);
                while (t[j].off) j = (j + 1) & (cap - 1);
                t[j] = off_tab[i];
            }
        free(off_tab);
        off_tab = t, off_cap = cap;
    }
    size_t j = (o * 0x9E3779B97F4A7C15ull >> 20) & (off_cap - 1);
    while (off_tab[j].off) {
        if (off_tab[j].off == o) {
            *out_h = off_tab[j].hash;
            return false;
        }
        j = (j + 1) & (off_cap - 1);
    }
    uint64_t h = shader_code_hash(code, len);
    off_tab[j] = (OffEnt){o, h};
    off_n++;
    *out_h = h;
    return true;
}

// One BNSH container at d[b..]: its shader programs' stage codes and (vs, fs) pairs. Every offset is checked against the container.
static void idx_bnsh(const uint8_t *d, size_t n, size_t b, uint32_t file, uint8_t is_ptcl, unsigned *budget) {
    if (b + 0x20 > n || memcmp(d + b + 0xC, "\xff\xfe", 2)) return;
    size_t fsz = rd32(d, b + 0x1C), first;
    if (fsz < 0x40 || b + fsz > n) return;
    first = (size_t)d[b + 0x16] | (size_t)d[b + 0x17] << 8;
    if (first + 0x28 > fsz || memcmp(d + b + first, "grsc", 4)) return;
    size_t c = first + 0x10;                      // container data: variation count +0xC, variations +0x10
    uint32_t nvar = rd32(d, b + c + 0xC);
    uint64_t pvar = rd64(d, b + c + 0x10);
    if (pvar >= fsz || nvar > (fsz - pvar) / 0x40) return;
    for (uint32_t v = 0; v < nvar; v++) {
        uint64_t pbin = rd64(d, b + pvar + (uint64_t)v * 0x40 + 0x10);  // variation: binary program
        if (!pbin || pbin > fsz - 0x38) continue;
        if (budget) {
            if (!*budget) return;
            --*budget;
        }
        ShaderBlob stages[2] = {0};
        uint64_t vs_h = 0, fs_h = 0;
        bool has_geom_tess = false;
        for (int s = 0; s < 6; s++) {                                     // program: stage codes +8 (VS..CS)
            uint64_t pc = rd64(d, b + pbin + 8 + 8 * (uint64_t)s);
            if (!pc || pc > fsz - 0x20) continue;
            if (s >= 1 && s <= 3) has_geom_tess = true;
            uint64_t pctl = rd64(d, b + pc + 8), pcode = rd64(d, b + pc + 0x10);
            uint32_t csz = rd32(d, b + pc + 0x18);
            if (pctl > fsz || fsz - pctl < 0x750 || pcode >= fsz || csz > fsz - pcode) continue;
            uint32_t coff = rd32(d, b + pctl + 0x700), cs = rd32(d, b + pctl + 0x6FC);
            if (!coff || coff > csz || cs > csz - coff) continue;
            uint32_t len = coff + cs;
            uint64_t h = 0;
            if (budget) {
                // Streaming is read-only. Never touch the indexer's scratch hash table.
                if ((s != 0 && s != 4) || len > (256u << 10)) continue;
                h = shader_code_hash(d + b + pcode, len);
                stages[s == 4] = (ShaderBlob){d + b + pcode, len, NULL, coff, cs};
            } else if (off_get_or_add(b + pcode, d + b + pcode, len, &h))
                idx_add(h, file, (uint32_t)(b + pcode), len, coff, cs);
            if (s == 0) vs_h = h;
            else if (s == 4) fs_h = h;
        }
        if (!budget) {
            if (vs_h && !has_geom_tess) idx_prog_add(vs_h, fs_h, is_ptcl);
            continue;
        }
#ifdef _WIN32
        if (!vs_h || !fs_h || has_geom_tess) continue;
        size_t j = prog_pair_hash(vs_h, fs_h) & (idx_pcap - 1);
        while (idx_ptab[j].vs) {
            if (idx_ptab[j].vs == vs_h && idx_ptab[j].fs == fs_h && idx_ptab[j].ptcl) {
                renderer_warm_effect(vs_h, fs_h, stages);
                break;
            }
            j = (j + 1) & (idx_pcap - 1);
        }
#endif
    }
}

#ifdef _WIN32
static _Atomic bool stream_ready;
void shader_stream_effect(const uint8_t *data, size_t size) {
    if (!atomic_load(&stream_ready) || size > (8u << 20)) return;
    unsigned budget = 16;
    for (size_t i = 0; budget && i + 8 <= size; i += 8)
        if (!memcmp(data + i, "BNSH\0\0\0\0", 8)) idx_bnsh(data, size, i, 0, 1, &budget);
}
#endif

static void idx_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n > 0 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) == (size_t)n) {
        uint32_t file = (uint32_t)idx_nfiles;
        size_t plen = strlen(path);
        uint8_t is_ptcl = plen > 5 && !strcmp(path + plen - 5, ".ptcl");
        bool any = false;
        off_reset();
        for (size_t i = 0; i + 8 <= (size_t)n; i += 8)  // (containers are aligned)
            if (!memcmp(d + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(d, (size_t)n, i, file, is_ptcl, NULL); }
        if (any) {
            idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
            idx_files[idx_nfiles++] = (IdxSrc){strdup(path), NULL, -1};
        }
    }
    free(d);
    fclose(f);
}

// The main module (exefs/main, an NSO) holds a few shaders of its own in its data (LZ4-compressed in the file): its
// read-only and read-write data segments are kept decompressed for the run when they have any
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);
static void idx_nso(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = n > 0x100 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (raw && fread(raw, 1, (size_t)n, f) == (size_t)n && !memcmp(raw, "NSO0", 4)) {
        uint32_t flags = rd32(raw, 0xC);
        for (int sg = 1; sg < 3; sg++) {  // header: segment {file offset, memory offset, size} at 0x10 + 16 * i,
            uint32_t foff = rd32(raw, 0x10 + 16 * sg), size = rd32(raw, 0x18 + 16 * sg), csize = rd32(raw, 0x60 + 4 * sg);
            uint8_t *seg = size && size < (256u << 20) ? malloc(size) : NULL;  // file sizes at 0x60 + 4 * i
            bool ok = seg && (uint64_t)foff + csize <= (uint64_t)n;
            if (ok && (flags & (1u << sg))) ok = rt_lz4_decompress(raw + foff, csize, seg, size) == size;
            else if (ok) ok = csize >= size, memcpy(seg, raw + foff, ok ? size : 0);
            bool any = false;
            uint32_t file = (uint32_t)idx_nfiles;
            off_reset();
            for (size_t i = 0; ok && i + 8 <= size; i += 8)
                if (!memcmp(seg + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(seg, size, i, file, 0, NULL); }
            if (any) {
                idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
                idx_files[idx_nfiles++] = (IdxSrc){NULL, seg, -1};
            } else free(seg);
        }
    }
    free(raw);
    fclose(f);
}

// The shaders' code this player's runs kept (shader_seen.c shader_seen_code: Pokémon Z-A's are in no file the index
// reads). Read by header only; a broken tail is left out (shader_seen.c starts such a file again)
static void idx_store(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long end = ftell(f), off = 0;
    uint32_t file = (uint32_t)idx_nfiles;
    bool any = false;
    ShaderCodeHdr h;
    while (off < end && !fseek(f, off, SEEK_SET) && fread(&h, sizeof h, 1, f) == 1 && h.size &&
           h.size <= (uint64_t)(end - off - (long)sizeof h) &&
           (uint64_t)h.const_offset + h.const_size <= h.size) {  // (the constants inside the code)
        idx_add(h.hash, file, (uint32_t)(off + (long)sizeof h), h.size, h.const_offset, h.const_size);
        any = true;
        off += (long)sizeof h + h.size;
    }
    fclose(f);
    if (any) {
        idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
        idx_files[idx_nfiles++] = (IdxSrc){strdup(path), NULL, -1};
    }
}

// The RomFS image's own files (runtime/services/fs.c fs_romfs_list): Pokémon Legends: Arceus is served from the player's
// package with no romfs folder to scan (idx_dir found nothing, and a first start prepared no shader: only the code earlier
// runs had kept). Its shaders are *.bnsh files, its effects *.ptcl, its UI *.arc. LARECOMP_SHADER_ROMFS=0: not read.
extern int fs_romfs_list(void (*cb)(const char *path, uint64_t off, uint64_t size, void *ud), void *ud);
extern long long fs_romfs_pread(void *dst, uint64_t size, uint64_t off);
static int idx_rom_read;
#ifdef _WIN32
extern void fs_warm_startup(void);
#endif
static double ms_now(void);
static void (*idx_rom_prog)(int done, int total);
static void idx_romfs_file(const char *path, uint64_t off, uint64_t size, void *ud) {
    (void)ud;
    size_t l = strlen(path);
    bool is_ptcl = (l > 5 && !strcmp(path + l - 5, ".ptcl"));
    bool want = is_ptcl || (l > 5 && !strcmp(path + l - 5, ".bnsh")) ||
                (l > 6 && !strcmp(path + l - 6, ".bfsha")) || (l > 4 && !strcmp(path + l - 4, ".arc"));
    if (!want || size < 0x40 || size > (512u << 20)) return;
    uint8_t *d = malloc((size_t)size);
    if (!d) return;
#ifdef _WIN32
    double start = ms_now();
#endif
    if (fs_romfs_pread(d, size, off) == (long long)size) {
#ifdef _WIN32
        if (size <= (1u << 20) && ms_now() - start >= 8.0) (*(int *)ud)++;
#endif
        idx_rom_read++;
        if (idx_rom_prog && (idx_rom_read & 31) == 0) idx_rom_prog(0, 100);
        uint32_t file = (uint32_t)idx_nfiles;
        bool any = false;
        off_reset();
        for (size_t i = 0; i + 8 <= (size_t)size; i += 8)  // (containers are aligned)
            if (!memcmp(d + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(d, (size_t)size, i, file, is_ptcl ? 1 : 0, NULL); }
        if (any) {
            idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
            idx_files[idx_nfiles++] = (IdxSrc){NULL, NULL, (long long)off};
        }
    }
    free(d);
}
// Reading those ~2000 files out of the package takes ~30 s (first test, 2026-11-19), so what they hold is kept in
// cache/shader_romfs_index.bin: which shaders, in which file, where - checked against the image's file table (every
// file's place and size, mods included), and made again when that changes. Later starts read it in milliseconds.
#define ROM_INDEX_FILE "cache/shader_romfs_index.bin"
#define ROM_INDEX_MAGIC "PLASIDX2"
static uint64_t rom_key;
static void rom_key_file(const char *path, uint64_t off, uint64_t size, void *ud) {
    (void)ud;
    uint64_t h = rom_key ? rom_key : 1469598103934665603ull;
    for (const char *p = path; *p; p++) h = (h ^ (uint8_t)*p) * 0x100000001B3ull;
    h = (h ^ off) * 0x100000001B3ull;
    rom_key = (h ^ size) * 0x100000001B3ull;
}
static bool rom_index_load(void) {
    FILE *f = fopen(ROM_INDEX_FILE, "rb");
    if (!f) return false;
    char magic[8];
    uint64_t key;
    uint32_t nfiles, nent, nprog = 0;
    bool ok = fread(magic, 8, 1, f) == 1 && !memcmp(magic, ROM_INDEX_MAGIC, 8) && fread(&key, 8, 1, f) == 1 &&
              key == rom_key && fread(&nfiles, 4, 1, f) == 1 && fread(&nent, 4, 1, f) == 1 &&
              fread(&nprog, 4, 1, f) == 1 && nfiles < (1u << 20) && nent < (1u << 24) && nprog < (1u << 24);
    uint64_t *offs = ok ? malloc(sizeof *offs * (nfiles ? nfiles : 1)) : NULL;
    ok = ok && offs && fread(offs, 8, nfiles, f) == nfiles;
    IdxEnt *ents = ok ? malloc(sizeof *ents * (nent ? nent : 1)) : NULL;
    ok = ok && ents && fread(ents, sizeof *ents, nent, f) == nent;
    IdxProg *progs = ok ? malloc(sizeof *progs * (nprog ? nprog : 1)) : NULL;
    ok = ok && progs && fread(progs, sizeof *progs, nprog, f) == nprog;
    fclose(f);
    if (ok) {
        uint32_t base = (uint32_t)idx_nfiles;
        idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + nfiles));
        for (uint32_t i = 0; i < nfiles; i++) idx_files[idx_nfiles++] = (IdxSrc){NULL, NULL, (long long)offs[i]};
        for (uint32_t i = 0; i < nent; i++)
            if (ents[i].file < nfiles)
                idx_add(ents[i].hash, base + ents[i].file, ents[i].off, ents[i].size, ents[i].const_offset, ents[i].const_size);
        for (uint32_t i = 0; i < nprog; i++)
            idx_prog_add(progs[i].vs, progs[i].fs, progs[i].ptcl);
        LOG("[shader] index: %u shaders (%u pairs) in %u of the game's files (" ROM_INDEX_FILE ")\n", nent, nprog, nfiles);
    }
    free(offs);
    free(ents);
    free(progs);
    return ok;
}
static void rom_index_save(int first_file) {
    uint32_t nfiles = (uint32_t)(idx_nfiles - first_file), nent = 0, nprog = (uint32_t)idx_pn;
    for (size_t i = 0; i < idx_cap; i++)
        if (idx_tab[i].hash && idx_tab[i].file >= (uint32_t)first_file) nent++;
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", ROM_INDEX_FILE);
    mkdir("cache", 0755);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fwrite(ROM_INDEX_MAGIC, 8, 1, f);
    fwrite(&rom_key, 8, 1, f);
    fwrite(&nfiles, 4, 1, f);
    fwrite(&nent, 4, 1, f);
    fwrite(&nprog, 4, 1, f);
    for (uint32_t i = 0; i < nfiles; i++) { uint64_t o = (uint64_t)idx_files[first_file + i].rom_off; fwrite(&o, 8, 1, f); }
    for (size_t i = 0; i < idx_cap; i++)
        if (idx_tab[i].hash && idx_tab[i].file >= (uint32_t)first_file) {
            IdxEnt e = idx_tab[i];
            e.file -= (uint32_t)first_file;
            fwrite(&e, sizeof e, 1, f);
        }
    for (size_t i = 0; i < idx_pcap; i++)
        if (idx_ptab[i].vs) fwrite(&idx_ptab[i], sizeof idx_ptab[i], 1, f);
    bool ok = fclose(f) == 0;
#ifdef _WIN32
    if (ok) remove(ROM_INDEX_FILE);
#endif
    if (!ok || rename(tmp, ROM_INDEX_FILE)) remove(tmp);
}
static void idx_romfs(void (*progress)(int done, int total)) {
    const char *e = getenv("LARECOMP_SHADER_ROMFS");
    if (e && !atoi(e)) return;
    rom_key = 0;
    int n = fs_romfs_list(rom_key_file, NULL);
    if (!n || rom_index_load()) return;
    size_t before = idx_n;
    int first_file = idx_nfiles;
    double t0 = ms_now();
    idx_rom_prog = progress;
    int slow_reads = 0;
    fs_romfs_list(idx_romfs_file, &slow_reads);
#ifdef _WIN32
    // Wait for the sequential scan to finish before sharing the disk.
    if (slow_reads >= 8) fs_warm_startup();
#endif
    idx_rom_prog = NULL;
    LOG("[shader] index: %zu shaders in %d of the game's %d files (%.0f ms, kept in " ROM_INDEX_FILE ")\n", idx_n - before,
        idx_rom_read, n, ms_now() - t0);
    rom_index_save(first_file);
}

static void idx_dir(const char *dir, int depth) {
    DIR *dd = depth < 8 ? opendir(dir) : NULL;
    if (!dd) return;
    struct dirent *e;
    while ((e = readdir(dd))) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        size_t l = strlen(e->d_name);
        const char *ext = l > 5 ? e->d_name + l - 5 : "";
        if (!strcmp(ext, "bfsha") || !strcmp(ext, ".ptcl") || (l > 4 && !strcmp(e->d_name + l - 4, ".arc"))) idx_file(p);
        else {
            struct stat sb;
            if (stat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) idx_dir(p, depth + 1);
        }
    }
    closedir(dd);
}

// The shader's code (+ its constants), read from the game files; NULL: not there
static uint8_t *blob_read(const IdxEnt *e, ShaderBlob *b, FILE **files) {
    size_t size;
    uint8_t *d = prep_pack_get(PACK_GAME, e->hash, &size, 0x100);
    if (d && size == e->size) {
        *b = (ShaderBlob){d, e->size, NULL, e->const_offset, e->const_size};
        return d;
    }
    free(d);
    d = calloc(1, (size_t)e->size + 0x100);
    if (!d) return NULL;  // (zero padding past the constants)
    if (idx_files[e->file].mem) memcpy(d, idx_files[e->file].mem + e->off, e->size);
    else if (idx_files[e->file].rom_off >= 0) {
        if (fs_romfs_pread(d, e->size, (uint64_t)idx_files[e->file].rom_off + e->off) != (long long)e->size) { free(d); return NULL; }
    } else {
        FILE **f = &files[e->file];
        if (!*f && !(*f = fopen(idx_files[e->file].path, "rb"))) { free(d); return NULL; }
        if (fseek(*f, (long)e->off, SEEK_SET) || fread(d, 1, e->size, *f) != e->size) { free(d); return NULL; }
    }
    prep_pack_put(PACK_GAME, e->hash, d, e->size, NULL, 0);
    *b = (ShaderBlob){d, e->size, NULL, e->const_offset, e->const_size};
    return d;
}

// ------------------------------------------------------------------ cache tags
#ifndef SHADER_TRANSLATOR_ID
#define SHADER_TRANSLATOR_ID "dev"
#endif
const char *larecomp_version(void);  // runtime/ui/launcher.mm

void shader_cache_tag(char *out, size_t n, const char *gpu) {
    snprintf(out, n, "%s translator %s cache %d | %s", larecomp_version(), SHADER_TRANSLATOR_ID, SHADER_CACHE_VERSION, gpu);
}

bool shader_cache_tag_ok(const char *tag_path, const char *tag) {
    FILE *f = fopen(tag_path, "rb");
    if (!f) return false;
    char have[1024];
    size_t got = fread(have, 1, sizeof have - 1, f);
    fclose(f);
    have[got] = 0;
    return !strcmp(have, tag);
}

bool shader_cache_write(const char *path, const void *data, size_t n) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdir("cache", 0755);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (ok) {
#ifdef _WIN32
        ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
        ok = rename(tmp, path) == 0;
#endif
    }
    if (!ok) remove(tmp);
    return ok;
}

void shader_cache_tag_write(const char *tag_path, const char *tag) { shader_cache_write(tag_path, tag, strlen(tag)); }

// ------------------------------------------------------------------ the run
static const char shipped_list[] =
#include "shader_variants.inc"
    ;

const char *shader_prep_shipped_list(void) { return shipped_list; }

// The game files' shaders as one id (order-independent): another game version has another
static uint64_t idx_game_id(void) {
    uint64_t g = idx_n;
    for (size_t i = 0; i < idx_cap; i++)
        if (idx_tab[i].hash) g += (idx_tab[i].hash ^ (idx_tab[i].hash >> 31)) * 0x9E3779B97F4A7C15ull;
    return g ? g : 1;
}

static double ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel);
#include "prep_pack.inc"

bool shader_prep_run(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;  // (one run at a time: the index, the translator)
    pthread_mutex_lock(&one);
    bool ok = prep_run_locked(romfs, progress, cancel);
    pthread_mutex_unlock(&one);
    return ok;
}

typedef struct { uint64_t vs, fs; } PrepPair;
static bool prep_pair_seen(PrepPair *tab, size_t cap, uint64_t vs, uint64_t fs) {
    if (!vs || !cap) return false;
    for (size_t j = prog_pair_hash(vs, fs) & (cap - 1); tab[j].vs; j = (j + 1) & (cap - 1))
        if (tab[j].vs == vs && tab[j].fs == fs) return true;
    return false;
}
static bool prep_pair_add(PrepPair **tab, size_t *cap, size_t *n, uint64_t vs, uint64_t fs) {
    if (!vs) return false;
    if (*n * 2 >= *cap) {
        size_t nc = *cap ? *cap * 2 : 16384;
        PrepPair *t = calloc(nc, sizeof *t);
        for (size_t i = 0; i < *cap; i++)
            if ((*tab)[i].vs) {
                size_t j = prog_pair_hash((*tab)[i].vs, (*tab)[i].fs) & (nc - 1);
                while (t[j].vs) j = (j + 1) & (nc - 1);
                t[j] = (*tab)[i];
            }
        free(*tab);
        *tab = t, *cap = nc;
    }
    size_t j = prog_pair_hash(vs, fs) & (*cap - 1);
    while ((*tab)[j].vs) {
        if ((*tab)[j].vs == vs && (*tab)[j].fs == fs) return false;
        j = (j + 1) & (*cap - 1);
    }
    (*tab)[j] = (PrepPair){vs, fs};
    (*n)++;
    return true;
}

static void prep_throttle(void (*progress)(int done, int total), int done, int total,
                          const volatile int *cancel, int max_pending) {
    while (!(cancel && *cancel) && renderer_prepare_pending() > max_pending) {
        if (progress) progress(done - renderer_prepare_pending(), total + 1);
        struct timespec ts = {0, 3000000};
        nanosleep(&ts, NULL);
    }
    if (progress) progress(done - renderer_prepare_pending(), total + 1);
}

static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    double t0 = ms_now();
    char *list = NULL;
    bool custom_list = false;
    if (getenv("LARECOMP_SHADER_LIST")) {
        custom_list = true;
        FILE *f = fopen(getenv("LARECOMP_SHADER_LIST"), "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            list = calloc(1, (size_t)(n > 0 ? n : 0) + 1);
            if (n > 0 && fread(list, 1, (size_t)n, f) != (size_t)n) list[0] = 0;
            fclose(f);
        }
    } else list = strdup(shipped_list);
    if (!renderer_prepare_begin()) { free(list); LOG("[shader] preparation: no GPU device yet\n"); return false; }
    uint64_t seen_game;
    char *seen = shader_seen_read(&seen_game);  // (the player's own list: after the shipped one)
    int base_total = 0;
    for (char *p = list; p && *p; p++) base_total += *p == '\n';
    for (char *p = seen; p && *p; p++) base_total += *p == '\n';
    if (progress) progress(0, base_total + 1);
    static uint64_t source_game_id;
    if (!idx_n) {
        idx_dir(romfs, 0);
        idx_romfs(progress);
        char main_nso[1100];  // (<game files>/exefs/main, next to romfs/)
        snprintf(main_nso, sizeof main_nso, "%s/../exefs/main", romfs);
        idx_nso(main_nso);
        // The player learns more effects in every area. They extend the lookup
        // table, but must not invalidate the pack for the same game on reboot.
        // Keep the old fallback for titles with no indexable source shaders.
        source_game_id = idx_n ? idx_game_id() : 0;
        idx_store(SHADER_CODE_FILE);
    }
    if ((!list || !*list) && (!seen || !*seen) && !idx_pn) {
        free(list);
        free(seen);
        LOG("[shader] preparation: no shaders found\n");
        return false;
    }
    double t_idx = ms_now() - t0;
    uint64_t game = source_game_id ? source_game_id : idx_game_id();
    pack_begin(game);
    if (idx_n) {  // (the player's list of other game files - none yet, or an update: only what this game has)
        char *keep = NULL;
        if (seen && seen_game != game) {
            size_t n = 0;
            keep = calloc(1, strlen(seen) + 1);
            for (char *line = seen, *next; *line; line = next) {
                next = strchr(line, '\n');
                size_t l = next ? (size_t)(next - line) : strlen(line);
                next = next ? next + 1 : line + l;
                char one[2048];
                ShaderRec r;
                if (l >= sizeof one) continue;
                memcpy(one, line, l), one[l] = 0;
                if (!shader_rec_parse(one, &r) || !idx_find(r.vs) || (r.kind == 'G' && r.fs && !idx_find(r.fs))) continue;
                memcpy(keep + n, line, l), n += l, keep[n++] = '\n';
            }
            free(seen);
            seen = strdup(keep);
        }
        shader_seen_prep_done(game, keep);
        free(keep);
    }
    bool prep_rom_pairs = !custom_list && (getenv("LARECOMP_SHADER_PLA_ROM") && atoi(getenv("LARECOMP_SHADER_PLA_ROM")));
    int total = base_total + (prep_rom_pairs ? (int)idx_pn : 0);
    FILE **files = calloc((size_t)idx_nfiles + 1, sizeof *files);
    PrepPair *ptab = NULL;
    size_t pcap = 0, pn = 0;
    int done = 0, prepared = 0, prepared_seen = 0, prepared_rom = 0, missing = 0, failed = 0;
    for (int own = 0; own < 2; own++)  // the shipped list, then the player's own
    for (char *line = own ? seen : list, *next; line && *line && !(cancel && *cancel); line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        else next = line + strlen(line);
        ShaderRec r;
        if (!shader_rec_parse(line, &r)) continue;
        if (own && !custom_list && shader_seen_shipped(line)) continue;  // (prepared already)
        const IdxEnt *ev = idx_find(r.vs), *ef = (r.kind == 'G' && r.fs) ? idx_find(r.fs) : NULL;
        ShaderBlob bv = {0}, bf = {0};
        uint8_t *dv = ev ? blob_read(ev, &bv, files) : NULL, *df = ef ? blob_read(ef, &bf, files) : NULL;
        if (!dv || (r.kind == 'G' && r.fs && !df)) missing++;
        else if (renderer_prepare(&r, &bv, &bf)) {
            *(own ? &prepared_seen : &prepared) += 1;
            if (r.kind == 'G') prep_pair_add(&ptab, &pcap, &pn, r.vs, r.fs);
        } else failed++;
        free(dv);
        free(df);
        done++;
        if ((done & 7) == 0) prep_throttle(progress, done, total, cancel, 128);
    }
    if (prep_rom_pairs && !(cancel && *cancel)) {
        int extra = 0;
        for (size_t i = 0; i < idx_pcap; i++)
            if (idx_ptab[i].vs && !prep_pair_seen(ptab, pcap, idx_ptab[i].vs, idx_ptab[i].fs)) extra++;
        total = done + extra;
        // Precompile PLA RomFS move effects (.ptcl) first, then remaining shaders (SPIR-V & shader modules only:
        // avoids heavy guessed VkPipeline JIT compiles while eliminating move-effect shader compile hitches).
        for (int ptcl_pass = 1; ptcl_pass >= 0 && !(cancel && *cancel); ptcl_pass--) {
            for (size_t i = 0; i < idx_pcap && !(cancel && *cancel); i++) {
                if (!idx_ptab[i].vs || (int)idx_ptab[i].ptcl != ptcl_pass) continue;
                if (prep_pair_seen(ptab, pcap, idx_ptab[i].vs, idx_ptab[i].fs)) continue;
                prep_pair_add(&ptab, &pcap, &pn, idx_ptab[i].vs, idx_ptab[i].fs);
                ShaderRec r = {
                    .kind = 'G',
                    .vs = idx_ptab[i].vs,
                    .fs = idx_ptab[i].fs,
                    .flags = SR_PROG_ONLY,
                };
                const IdxEnt *ev = idx_find(r.vs), *ef = r.fs ? idx_find(r.fs) : NULL;
                ShaderBlob bv = {0}, bf = {0};
                uint8_t *dv = ev ? blob_read(ev, &bv, files) : NULL, *df = ef ? blob_read(ef, &bf, files) : NULL;
                if (!dv || (r.fs && !df)) missing++;
                else if (renderer_prepare(&r, &bv, &bf)) prepared_rom++;
                else failed++;
                free(dv);
                free(df);
                done++;
                if ((done & 15) == 0) prep_throttle(progress, done, total, cancel, 128);
            }
        }
    }
    free(ptab);
    prep_throttle(progress, done, total, cancel, 0);
    pack_end(!(cancel && *cancel));
    if (!(cancel && *cancel)) renderer_prepare_end();
    if (progress) progress(total + 1, total + 1);
    for (int i = 0; i < idx_nfiles; i++) if (files[i]) fclose(files[i]);
    free(files);
    free(list);
    free(seen);
    LOG("[shader] prepared %d + %d seen before + %d romfs (move effects & shaders), not found %d%s%s (%d failed; index %zu shaders / %zu pairs in %.0f ms, total %.0f ms)\n",
        prepared, prepared_seen, prepared_rom, missing, cancel && *cancel ? ", " : "", cancel && *cancel ? "skipped" : "",
        failed, idx_n, idx_pn, t_idx, ms_now() - t0);
    return true;
}

// (at the game's GPU device setup) Pokémon Z-A: always - the start screen can't prepare its shaders (vulkan/exec.c
// renderer_prepare_begin), and here, during its logos, the ones its earlier runs kept (shader_seen_code) take well
// under a second with warm caches. LARECOMP_SHADER_PREP=0: not; =1: Link's Awakening too (tests).
// The preparation's progress on screen (a black frame with a notice line: vulkan/device.c backend_notice_frame), once
// it has taken over 1.5 s - with warm caches it is done in well under a second and nothing shows. After a driver or
// PokeLA-Victor update it can take minutes on a slow driver (#291: 338 s on an Intel HD 520) with the window black, and
// players closed it as a hang (#291 #297). Ten frames a second at most.
static bool boot_shown;
static void boot_progress(int done, int total) {
    extern void backend_notice_frame(void) __attribute__((weak));  // (Vulkan only: Metal shows nothing)
    extern void menu_notice(const char *text, int seconds);
    static double t0, last;
    double now = ms_now();
    if (!t0) t0 = now;
    static double after = -1;  // (LARECOMP_PREP_NOTICE_MS: from how long; 0 at once, tests)
    if (after < 0) after = getenv("LARECOMP_PREP_NOTICE_MS") ? atof(getenv("LARECOMP_PREP_NOTICE_MS")) : 1500;
    if (!backend_notice_frame || now - t0 < after || now - last < 100) return;
    last = now, boot_shown = true;
    char s[200];
    int pct = total > 0 ? (int)(100.0 * (done < 0 ? 0 : done) / total) : 0;
    snprintf(s, sizeof s, "Preparing shaders & move effects: %d%% (one-time setup, please wait)",
             pct > 100 ? 100 : pct);
    menu_notice(s, 2);
    backend_notice_frame();
}

void shader_prep_boot(const char *romfs) {
    extern int g_game_is_la;  // (runtime/rt.h)
    const char *e = getenv("LARECOMP_SHADER_PREP");
    if (g_game_is_la ? !(e && atoi(e)) : (e && !atoi(e))) return;
    bool prepared = shader_prep_run(romfs, boot_progress, NULL);
#ifdef _WIN32
    const char *stream = getenv("LARECOMP_STREAM_SHADERS");
    atomic_store(&stream_ready, prepared && idx_pcap && (!stream || atoi(stream)));
#else
    (void)prepared;
#endif
    if (boot_shown) {
        extern void menu_notice(const char *text, int seconds);
        menu_notice("Shaders ready.", 2);
    }
}

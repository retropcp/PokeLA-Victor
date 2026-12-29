"""Replay transform feedback writes against a byte map. No GPU or game files needed."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "runtime/nvn/vulkan/exec.c").read_text()
queue = source[source.index("static void xm_queue_range("):source.index("// before a transform feedback draw")]
lookup = source[source.index("static bool xm_lookup("):source.index("\n}", source.index("static bool xm_lookup(")) + 2]
invalidate = source[source.index("static void gfx_fill_invalid(void) {"):source.index("// (the copies in and out of gfast_buf, ordered")]
choose = source[source.index("#define XM_SIZE_MB"):source.index("#define XM_CHUNK")]
window = source[source.index("static void xm_window(void) {"):source.index("// The mirror and the heap differ")]
harness = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "check failed at %d: %s\n", __LINE__, #x); exit(1); } } while (0)
typedef struct { uint64_t srcOffset, dstOffset, size; } VkBufferCopy;
static VkBufferCopy xm_back[256];
static int xm_back_n;
static uint64_t xm_lo = 100, gwin_base = 50, gmem_lo;
static int gfx_cp_n, gfx_cache_n, gfx_stat_invalid;
static bool gfx_invalidated;
static struct { uint64_t lo, hi, off; } gfx_cache[64];
#define VK_MEMORY_HEAP_DEVICE_LOCAL_BIT 1
#define VK_MAX_MEMORY_HEAPS 1
#define VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU 2
#define ENV(name) NULL
#define LOG(...) ((void)0)
typedef struct { uint64_t budget, usage; } VmaBudget;
typedef struct { int memoryHeapCount; struct { int flags; } memoryHeaps[1]; } VkPhysicalDeviceMemoryProperties;
static VkPhysicalDeviceMemoryProperties mp_test = {1, {{1}}};
static struct { struct { unsigned vendorID, deviceType; struct { uint64_t maxStorageBufferRange; } limits; } props; } g_vk;
static uint64_t g_program_id, xm_size, xm_below, room_test;
static bool xm_try_smaller;
#define vmaGetMemoryProperties(vma, ptr) (*(ptr) = &mp_test)
#define vmaGetHeapBudgets(vma, b) ((b)[0] = (VmaBudget){room_test, 0})
typedef uint64_t VkBuffer, VkDeviceSize;
static VkBuffer xm_buf = 7;
static bool xm_all_written(uint64_t addr, uint64_t size) { return addr == xm_lo + 32 && size == 16; }
""" + choose + window + queue + invalidate + lookup + r"""
int main(int argc, char **argv) {
    if (argc == 6) {
        g_program_id = 0x01001f5010dfa000ull;
        g_vk.props.vendorID = atoi(argv[4]);
        g_vk.props.deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        g_vk.props.limits.maxStorageBufferRange = (uint64_t)atoi(argv[5]) << 20;
        room_test = (uint64_t)atoi(argv[1]) << 20;
        xm_size = (uint64_t)XM_SIZE_MB << 20;
        xm_below = (uint64_t)XM_BELOW_MB << 20;
        xm_window();
        CHECK(xm_size == ((uint64_t)atoi(argv[2]) << 20));
        CHECK(xm_below == ((uint64_t)atoi(argv[3]) << 20));
        CHECK(xm_try_smaller == (g_vk.props.vendorID == 0x10de && atoi(argv[2]) > 64));
        if (xm_try_smaller && atoi(argv[2]) == 128) {
            xm_shrink();
            CHECK(xm_try_smaller && xm_size == (96ull << 20) && xm_below == (76ull << 20));
        }
        if (xm_try_smaller) {
            xm_shrink();
            CHECK(!xm_try_smaller && xm_size == (64ull << 20) && xm_below == (16ull << 20));
        }
        return 0;
    }
    // The same range can be bound as vertex data or indices. Only vertices can use the mirror.
    VkBuffer buf = 0;
    VkDeviceSize off = 0;
    CHECK(!xm_lookup(1, xm_lo + 32, 16, &buf, &off) && !buf && !off);
    CHECK(xm_lookup(0, xm_lo + 32, 16, &buf, &off) && buf == xm_buf && off == 32);
    CHECK(!xm_lookup(0, xm_lo + 32, 32, &buf, &off));
    // Three descending streams in a skinned draw. Leave the padding after them alone.
    xm_queue_range(0x2f0, 0x468);
    xm_queue_range(0x178, 0x178);
    xm_queue_range(0, 0x178);
    xm_queue_range(0x760, 16);
    CHECK(xm_back_n == 2 && xm_back[0].size == 0x758);
    for (int pass = 0; pass < 10000; pass++) {
        int bytes[512] = {0};
        xm_back_n = 0;
        for (int i = 0; i < 80; i++) {
            int at = rand() % 500, len = rand() % 12 + 1;
            for (int j = at; j < at + len; j++) bytes[j] = 1;
            xm_queue_range(at, len);
        }
        gfx_cache_n = 64;
        gfx_invalidated = false;
        for (int i = 0; i < 64; i++) {
            gfx_cache[i].lo = 50 + 8 * i;
            gfx_cache[i].hi = 58 + 8 * i;
            gfx_cache[i].off = i;
        }
        gfx_invalidate_xm();
        int kept = 0;
        for (int i = 0; i < 64; i++) {
            int touched = 0;
            for (int j = 0; j < 8; j++) touched |= bytes[i * 8 + j];
            if (!touched) { CHECK(kept < gfx_cache_n && gfx_cache[kept].off == (uint64_t)i); kept++; }
        }
        CHECK(kept == gfx_cache_n);
        for (int i = 0; i < xm_back_n; i++) {
            VkBufferCopy r = xm_back[i];
            CHECK(r.dstOffset == 50 + r.srcOffset && r.srcOffset + r.size <= 512);
            for (uint64_t j = r.srcOffset; j < r.srcOffset + r.size; j++) CHECK(--bytes[j] == 0);
        }
        for (int i = 0; i < 512; i++) CHECK(!bytes[i]);
    }
    gfx_cp_n = 1;
    gfx_invalidate_xm();
    CHECK(gfx_invalidated);
    puts("Transform feedback ranges and cache invalidation passed");
}
"""

with tempfile.TemporaryDirectory() as folder:
    src = Path(folder) / "xfb.c"
    exe = Path(folder) / ("xfb.exe" if os.name == "nt" else "xfb")
    src.write_text(harness)
    subprocess.run(shlex.split(os.environ.get("CC", "clang")) + ["-std=c11", "-O2", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=10)
    for case in [
        (1023, 64, 16, 0x10de, 128), (1024, 96, 76, 0x10de, 128),
        (2047, 96, 76, 0x10de, 128), (2048, 128, 96, 0x10de, 128),
        (4096, 96, 76, 0x10de, 96), (4096, 64, 16, 0x10de, 64),
        (4096, 64, 16, 0x1002, 128), (8192, 128, 96, 0x1002, 128),
    ]:
        subprocess.run([str(exe), *map(str, case)], check=True, timeout=10)

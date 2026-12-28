"""Exercise Linux boot and guest buffer selection with fake firmware, NPDM and Vulkan calls."""
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile

runtime = Path(__file__).resolve().parents[1] / 'runtime'
main = (runtime / 'main.c').read_text(encoding='utf-8')
vk = (runtime / 'nvn/vulkan/exec.c').read_text(encoding='utf-8')
settings = (runtime / 'settings.c').read_text(encoding='utf-8')
boot = main[main.index('static void boot('):].split('    char why[512];', 1)[0]
limits = '\n'.join(re.findall(r'^#define HEAP_(?:BASE|MAX)\s+\w+', (runtime / 'rt.h').read_text(encoding='utf-8'), re.M))
limits += '\n' + '\n'.join(re.findall(r'^#define SNAP_(?:HALF|RING) .*', vk, re.M))
translate = vk[vk.index('typedef struct { uint64_t base, max; bool phys; } GWin;'):vk.index('// Translates both stages')]
window = vk[vk.index('static uint64_t gmem_lo, gmem_window;'):vk.index('// Host memory [host, host + size)')]
prepare = vk[vk.index('void backend_guest_heap_prepare('):vk.index('static uint64_t gmem_tried;')]
info = vk[vk.index('static uint64_t gmem_want_end(void) {'):vk.index('// ---- the guest heap for shaders')]
deck_end = settings.index('\n}', settings.index('int settings_on_steam_deck(void) {')) + 2
deck = settings[settings.index('static bool dmi_matches('):deck_end].replace('/sys/class/dmi/id/', '')

harness = r'''
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef __linux__
#define __linux__ 1
#endif
#define ENV(key) NULL
#define LOG(...) ((void)0)
#define VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU 1
''' + limits + r'''
static const char *g_romfs_dir;
static int g_game_is_la = 1;
static uint64_t g_program_id, g_system_resource_size;
static bool gmem_dmabuf, gmem_userptr, gc_lazy;
static uint64_t gmem_buf, gmem_size, maxwell_gmem_base, maxwell_gmem_size;
static unsigned imports, maxwell_gmem_chunk_shift, maxwell_gmem_fast_gfx;
static struct { int dev, host_import; struct { int vendorID, deviceType; } props; } g_vk = {1, 1, {0x1002}};
typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;
typedef struct { uint64_t buf, off; } VkSpan;
void ui_window_init(void) {}
static unsigned gmem_chunk_shift(void) { return 0; }
static bool maxwell_gmem_fast_gfx_on(void) { return false; }
static void plat_commit(uint64_t a, uint64_t size) { abort(); }
static void plat_write_tracking_off(const char *why) {}
static VkSpan vk_transient_copy(void *p, size_t n, int align) { abort(); }
// Arceus boot trace: a 16 MiB heap beside a 3205 MiB physical pool.
static uint64_t kernel_heap_size(void) { return g_game_is_la ? HEAP_MAX : 16ull << 20; }
static uint64_t kernel_phys_largest(uint64_t *a) {
    *a = 0x7b77b00000ull;
    return g_game_is_la ? 0 : 0xc8500000ull;
}
static uint64_t snap_ring_end(void) { return g_game_is_la ? 0 : 0xc8500000ull + SNAP_RING; }
''' + translate + window + r'''
// Simulate RADV successfully mapping the entire heap. Its size alone is
// sufficient for the smaller physical pool, but the two addresses differ.
static void guest_heap_dmabuf(void) {
    gmem_dmabuf = true;
    gmem_buf = HEAP_BASE;
    gmem_size = HEAP_MAX;
}
static bool gmem_import(uint64_t lo, uint64_t size) {
    imports++;
    gmem_buf = gwin_base + lo;
    gmem_lo = lo;
    gmem_size = size;
    return true;
}
''' + prepare + info + boot + '}\n' + deck + r'''
int main(int argc, char **argv) {
    assert(settings_on_steam_deck() == atoi(argv[1]));
    g_vk.props.deviceType = atoi(argv[3]);
    boot(".");
    int heap = atoi(argv[2]);
    translate_globals_set();
    VkDescriptorBufferInfo b = gmem_info();
    assert(g_game_is_la == heap && gmem_dmabuf == heap && gmem_userptr != heap);
    assert(b.buffer == maxwell_gmem_base && b.range == maxwell_gmem_size);
    if (heap) assert(b.buffer == HEAP_BASE);
    else {
        uint64_t len = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1ull << 30 : 0xc9500000ull;
        assert(b.buffer == 0x7b77b00000ull + gmem_want_end() - len && b.range == len);
        // The lower exposure buffer, glyph instances and last byte of the staging ring.
        uint64_t top = 0x7b77b00000ull + 0xc8500000ull;
        assert(GM_IN(top - (790ull << 20), 16) && GM_IN(top - (257ull << 20), 16));
        assert(GM_IN(top + SNAP_RING - 1, 1) && !GM_IN(HEAP_BASE, 1));
    }
    for (int i = 0; i < 1000; i++) assert(gmem_info().buffer == b.buffer);
    assert(imports == (heap ? 0 : 1));
}
'''

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path / 'exefs').mkdir()
    (path / 'boot.c').write_text(harness, encoding='utf-8')
    exe = path / ('boot.exe' if os.name == 'nt' else 'boot')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-pthread', 'boot.c', '-o', str(exe)], cwd=path, check=True)
    env = dict(os.environ)
    env.pop('LARECOMP_VK_NO_GMEM', None)
    for vendor, product, deck_expected in [('Valve', 'Jupiter', 1), ('Valve', 'Galileo', 1),
                                           ('Valve', 'Steam Machine', 0), ('Valve', '', 0), ('Other', 'Jupiter', 0)]:
        (path / 'sys_vendor').write_text(vendor + '\n')
        (path / 'product_name').write_text(product + '\n')
        for heap, device in [(0, 2), (0, 1), (1, 2)]:
            npdm = bytearray(0x98)
            npdm[:4], npdm[0x80:0x84] = b'META', b'ACI0'
            struct.pack_into('<I', npdm, 0x70, 0x80)
            struct.pack_into('<Q', npdm, 0x90, 0x01006BB00C6F0000 if heap else 0x01001F5010DFA000)
            (path / 'exefs/main.npdm').write_bytes(npdm)
            subprocess.run([str(exe), str(deck_expected), str(heap), str(device)], cwd=path, env=env, check=True, timeout=5)
    print('Linux guest buffer selection and Deck model checks passed')

"""Check prepared shader keys and consecutive draws with the same code but different views."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')


def function(name):
    start = source.index(name)
    return source[start:source.index('\n}', start) + 2] + '\n'


harness = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "maxwell/shader.h"

typedef struct { uint64_t code_addr; } Stage;
typedef struct { unsigned stage_mask; Stage stages[2]; } NvnProgram;
typedef struct { _Atomic int state; ShaderInfo *vi, *fi; } Prog;
static int key_gen, prof_prog_memo, compiled;
static Prog progs[80];
static uint64_t prepared_key;
#define PREP_GET(tab, key) ((key) == prepared_key ? &progs[79] : NULL)
static bool key_memo_on(void) { return true; }
static uint64_t code_fp(Stage *s) { return s->code_addr; }
static Prog *get_program_(NvnProgram *np, ShaderKey *v, ShaderKey *f) {
    return &progs[compiled++];
}
''' + function('static uint64_t hash_fragment_key(') + function('static uint64_t prog_content_key(') + \
    function('static bool prepared_slots_match(') + function('static Prog *prepared_float_variant(') + \
    function('static Prog *get_program(') + function('static bool uses_dual_source(') + r'''
int main(void) {
    NvnProgram np = {3, {{1}, {2}}};
    ShaderKey v = {.glsl = 1}, f = {.glsl = 1};
    uint64_t base = prog_content_key(1, 2, &v, &f);
    prepared_key = base;
    ShaderInfo vi = {.ntex = 1}, fi = {.ntex = 1};
    vi.tex[0].handle_offset = 0x20;
    fi.tex[0].handle_offset = 0x20 + 8 * 4;
    Prog *ready = &progs[79];
    ready->vi = &vi;
    ready->fi = &fi;
    f.stencil_slots = 1u << 29;  // Left bound by an earlier pass during a camera turn
    assert(!prepared_float_variant(1, 2, &v, &f));  // still compiling
    ready->state = 1;
    assert(prepared_float_variant(1, 2, &v, &f) == ready);
    f.dual_source = true;
    assert(!prepared_float_variant(1, 2, &v, &f));
    f.dual_source = false;
    v.sint_slots = 1;
    assert(!prepared_float_variant(1, 2, &v, &f));
    v.sint_slots = 0;
    fi.tex[0].bindless = true;
    assert(!prepared_float_variant(1, 2, &v, &f));
    fi.tex[0].bindless = false;
    for (int slot = 0; slot < 32; slot++) {
        fi.tex[0].handle_offset = 0x20 + slot * 8;
        f.stencil_slots = 1u << slot;
        assert(!prepared_float_variant(1, 2, &v, &f));
        f.stencil_slots = 0;
        f.sint_slots = 1u << slot;
        assert(!prepared_float_variant(1, 2, &v, &f));
        f.sint_slots = 0;
    }
    Prog *last = get_program(&np, &v, &f);
    assert(last == get_program(&np, &v, &f));
    for (int slot = 0; slot < 32; slot++) {
        f.stencil_slots = 1u << slot;
        uint64_t u = prog_content_key(1, 2, &v, &f);
        Prog *up = get_program(&np, &v, &f);
        assert(u != base && up != last);
        f.stencil_slots = 0;
        f.sint_slots = 1u << slot;
        uint64_t s = prog_content_key(1, 2, &v, &f);
        last = get_program(&np, &v, &f);
        assert(s != base && s != u && last != up);
        f.sint_slots = 0;
    }
    uint8_t blend[8] = {0, 2, 0x12, 2, 0x12};
    assert(!uses_dual_source(0, blend, 0) && !uses_dual_source(1, blend, 2));
    last = get_program(&np, &v, &f);
    f.dual_source = uses_dual_source(1, blend, 0);
    assert(f.dual_source && base != prog_content_key(1, 2, &v, &f));
    assert(last != get_program(&np, &v, &f));
    blend[2] = blend[4] = 6;
    assert(!uses_dual_source(1, blend, 0));
    assert(prof_prog_memo == 1);
    puts("Vulkan prepared and consecutive shader variants passed");
}
'''

with tempfile.TemporaryDirectory() as folder:
    src = Path(folder) / 'programs.c'
    exe = Path(folder) / ('programs.exe' if os.name == 'nt' else 'programs')
    src.write_text(harness, encoding='utf-8')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) + [
        '-std=c11', '-O2', '-I', str(root / 'runtime/nvn'), str(src), '-o', str(exe)
    ], check=True)
    subprocess.run([str(exe)], check=True, timeout=10)

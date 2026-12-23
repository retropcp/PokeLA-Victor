"""Pokémon Legends: Arceus's builds (tools/gen.py), apart from Z-A's (tools/za_patches.py) and Link's Awakening's
(tools/patches.py)."""
import struct

PLA_BUILDS = {'aee8f150dda1b5a8': '1.1.1'}  # main's build ID (first 16 hex digits) -> version (update v262144)


def _pla_60fps(gen, a):
    # 0x7002aa2780: cbz w8, 0x7002aa27ac (checks vsync/throttle flag)
    # At 60fps, we bypass the 30fps throttle branch by jumping directly to 0x7002aa27ac
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x34000168, hex(w)  # cbz w8, +0x2c
    target = a + 0x2c
    return ('{ extern _Bool rt_pla_is_60fps(void); '
            f'if (rt_pla_is_60fps() || (c->x[8] & 0xffffffff) == 0) {{ goto L_{target:x}; }} }}'
            f'  /* {a:#x}: 60fps unlocked pacing for PLA 1.1.1 */')


def _pla_frame_dt_init(gen, a):
    # 0x700277bde0: movk w9, #0x1fc, lsl #16 (completes w9 = 0x01fca056 = 33,333,334 ns = 1/30 s)
    # Initializes all 4 frame-clock slots ([x0+128], [x0+144], [x0+160], [x0+176]).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x72a03f89, hex(w)
    return ('{ extern uint64_t rt_pla_frame_dt_ns(uint32_t slot, uint64_t default_ns); '
            'c->x[9] = rt_pla_frame_dt_ns(0, 0x01fca056ull); }'
            f'  /* {a:#x}: PLA frame clock init delta-time (ns) */')


def _pla_frame_dt_step(gen, a):
    # 0x7002783050: ldr x2, [x8, w2, sxtw #3] (loads frame duration in ns from table at 0x700397e8d0)
    # Called every frame in f_70027812dc for slots w1 = 0..3 with w2 = 1 (0x01fca056 = 33,333,334 ns).
    # Returning true wall-clock / 60fps delta-time in ns keeps game speed at 1.0x at 60 FPS and below 60 FPS!
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xf862d902, hex(w)
    return ('{ extern uint64_t rt_pla_frame_dt_ns(uint32_t slot, uint64_t default_ns); '
            'uint64_t ea = c->x[8] + ((int64_t)(int32_t)c->x[2] << 3); '
            'c->x[2] = rt_pla_frame_dt_ns((uint32_t)c->x[1], LD64(ea)); }'
            f'  /* {a:#x}: PLA dynamic frame delta-time (ns) */')


def _pla_dynres_budget(gen, a):
    # 0x7000cc3658: movk x9, #0x4040, lsl #48 (completes double 33.333333333333336 ms = 0x4040aaaab042528b)
    # At 60 FPS, the frame budget for dynamic resolution is 16.666666666666668 ms (0x4030aaaab042528b).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xf2e80809, hex(w)
    return ('{ extern _Bool rt_pla_is_60fps(void); '
            'c->x[9] = (c->x[9] & 0xffffffffffffull) | ((rt_pla_is_60fps() ? 0x4030ull : 0x4040ull) << 48); }'
            f'  /* {a:#x}: PLA dynamic resolution frame budget (16.67ms at 60fps, 33.33ms at 30fps) */')


def _pla_crash_guard_null_check(gen, a):
    # 0x7002a8d750: ldr x8, [x21, #0x30]
    # In Jubilife Village / telemetry callbacks, x21 can be NULL (0x0). Guard against c0000005 accessing 0x30.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xf9401aa8, hex(w)  # ldr x8, [x21, #0x30]
    return ('c->x[8] = c->x[21] ? LD64(c->x[21] + 0x30) : 0;'
            f'  /* {a:#x}: null guard for ldr x8, [x21, #0x30] */')


def _pla_crash_guard_store1(gen, a):
    # 0x7002a8d734: stp x21, x22, [x20]
    # Guard against null x20 pointer
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xa9005a95, hex(w)  # stp x21, x22, [x20]
    return ('if (c->x[20]) { ST64(c->x[20], c->x[21]); ST64(c->x[20] + 8, c->x[22]); }'
            f'  /* {a:#x}: null guard for stp x21, x22, [x20] */')


def _pla_crash_guard_store2(gen, a):
    # 0x7002a8d754: stp x8, x19, [x20, #0x10]
    # Guard against null x20 pointer
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xa9014e88, hex(w)  # stp x8, x19, [x20, #0x10]
    return ('if (c->x[20]) { ST64(c->x[20] + 0x10, c->x[8]); ST64(c->x[20] + 0x18, c->x[19]); }'
            f'  /* {a:#x}: null guard for stp x8, x19, [x20, #0x10] */')


def _pla_proj_aspect(gen, a):
    # 0x7002994e2c: ldr s8, [x19, #0x240] in the camera projection builder f_7002994d60, perspective branch: x19 the
    # camera, [+0x23c] fovy, [+0x240] aspect (the game stores 16/9 there: six mov/movk 0x3fe38e39 sites), [+0x234] near,
    # [+0x238] far; then P00 = cot(fovy / 2) / aspect, P11 = cot(fovy / 2) -> the matrix at [+0x2b0]. The three before
    # leave s0 = fovy / 2 (the tanf argument). Through rt_pla_proj_aspect (runtime/hle/widescreen.c) a 16:9 camera
    # takes the window's shape (Hor+ wider, Vert+ taller): every perspective camera's matrix is built here, so one
    # site covers the field, battles and cutscenes alike; orthographic cameras (2D) take the other branch.
    want = {a - 12: 0xbd423e60,  # ldr s0, [x19, #0x23c]
            a - 8: 0x1e2c1001,   # fmov s1, #0.5
            a - 4: 0x1e210800,   # fmul s0, s0, s1
            a: 0xbd424268}       # ldr s8, [x19, #0x240]
    for at, word in want.items():
        w = struct.unpack_from('<I', gen.nso.image, at - gen.base)[0]
        assert w == word, (hex(at), hex(w))
    return ('{ extern float rt_pla_proj_aspect(float, float *); float a_, h_; '
            'memcpy(&a_, (const void *)(uintptr_t)(c->x[19] + 0x240), 4); memcpy(&h_, &c->v[0], 4); '
            'a_ = rt_pla_proj_aspect(a_, &h_); '
            'c->v[8] = 0; memcpy(&c->v[8], &a_, 4); c->v[0] = 0; memcpy(&c->v[0], &h_, 4); }'
            f'  /* {a:#x}: ldr s8, [x19, #0x240] (camera aspect; s0 = fovy / 2) */')


def _pla_const_dt_sec(gen, a):
    """Replace hardcoded ±1/30.0f (0x3d088889 / 0xbd088889) fixed-step loads with dynamic frame delta-time."""
    w_prev = struct.unpack_from('<I', gen.nso.image, a - 4 - gen.base)[0]
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    reg = w & 0x1f
    assert (w_prev & 0xffffffe0) == 0x52911120, (hex(a - 4), hex(w_prev))       # mov wR, #0x8889
    assert (w & 0xffffffe0) in (0x72a7a100, 0x72b7a100), (hex(a), hex(w))        # movk wR, #0x3d08 / #0xbd08, lsl #16
    assert (w_prev & 0x1f) == reg, (hex(a), hex(w_prev), hex(w))
    neg_xor = ' ^ 0x80000000u' if (w & 0xffffffe0) == 0x72b7a100 else ''
    return (f'{{ extern uint32_t rt_pla_dt_bits(void); '
            f'c->x[{reg}] = (uint64_t)(rt_pla_dt_bits(){neg_xor}); }}'
            f'  /* {a:#x}: movk w{reg}, #{0xbd08 if neg_xor else 0x3d08:#x}, lsl #16 -> dynamic dt */')


def _pla_phase_step(gen, a):
    """Preserve the two rates of the +0x328 phase accumulator relative to a 30 Hz frame."""
    # 1/120 and 1/60 per original frame are dt/4 and dt/2. Scale the float
    # exponent directly, since the frame clock always supplies normal positive floats.
    shift = {0x7001d48930: 2, 0x7001d4983c: 1}[a]
    lo, hi = struct.unpack_from('<II', gen.nso.image, a - 4 - gen.base)
    assert lo == 0x52911128 and hi == (0x72a78108 if shift == 2 else 0x72a79108), hex(a)
    return (f'{{ extern uint32_t rt_pla_dt_bits(void); '
            f'c->x[8] = rt_pla_dt_bits() - ({shift}u << 23); }}'
            f'  /* {a:#x}: phase += dt / {1 << shift} */')


def _pla_vfx_dt_fcvt(gen, a):
    """Convert gfl::vfx::System::Update d0 (dt_ns / 16666666.0) to float s1 without integer truncation."""
    w_prev = struct.unpack_from('<I', gen.nso.image, a - 4 - gen.base)[0]
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w_prev == 0x1e611800, hex(w_prev)  # fdiv d0, d0, d1
    assert w == 0x1e780008, hex(w)            # fcvtzs w8, d0
    return ('{ double d_; memcpy(&d_, &c->v[0], 8); float f_ = (float)d_; '
            'c->v[1] = 0; memcpy(&c->v[1], &f_, 4); }'
            f'  /* {a:#x}: gfl::vfx::System::Update continuous dt_ns / 16.67ms in s1 */')


def _pla_vfx_skip_scvtf(gen, a):
    """Skip scvtf s1, w8 in gfl::vfx::System::Update since _pla_vfx_dt_fcvt already populated s1."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x1e220101, hex(w)  # scvtf s1, w8
    return f'(void)0;  /* {a:#x}: scvtf s1, w8 skipped (fractional dt already in s1) */'


def _pla_inv_dt_reg(gen, a):
    """Replace hardcoded ~30.0f (0x41efffff) inverse-dt velocity recovery with 1/dt at 60 FPS."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    reg = w & 0x1f
    assert (w & 0xffffffe0) == 0x12b7c200, (hex(a), hex(w))  # mov wR, #0x41efffff
    return (f'{{ extern uint32_t rt_pla_inv_dt_bits(void); c->x[{reg}] = rt_pla_inv_dt_bits(); }}'
            f'  /* {a:#x}: mov w{reg}, #0x41efffff -> 1/dt (29.999998f at 30fps) */')


def _pla_inv_dt_freg(gen, a):
    """Replace hardcoded fmov sN, #30.0f step divisors with 1/dt at 60 FPS."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    reg = w & 0x1f
    assert (w & 0xffffffe0) == 0x1e27d000, (hex(a), hex(w))  # fmov sR, #30.0
    return (f'{{ extern uint32_t rt_pla_inv_dt30_bits(void); c->v[{reg}] = rt_pla_inv_dt30_bits(); }}'
            f'  /* {a:#x}: fmov s{reg}, #30.0 -> 1/dt (30.0f at 30fps) */')


def _pla_bt_tick_step(gen, a):
    """Convert AI/behavior-tree per-entity +1 frame step ([x0+0x88]) into 30Hz delta-time ticks."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x11000508, hex(w)  # add w8, w8, #1
    return ('{ extern uint32_t rt_pla_bt_tick_inc(uint64_t, uint32_t, float); '
            'float dt_; memcpy(&dt_, &c->v[8], 4); '
            'c->x[8] = rt_pla_bt_tick_inc(c->x[0], (uint32_t)c->x[8], dt_); }'
            f'  /* {a:#x}: AI/BT integer tick step -> 30Hz delta-time accumulator */')


def _pla_bt_seq_step(gen, a):
    """Scale BattleSequence (.wbin) frame cursor advance (fadd s1, s1, s2) by dt while hitting integer keyframes."""
    w_prev = struct.unpack_from('<I', gen.nso.image, a - 4 - gen.base)[0]
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w_prev == 0xbd40f262, hex(w_prev)  # ldr s2, [x19, #0xf0]
    assert w == 0x1e222821, hex(w)            # fadd s1, s1, s2
    return ('{ extern float rt_pla_bt_seq_next(uint64_t, float, float); '
            'float cur_, rate_, nxt_; memcpy(&cur_, &c->v[1], 4); memcpy(&rate_, &c->v[2], 4); '
            'nxt_ = rt_pla_bt_seq_next(c->x[19], cur_, rate_); '
            'c->v[1] = 0; memcpy(&c->v[1], &nxt_, 4); }'
            f'  /* {a:#x}: BattleSequence frame step -> dt-scaled keyframe-preserving cursor */')


def _pla_msg_typewriter_pace(gen, a):
    """Pace FieldMessageWindow ([x0+0x9c]) typewriter character countdown to 30Hz via delta-time."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    w_prev = struct.unpack_from('<I', gen.nso.image, a - 4 - gen.base)[0]
    assert w == 0xb9409c08, hex(w)       # ldr w8, [x0, #0x9c]
    assert w_prev == 0x540000e1, hex(w_prev)  # b.ne #0x70024853c4
    target = a + 0x18  # 0x70024853c4
    return ('{ extern uint32_t rt_pla_step30_key(uint64_t); '
            f'if (rt_pla_step30_key(c->x[0]) == 0) {{ goto L_{target:x}; }} '
            'c->x[8] = (uint32_t)LD32(c->x[0] + 0x9c); }'
            f'  /* {a:#x}: FieldMessageWindow typewriter countdown paced to 30Hz (per-window) */')


# Hardcoded 1/30.0f (0x3d088889) fixed-step sites converted to dynamic dt in PLA 1.1.1:
# - Physics / AI: 0x7002af25f8 (hknpWorld), 0x7002795234 (hkaiWorld::stepWorld)
# - Character controller / movement / mounts: 0x7001983764 (dt helper), 0x7001982934..0x700257ce3c
# - Time-of-day, weather, water/sky shader, credits timers: 0x7001d5d688, 0x7001b48a4c..93f8, 0x70029faf90, 0x70013b33a0
_PLA_FIXED_DT_SITES = (
    0x7000afbbc8,  # Vertical velocity change from 0x7001984fc8
    0x70013b33a0,  # Credits / Staffroll scroll timer ([x19, #0x48c])
    0x700167ff10,  # Elapsed timer ([x19, #0x190])
    0x70016832c4,  # Elapsed timer ([x20, #0x1a0])
    0x70016832e8,  # 6.0s timer ([x20, #0x198])
    0x70016836d4,  # Elapsed timer ([x19, #0x19c])
    0x70017177b8,  # Entity/Pokemon rotation slerp angular step
    0x7001728058,  # Entity/Pokemon rotation slerp angular step
    0x700191d2bc,  # Battle effect/action duration / (1/30f) -> frame count
    0x7001982934,  # Character controller / Pokeball sweep displacement
    0x7001983764,  # Fixed-dt getter (used by gravity/displacement/velocity at 0x700252.., 0x70025a..)
    0x7001984a74,  # Gravity scaled by [x19, #0xbe8], Y component
    0x700198da90,  # Vertical motion step
    0x700198e024,  # Character angular/position integration
    0x700198ec70,  # Character rotation delta integration
    0x7001a0b3b0,  # Scaled countdown [x19, #0x750]
    0x7001a0baf4,  # Character speed clamp integration
    0x7001a0bee8,  # Character velocity/displacement integration
    0x7001a0da24,  # Character angular step integration
    0x7001a0eea4,  # Character rotation step integration
    0x7001a0f308,  # Character motion step arg
    0x7001a0f49c,  # Character motion step arg (w22)
    0x7001a0f560,  # Character motion scaled step arg
    0x7001a158cc,  # Gravity scaled by [x19, #0xbe8], Y component
    0x7001a17b14,  # Character position += velocity * dt
    0x7001a17f40,  # Character deceleration integration
    0x7001a19108,  # Character blend/IK step
    0x7001a196c8,  # Character blend/IK step
    0x7001aab5a8,  # Countdown [x19, #0x50]
    0x7001aab5d8,  # Countdown [x19, #0x54]
    0x7001b47f60,  # Weather wetness fade-out [0] -= WeatherScale * dt (-1/30f)
    0x7001b47f98,  # Weather dirt fade-out [x19, #0x250] -= WeatherScale * dt (-1/30f)
    0x7001b47fd0,  # Weather snow fade-out [x19, #0x254] -= WeatherScale * dt (-1/30f)
    0x7001b48a4c,  # Weather timer [x19, #0x254] += WeatherScale * dt
    0x7001b48a98,  # Weather timer [x19, #0x24c] += WeatherScale * dt
    0x7001b49008,  # Weather timer [x19, #0x24c] += WeatherScale * dt
    0x7001b493f8,  # Weather timer [x19, #0x250] += WeatherScale * dt
    0x7001d1b7d0,  # Entity displacement integration ([x0, #0xd0] += v * dt)
    0x7001d5d688,  # In-game Time-of-Day clock step (calls 0x70024ac8c4)
    0x700257ac34,  # Player/mount motion step
    0x700257c9f8,  # Player/mount speed integration
    0x700257ce3c,  # Player/mount displacement integration
    0x70025ac3dc,  # Vertical velocity [x20, #0xcf0] before damping
    0x7002795234,  # Havok AI navigation (hkaiWorld::stepWorld fixed 1/30f override)
    0x70029faf90,  # WaterCurrentTime / Sky shader time accumulator
    0x7002af25f8,  # Havok physics (hknpWorld fixed 1/30f override)
)


def _pla_throwable_q2_dt_scale(gen, a):
    """Scale ThrowableObj sub-step time_scale (q2 lane 0 from [sp]) by dt*30 for proper arc/drag/range."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x3dc003e2, hex(w)  # ldr q2, [sp]
    return ('{ extern float rt_pla_dt30_scale(void); '
            'uint64_t lo_ = LD64(c->sp), hi_ = LD64(c->sp + 8); '
            'float s_; uint32_t sb_; memcpy(&s_, &lo_, 4); '
            's_ *= rt_pla_dt30_scale(); memcpy(&sb_, &s_, 4); '
            'lo_ = (lo_ & ~0xffffffffull) | sb_; '
            'c->v[2] = ((__uint128_t)hi_ << 64) | lo_; }'
            f'  /* {a:#x}: ThrowableObj time_scale q2[0] *= dt*30 */')


def _pla_wobble_s_dt_scale(gen, a):
    """Scale pre-divided (/30.0f) Pokeball catch wobble/state step scalar load by dt*30."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w in (0xbd443a63, 0xbd43ba60), hex(w)  # ldr s3, [x19, #0x438] / ldr s0, [x19, #0x3b8]
    rd = w & 0x1f
    rn = (w >> 5) & 0x1f
    imm = ((w >> 10) & 0xfff) * 4
    return ('{ extern float rt_pla_dt30_scale(void); '
            f'uint32_t raw_ = LD32(c->x[{rn}] + 0x{imm:x}); '
            'float v_; memcpy(&v_, &raw_, 4); v_ *= rt_pla_dt30_scale(); '
            f'c->v[{rd}] = 0; memcpy(&c->v[{rd}], &v_, 4); }}'
            f'  /* {a:#x}: Pokeball catch wobble pre-divided step *= dt*30 */')


def _pla_subs_w8_1_30hz(gen, a):
    """Pace integer countdown (subs w8, w8, #1) to 30Hz via per-object delta-time accumulator."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x71000508, hex(w)  # subs w8, w8, #1
    key_expr = 'c->x[19] ^ 0x450ull' if a == 0x70018e0604 else 'c->x[0]'
    return ('{ extern uint32_t rt_pla_30hz_step_for(uint64_t, uint32_t, int); '
            f'uint32_t step_ = rt_pla_30hz_step_for({key_expr}, (uint32_t)c->x[8], 0); '
            'c->x[8] = subs32(c, (uint32_t)c->x[8], step_); }'
            f'  /* {a:#x}: integer countdown subs w8,#1 paced to 30Hz */')


def _pla_add_w8_1_30hz(gen, a):
    """Pace Throwable item (Scatter Bang / Smoke Bomb / Pokeshi Doll) frame counter to 30Hz."""
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x11000508, hex(w)  # add w8, w8, #1
    return ('{ extern uint32_t rt_pla_30hz_step_for(uint64_t, uint32_t, int); '
            'uint32_t step_ = rt_pla_30hz_step_for(c->x[19] ^ 0x274ull, (uint32_t)c->x[8], 1); '
            'c->x[8] = (uint32_t)((uint32_t)c->x[8] + step_); }'
            f'  /* {a:#x}: throwable state counter add w8,#1 paced to 30Hz */')


def pla_patches(build):
    if build.lower() == 'aee8f150dda1b5a8':
        p = {
            0x7002aa2780: _pla_60fps,
            0x700277bde0: _pla_frame_dt_init,
            0x7002783050: _pla_frame_dt_step,
            0x7000cc3658: _pla_dynres_budget,
            0x7002a8d734: _pla_crash_guard_store1,
            0x7002a8d750: _pla_crash_guard_null_check,
            0x7002a8d754: _pla_crash_guard_store2,
            0x7002994e2c: _pla_proj_aspect,
            0x7001051868: _pla_bt_tick_step,
            0x70009dc3e4: _pla_bt_seq_step,
            0x70024853ac: _pla_msg_typewriter_pace,
            0x7001a71bd8: _pla_throwable_q2_dt_scale,
            0x70018e0238: _pla_wobble_s_dt_scale,
            0x70018e04f4: _pla_wobble_s_dt_scale,
            0x7001cb9b80: _pla_subs_w8_1_30hz,
            0x7001cb9bbc: _pla_subs_w8_1_30hz,
            0x70018e0604: _pla_subs_w8_1_30hz,
            0x7001a6993c: _pla_add_w8_1_30hz,
            0x7000af0c94: _pla_inv_dt_reg,
            0x7001982960: _pla_inv_dt_reg,
            0x7001a71a6c: _pla_inv_dt_freg,
            0x7001a71abc: _pla_inv_dt_freg,
            0x7001e1f194: _pla_inv_dt_freg,
            0x7001e1f3a0: _pla_inv_dt_freg,
            0x7001e21dd8: _pla_inv_dt_freg,
            0x700254a8f0: _pla_inv_dt_freg,
            0x70025543dc: _pla_inv_dt_freg,
            0x7001d48930: _pla_phase_step,
            0x7001d4983c: _pla_phase_step,
            0x7002b90040: _pla_vfx_dt_fcvt,
            0x7002b90048: _pla_vfx_skip_scvtf,
        }
        for a in _PLA_FIXED_DT_SITES:
            p[a] = _pla_const_dt_sec
        return p
    return {}

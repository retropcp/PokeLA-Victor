# Sharing fixes between the Arceus and Violet ports

These notes summarize the upstream work by fabioschmidt01. Check each game's memory layout and timing before transferring a fix.

## Thread storage

The Violet port addressed a crash in the allocator by reserving 4 KiB of thread-local storage per thread in `thread_new` in `runtime/kernel.c`. The read-only thread pointer uses the base of this block. The writable pointer uses an offset of 0x200 and is also stored at offset 0x1f0. The original notes specify a 4 MiB total allocation in `runtime/rt.h`.

## Arceus changes to review for other ports

- Check the saved build state in `runtime/build_cache.cpp` and `runtime/gamelib.c` before recompiling unchanged game code.
- Review how `runtime/dispatch.c` recycles the 256 saved jump contexts and how `tools/gen.py` handles `__setjmp` for Lua scripts.
- Check 64-bit atomic operations in `emit_atom` in `runtime/nvn/maxwell/translate.c` when compute shader translation fails.
- Compare elapsed time handling in `runtime/hle/framepace.c` and presentation intervals in `runtime/nvn/objects.c` when testing 60 FPS.
- Review the worker count in `runtime/nvn/vulkan/textures.c` and memory budgeting in `runtime/nvn/vulkan/device.c` for discrete GPUs.

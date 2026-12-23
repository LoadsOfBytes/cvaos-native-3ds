# Performance Optimizations

Substantial low-level work went into running the game at full speed (and
running real-time 2x pixel-art filters at 60 fps on New 3DS) within the 3DS
ARM11 / PICA200 hardware budget:

- **PICA200 GPU scene renderer (`platform/3ds/gpu*.c`, `gpu.v.pica`):**
  - Renders GBA backgrounds, sprites, windows, and color effects natively on
    the GPU using texture atlases (including padded atlas slots for affine
    sprites to avoid draw-call splits) and dual atlas halves so opening the
    pause menu does not evict gameplay tiles.
  - Uses PICA200 fragment lighting LUTs for hardware BG palette lookup, turning
    palette animations into 3×256 LUT uploads instead of CPU tile reconversion
    (with an automatic start-up calibration probe and RGBA5551 fallback).
  - Adaptive multi-pass GBA composition: single-pass rendering where no alpha
    blending applies, a 3-pass fast path for single-target blending (e.g. fog),
    and full two-layer passes only on affected scanline regions.
  - Empty-tile geometry culling via cached row bitmasks, dark-frame lookahead
    tile conversion during room loads, and triple-buffered VRAM LCD
    framebuffers with partial-area screen updates.
- **Multi-core pixel-art enlargers (`gpu_filter.c`, `gpu_shift.c`, `gpu_bands.c`, `*_arm.S`):**
  - Runs `SCALE2X`, `XBR`, and `MMPX` across New 3DS cores 0 and 2 using a
    dynamic work-stealing row scheduler, writing directly into 512×512
    Morton-tiled RGB565 textures.
  - **2-band GPU/CPU pipelining:** splits scene rendering into two bands so the
    CPU upscales the top band while the GPU renders the bottom band, overlapped
    with early panel and top-band screen presentation.
  - **GPU change mask & camera-step reuse:** a 6-stage TEV combiner computes a
    2-channel diff mask on the GPU (static diff + camera-shifted diff). Unchanged
    4×4 blocks are skipped; scrolling frames copy shifted 8×8 output tiles via
    `LDRD`/`STRD` (with speculative pre-copying while waiting for band 0)
    instead of re-enlarging them.
  - **Hand-written ARMv6 assembly:** `scale2x_arm.S`, `xbr_arm.S` (using ARMv6
    `USAD8`/`USADA8` SIMD, vertical L1-sized stripping, and flat-run fast
    paths), and `mmpx_arm.S` (hot/cold code splitting, bitmask rule pruning,
    lazy luma).
- **ARM11 CPU, memory & engine optimizations:**
  - Hand-scheduled ARMv6 4bpp tile decoders (`tiles_arm.S`) and prefetched
    32-byte `LDM`/`STM` `memcpy`/`memmove`/`memset` (`memfast.c`) replacing
    newlib's word/byte loops for Old 3DS (no L2 cache), plus fast `DMA`,
    `CpuSet`, and `LZ77` paths in `platform/common/`.
  - Hardware exception trapping (`fault.c`) for rare GBA memory mirrors and
    open-bus reads so normal game code runs with zero software bounds checks.
  - Incremental dirty-VRAM tracking with prefetching, 64-bit stable tile
    fingerprinting across reloads, and single-line fast paths in
    `scene_capture.c`.
  - O(1) silent-channel fast-forwarding in the C `m4a` mixer (`m4a_engine.c`)
    and LCD-locked `ndsp` audio (`sound.c`).
  - Direct kernel-SVC data-cache cleaning (`gpu_cores.c`) with whole-cache
    thresholding to avoid GSP IPC overhead, and background SD writes (`storage.c`, `log.c`).

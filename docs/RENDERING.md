# V20 rendering on Apple Silicon

[Setup](../README.md) · [Test results](RESULTS.md) · [简体中文](zh-CN/RENDERING.md)

V20 targets 24 FPS at native 1920 × 1080 on the M5 Pro. That leaves about 41.67 ms per frame. With thousands of draws in a busy scene, the CPU can end up copying the same shader parameters into unified memory many times. V20 reuses those copies and combines GPU work where the bridge can verify that the results are independent.

## Five changes since V19

1. **Reuse shader parameters within a command buffer.** A [64-entry table](../bridge-src/tools/metal/bridge/native-uniforms.h) stores offsets and lengths for read-only vertex and fragment parameters of 16–256 bytes. The CPU compares every byte before reusing a block. Resource bindings still update separately. Fewer than eight hits in 32 lookups cause the bridge to skip the next 512 lookups. Each command buffer starts with an empty table.
2. **Read depth and stencil in one dispatch.** When two consecutive operations read the full depth and stencil planes of the same texture, the [bridge](../bridge-src/tools/metal/bridge/native-depth.h) checks the formats, dimensions, views and destination allocations. It keeps both outer barriers. If the two outputs could overlap, the operations run separately.
3. **Shrink indirect compute descriptors.** The CPU checks every job in a batch for alignment, bounds and a single record per job. The [Metal 4 submission code](../bridge-src/tools/metal/bridge/mtl4-cmd-submit.h) can then use 16 bytes per descriptor in more batches, down from 48. The GPU runs the same jobs with the same threadgroups and atomic budget checks.
4. **Share a compressed index block header.** Each thread in the [ray tracing index kernel](../bridge-src/tools/macos/metal-bridge.sh) decodes two adjacent triangles. When they belong to the same block, the thread reads the header once. It loads 16-bit indices and retains the checks for out-of-range indices and invalid geometry.
5. **Skip redundant pixel tests.** The [final pass](../bridge-src/tools/metal/bridge/native-aa.h) checks distance from the image border and local contrast before sampling more neighbors. This avoids work on flat areas and at the edges of the frame while preserving V19's treatment of shadows and highlights on car bodywork.

The [complete patch against WinMac 1.3-6](../patches/render.patch) includes earlier work as well. It changes seven existing files and adds fifteen headers. The [source tree](../bridge-src/) contains the code for both bridge libraries.

## From game commands to the display

The native Mac launcher passes the [Series X preset](../app/profile.json) to the WinMac build supplied with Silvex. The Objective-C bridge translates graphics commands into Metal operations. Its Metal Shading Language kernels handle geometry, compute jobs and image processing. The native precompiler loads the arm64 `.dylib`, and Wine loads the x86_64 `.so`.

| Stage | How the renderer handles it |
| --- | --- |
| CPU scheduling and Metal 4 | The CPU checks command ranges, groups compatible draws and dispatches, and reuses buffer addresses and scratch space. The GPU reads dynamic arguments at execution time. Matching jobs can share a command encoder. |
| Hardware ray tracing | The GPU decodes indices and expands vertex positions for Metal acceleration structures. The preset keeps the game's ray queries enabled and allows the bridge to refit the top-level structure when instances change little. |
| Water and reflections | The preset adjusts water, fog and reflection settings. Barriers ensure that water tile lists and transmission data are ready before the reflection pass reads them. The exposure barrier stays in place. |
| MetalFX and post-processing | Both input and output are 1920 × 1080. Temporal anti-aliasing gives less weight to previous frames near moving edges and glints. Custom shaders adjust day and night color, sky detail, sharpness and thin lines. The preset requests 8× anisotropic filtering and disables frame generation. |
| Frame pacing | Setting both `WINMAC_FRAME_RATE` and `WINMAC_FRAME_HZ` to 24 keeps the game clock and presentation limiter in step across scene changes. The bridge synchronizes presentation with the display, measures frame intervals and [checks for missing presentation timestamps](../bridge-src/tools/metal/bridge/display-guard.h). |

V13 moved index range calculations to the CPU and selected threadgroup widths per pipeline. V15 batched index decoding for ray tracing. V17 branched from V15, leaving out V16's experimental batching of compressed indices. V18 added direct depth writes and tiled vertex processing. V19 improved short batches of indirect draws and added the compact, transparent performance overlay.

## What stays on your Mac

The launcher reads from the game directory you select. It leaves the executable, original DLLs, maps, models, textures, audio and story files in place. The project had no access to the game's engine source. WinMac adapts the running process, and the preset changes graphics settings at launch.

On first launch, [the app](../app/Warmup.swift) translates shaders from your copy of the game and builds the Metal pipelines it can resolve. A cold start can otherwise miss draws while those pipelines compile. V20 keeps its saves, settings, caches and logs separate from your regular Silvex session. Both use the installed Wine environment and WinMac helpers.

The repository and release exclude the game, game shaders and their translations, saves, caches, logs and machine-specific settings.

# Metal bridge

Start with [metal-bridge.sh](tools/macos/metal-bridge.sh). WinMac stores the main Objective-C translation unit between the `OBJC` delimiters in that file. [rebuild.py](../build/rebuild.py) extracts it and compiles it with [dualsense.m](tools/metal/bridge/dualsense.m). The same source builds the native arm64 library and the x86_64 Wine library.

| To follow… | Start here |
| --- | --- |
| Command encoding and submission | [mtl4-cmd-submit.h](tools/metal/bridge/mtl4-cmd-submit.h) |
| CPU batch checks and uniform reuse | [native-batch.h](tools/metal/bridge/native-batch.h) · [native-uniforms.h](tools/metal/bridge/native-uniforms.h) |
| Threadgroup sizing for ray tracing | [native-as-grid.h](tools/metal/bridge/native-as-grid.h) |
| Ray tracing geometry | [native-rt.h](tools/metal/bridge/native-rt.h) · [native-decode.h](tools/metal/bridge/native-decode.h) |
| Combined depth and stencil reads | [native-depth.h](tools/metal/bridge/native-depth.h) |
| Temporal history and the final image | [mfx-calm.h](tools/metal/bridge/mfx-calm.h) · [native-aa.h](tools/metal/bridge/native-aa.h) |
| Presentation timing | [frame-pace.h](tools/metal/bridge/frame-pace.h) · [display-guard.h](tools/metal/bridge/display-guard.h) |

[Rendering notes](../docs/RENDERING.md) · [V23 patch](../patches/) · [Build both targets](../docs/BUILD.md)

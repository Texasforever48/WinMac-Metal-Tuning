**[Download WinMac V24 for Mac](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip)** · [English setup](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/v24/README.md) · [中文安装说明](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/v24/README.zh-CN.md)

V24 targets **native 1080p at 24 FPS** with frame generation off. Performance varies by device and scene.

- The launcher checks GPU capabilities and memory before selecting lighting, MetalFX and queue settings. M1 and M2 use Metal 3 and estimated lighting.
- On eligible Apple10 GPUs, the bridge groups partially filled geometry tiles and batches short draw calls.
- V24 imports a private copy of your local runtime and keeps its own caches and saves. Earlier saves stay in place.

Use an Apple silicon Mac with macOS 26.4+ and about 8 GB free. Complete Setup in [Silvex 1.2.3 (build 9)](https://github.com/zidhuship/silvex/releases/tag/v1.2.3) with WinMac 1.3-6, Rosetta and Apple’s Game Porting Toolkit. Quit Silvex, move the unzipped app to Applications, open it and select your own `Game` folder or its parent.

Ad hoc signed, without Apple notarization. No game, full runtime or Apple components included. [Source (ZIP)](https://github.com/Texasforever48/WinMac-Metal-Tuning/archive/refs/tags/v24.zip)

SHA-256 for `WinMac-V24-macOS-arm64.zip`
`f139da35d83ee4536a8ff89d26a78235612c90fc78f108959430191db82a4d65`

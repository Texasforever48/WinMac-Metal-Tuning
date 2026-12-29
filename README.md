<p align="center"><img src="docs/assets/winmac-v24.png" width="96" height="96" alt=""></p>
<h1 align="center">WinMac V24</h1>
<p align="center">An independent Metal bridge and Mac launcher for Apple silicon</p>
<p align="center"><strong>English</strong> · <a href="README.zh-CN.md">简体中文</a></p>
<p align="center"><strong><a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip">Download V24 for Mac (ZIP)</a></strong> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v24">Release notes</a> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v23">V23</a> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20">V20</a></p>

V24 targets **native 1920 × 1080 at 24 FPS** with frame generation off. It checks the GPU and memory at launch, then chooses lighting, MetalFX and command queue settings. On eligible Apple10 GPUs, the bridge groups partially filled geometry tiles and batches short draw calls. Actual frame rates vary by device and scene.

## Install

Use an Apple silicon Mac with **macOS 26.4 or later**. Allow about **8 GB** of free space for setup. Supply your own legally obtained game files.

1. Complete Setup in [Silvex 1.2.3 (build 9)](https://github.com/zidhuship/silvex/releases/tag/v1.2.3) with **WinMac 1.3-6**, Rosetta and Apple’s Game Porting Toolkit. Quit Silvex and any running WinMac games.
2. Unzip the download and drag **WinMac V24.app** to Applications. Open it and confirm the import. V24 creates its own local copy of the runtime. Keep the original installation for repairs.
3. Select your `Game` folder or its parent. The first run prepares shaders and pipelines. Uncheck **Play when ready** to stop after setup.

M1 and M2 use Metal 3 and estimated lighting. Shadows and reflections can differ from the hardware ray tracing path. M3 and newer Macs use ray tracing and Metal 4 when supported. See [GPU selection](app/Hardware.swift).

## Returning to V24

Open the app again to play. Hold **Option** to change folders, **Shift** to prepare caches again, or **Control** to reimport the engine. V24 stores saves in `~/Library/Application Support/WinMac-V24/session/Saves/`. It does not import earlier saves.

The ZIP contains the launcher, two Metal libraries, source and notices. It excludes the game, Silvex, the full engine and Apple components. The app is ad hoc signed and has no Apple notarization. Keep system protections enabled. [Apple’s guidance](https://support.apple.com/guide/mac-help/mh40616/mac)

[Build from source](docs/BUILD.md) · [Runtime and caches](app/README.md) · [Rendering patch](patches/) · [Report a problem](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues/new/choose)

Based on [WinMac](https://github.com/sahib453/WinMac). Unaffiliated with the game developer or publisher. [GPL-3.0-or-later](LICENSE) · [Changes](notices/CHANGES.md) · [WinMac](notices/NOTICE) · [Silvex](notices/NOTICE-Silvex)

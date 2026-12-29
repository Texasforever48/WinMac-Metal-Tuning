# WinMac V24

[Download the Mac app](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip) · [中文](README.zh-CN.md) · [Older builds](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases)

This is the build I keep coming back to. The preset targets 24 FPS at native 1080p with frame generation off.

I changed how WinMac batches small draws on M5. The launcher also checks your GPU before it turns on ray tracing or Metal 4. On M1 and M2 it uses Metal 3 and estimated lighting, so shadows and reflections will look different.

## First run

You'll need an Apple silicon Mac on macOS 26.4 or later, about 8 GB free and your own game files.

1. Run Setup in [Silvex 1.2.3 (build 9)](https://github.com/zidhuship/silvex/releases/tag/v1.2.3) for WinMac 1.3-6, Rosetta and Apple's Game Porting Toolkit. If you've already done that, just quit Silvex.
2. Unzip the app, move it to Applications and open it. Let V24 copy the runtime from your installation.
3. Pick `Game` or the folder that contains it. The first launch takes longer while V24 prepares shaders and pipelines.

**Coming from V23?** V24 starts with an empty save folder. Your old saves stay where they are. New saves go in `~/Library/Application Support/WinMac-V24/session/Saves/`.

Hold **Option** when opening the app to pick a different folder, **Shift** to rebuild caches or **Control** to import the runtime again.

The app is ad hoc signed and hasn't been notarized by Apple. The download includes no game files, Silvex installation or Apple tools.

[Build](docs/BUILD.md) · [Launcher](app/README.md) · [Metal patch](patches/) · [Issues](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues)

Based on [WinMac](https://github.com/sahib453/WinMac). [GPL-3.0-or-later](LICENSE) · [Changes](notices/CHANGES.md) · [WinMac](notices/NOTICE) · [Silvex](notices/NOTICE-Silvex)

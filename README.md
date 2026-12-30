# ![WinMac Metal Tuning](metal-tuning.svg)

**[Download WinMac V24 for Mac ↗](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip)** · [V31 preview](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v31) · [Release history](docs/VERSION-HISTORY.md) · [简体中文](README.zh-CN.md)

WinMac Metal Tuning pairs a modified [WinMac](https://github.com/sahib453/WinMac) Metal renderer with a Mac launcher that picks a rendering path for your GPU.

**My pick is still V24.** It renders at native 1920 × 1080 with frame generation off. The preset targets 24 FPS. Actual frame rates vary by Mac and scene.

| Build | What you get |
| --- | --- |
| **[WinMac V24 · ZIP](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip)** | The build documented here. On supported M5 hardware, the renderer batches short draws and groups partially filled geometry tiles. |
| **[Silvex V31 · DMG](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v31)** | A preview with Smart 2× and a nine-sample pattern for thin lines. Fresh installation and gameplay with this DMG are still unverified. |

## How V24 uses your GPU

The launcher checks Metal 4 and hardware ray tracing support separately. On M1 and M2, it uses Metal 3 and estimated lighting, so shadows and reflections can look different. It keeps caches separate across rendering paths.

[Explore the Metal patch](patches/) · [Read the GPU selection code](app/Hardware.swift) · [Build from source](docs/BUILD.md)

## Start V24

You'll need an **Apple silicon Mac running macOS 26.4 or later**, about 8 GB free and your own supported game files. The app is ad hoc signed and hasn't been notarized by Apple. The ZIP includes no game files, Silvex installation or Apple tools.

1. **Prepare the runtime.** Run Setup in [Silvex 1.2.3 (build 9)](https://github.com/zidhuship/silvex/releases/tag/v1.2.3) to install WinMac 1.3-6, Rosetta and Apple's Game Porting Toolkit. If you've already done this, quit Silvex.
2. **Import once.** Unzip V24, move the app to Applications and open it. Allow the launcher to copy the runtime into its own folder.
3. **Choose your files.** Select `Game` or its parent folder. The first launch takes longer while V24 prepares shaders and pipelines.

> **Coming from V23?** Your old saves stay in place. V24 starts with an empty save folder at `~/Library/Application Support/WinMac-V24/session/Saves/`.

### Launch shortcuts

Hold a key while opening V24.

| ⌥ Option | ⇧ Shift | ⌃ Control |
| --- | --- | --- |
| Choose another folder | Rebuild caches | Import the runtime again |

[Launcher internals](app/README.md) · [Report an issue](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues)

---

## Copyright and credits

WinMac Metal Tuning is an independent adaptation by Texasforever48.

- **Launcher** — This project adapts the [Silvex](https://github.com/zidhuship/silvex) launcher. Silvex © 2026 Sidharth S (@zidhuship). See the [Silvex notice](notices/NOTICE-Silvex) for additional credits.
- **Renderer** — V24 modifies parts of the [WinMac](https://github.com/sahib453/WinMac) 1.3-6 Metal bridge distributed with Silvex 1.2.3, including geometry tile grouping and draw batching. WinMac © 2026 [WinMac contributors](notices/NOTICE).

[GPL-3.0-or-later](LICENSE) · [Changes](notices/CHANGES.md)

<p align="center"><img src="docs/assets/winmac-v23.png" width="96" height="96" alt=""></p>
<h1 align="center">WinMac V23</h1>
<p align="center">An independent Metal bridge and Mac launcher for Apple silicon</p>
<p align="center"><strong>English</strong> · <a href="README.zh-CN.md">简体中文</a></p>
<p align="center"><strong><a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v23/WinMac-V23-macOS-arm64.zip">Download for Mac (ZIP)</a></strong> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v23">Release notes</a> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20">V20</a></p>

Native 1080p, hardware ray tracing and MetalFX temporal anti-aliasing. V23 targets 24 FPS without frame generation. It uses smaller threadgroups for light ray tracing work and reduces the memory used by indirect compute commands.

## Install

You need **macOS 26.4 or later**, [Silvex](https://github.com/zidhuship/silvex) set up with **WinMac 1.3-6**, Rosetta and the graphics components, plus a legally obtained copy of the supported game. The download includes neither the game nor Silvex.

1. Unzip [WinMac V23](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v23/WinMac-V23-macOS-arm64.zip) and drag the app to **Applications**.
2. Quit other WinMac games. Open V23, select your `Game` folder or its parent, then click **Choose & Play**.
3. Allow a few minutes and several GB for the first shader and pipeline build. The game starts automatically. Press **Return** at the Player prompt.

This build is ad hoc signed and has no Apple notarization. If macOS blocks it, check the source and read [Apple’s guidance](https://support.apple.com/guide/mac-help/mh40616/mac).

## Next time

Open V23 to play again. Hold **Option** to change folders or **Shift** to repeat setup. V23 keeps its own progress in `~/Library/Application Support/WinMac-V23/session/Saves/`. Your V20 and Silvex saves stay separate.

[Rendering changes](docs/RENDERING.md) · [Test results](docs/RESULTS.md) · [Build](docs/BUILD.md) · [Troubleshooting](app/README.md) · [Report a problem](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues/new/choose)

Based on [WinMac](https://github.com/sahib453/WinMac). Unaffiliated with the game developer or publisher. [GPL-3.0-or-later](LICENSE) · [Changes](notices/CHANGES.md) · [WinMac](notices/NOTICE) · [Silvex](notices/NOTICE-Silvex)

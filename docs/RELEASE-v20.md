**[Download WinMac V20 for Mac](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip)** · ZIP, 2.2 MB · [简体中文](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/main/README.zh-CN.md)

V20 brings the Series X preset and a custom Metal bridge to GTA 6 on Apple silicon. It renders at native 1080p with hardware ray tracing, MetalFX temporal anti-aliasing and a 24 FPS target. Frame generation is off.

### First launch

You need macOS 26.4 or later, your own game files and a working [Silvex](https://github.com/zidhuship/silvex) installation with WinMac 1.3-6.

1. Unzip **WinMac-V20-macOS-arm64.zip** and drag **WinMac V20** into Applications.
2. Quit other WinMac games. Open V20, select your `Game` folder or its parent and click **Choose & Play**.
3. Wait for the two preparation steps to finish. Press **Return** at the Player prompt.

On an M5 Pro, shader preparation and pipeline compilation took about six minutes and used 3.7 GiB. Building them before launch fixed the missing scenery in the opening on that Mac. Later launches reuse the cache. Hold **Option** to choose another folder or **Shift** to run preparation again.

The app has its own saves. It ships without the game, Silvex or any prebuilt game caches. This community build is ad hoc signed and has no Apple notarization. See [Apple’s guidance](https://support.apple.com/guide/mac-help/mh40616/mac) if macOS blocks it.

[Setup and troubleshooting](https://github.com/Texasforever48/WinMac-Metal-Tuning#readme) · [V20 rendering changes](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/main/docs/RENDERING.md) · [Test results](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/main/docs/RESULTS.md) · [Source at v20](https://github.com/Texasforever48/WinMac-Metal-Tuning/tree/v20)

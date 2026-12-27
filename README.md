<p align="center">
  <img src="docs/assets/winmac-v20.png" width="104" height="104" alt="">
</p>
<h1 align="center">WinMac V20</h1>
<p align="center">A Mac launcher and Metal renderer for GTA 6 on Apple silicon.</p>
<p align="center">
  <strong>English</strong> &nbsp;·&nbsp; <a href="README.zh-CN.md" lang="zh-CN">简体中文</a>
</p>
<p align="center">
  <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip"><strong>Download for Mac</strong></a> &nbsp; ZIP · 2.2 MB &nbsp;·&nbsp; <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20">Release notes</a>
</p>

V20 uses the Series X graphics profile at native **1920 × 1080**. It keeps hardware ray tracing on, uses MetalFX for temporal anti-aliasing at full resolution and targets **24 FPS** with frame generation off.

## Play on your Mac

You’ll need **macOS 26.4 or later**, your own copy of the game and [Silvex](https://github.com/zidhuship/silvex) with **WinMac 1.3-6**. Finish setting up Rosetta and the graphics components in Silvex first. The download contains only the launcher, renderer, preset and license files.

1. Unzip [WinMac-V20-macOS-arm64.zip](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip). Drag **WinMac V20** into **Applications**.
2. Quit any running WinMac game and open **WinMac V20**. Select your `Game` folder or its parent and click **Choose & Play**.
3. Let both preparation steps finish. The game opens automatically. Press **Return** at the **Player** prompt.

On our M5 Pro, the first shader and pipeline build took about six minutes and used 3.7 GiB of disk space. The next time you open V20, it remembers the folder and reuses the cache.

> **Opening the app for the first time**
>
> This build is ad hoc signed and hasn’t been notarized by Apple. If macOS blocks it, check the source and read [Apple’s instructions](https://support.apple.com/guide/mac-help/mh40616/mac). Stop if macOS reports malware or a damaged app.

## Using the launcher

| To… | Do this |
| --- | --- |
| Pick a different game folder | Hold **Option** while opening V20. |
| Run shader preparation again | Hold **Shift** while opening V20. |
| Prepare now and play later | Uncheck **Play when ready** in the preparation window. |
| Back up your progress | In Finder, press **⇧⌘G** and enter `~/Library/Application Support/WinMac-V20/session/Saves/`. |

V20 starts with separate saves. To return to your regular Silvex progress, quit V20 and launch from Silvex. Both use the same Wine environment, so run one at a time.

<details>
<summary><strong>If the launcher can’t find WinMac or the game</strong></summary>

The default engine folder is `~/Library/Application Support/Silvex/Engines/WinMac-1.3`. If you installed it elsewhere, choose its folder when prompted. The bundled renderer expects build **1.3-6**.

Your game folder should contain `game_scarlett_master.exe`, `appdata0.rpf`, `shaders.rpf` and `MicrosoftGame.Config`. Keep the game where it is. V20 reads these files in place.

</details>

## What changed in V20

In early tests with an empty cache, the opening subtitles appeared before most of the room had rendered. The launcher now prepares the shaders and Metal pipelines before starting the game. On the next two runs we could see the people in the room and the scenes that followed.

The bridge also reuses small blocks of shader parameters, combines compatible depth and stencil reads, and decodes adjacent triangles together. Across nine pairs of comparable gameplay segments, V19 recorded 13 frame intervals over 50 ms. V20 recorded one. Average frame rates were close at 22.68 and 22.76 FPS. These measurements cover one M5 Pro with 48 GB of memory.

[How the renderer works](docs/RENDERING.md) · [Test results and limits](docs/RESULTS.md) · [Build from source](docs/BUILD.md) · [Report a problem](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues/new/choose)

## Credits

Based on [WinMac](https://github.com/sahib453/WinMac) as distributed with [Silvex 1.2.3](https://github.com/zidhuship/silvex). This independent project ships no game files or game shaders.

[GPL-3.0-or-later](LICENSE) · [Modifications](notices/CHANGES.md) · [WinMac notice](notices/NOTICE) · [Silvex notice](notices/NOTICE-Silvex)

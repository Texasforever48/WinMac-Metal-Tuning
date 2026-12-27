**[下载 WinMac-V20-macOS-arm64.zip](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip)** · [English setup](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/v20/docs/EN.md)

适用于 Apple Silicon Mac 的社区渲染优化包，内含原生启动器、Metal 渲染桥和 1080p 预设。**不含游戏本体、Silvex、存档或缓存。** 仅使用你合法取得的本机游戏。

### 安装与启动

1. 使用 macOS 26.4 或更新版本，先完成 [Silvex](https://github.com/zidhuship/silvex) 初始化，需要 WinMac 1.3-6、Rosetta 和图形组件。退出其他 WinMac 游戏。
2. 下载上面的 ZIP，解压后将 **WinMac V20.app** 拖入“应用程序”，双击打开。找不到引擎时选择本机 `WinMac-1.3`。
3. 选择 `Game` 文件夹或其上一级，点 **选择并启动**。首次会自动准备着色器和 Metal 管线。请预留数 GB 空间，在 Player 界面按回车。

启动器记住目录并使用独立存档。按住 **Option** 打开可更换游戏目录，按住 **Shift** 可重新准备缓存。安装包使用本机临时签名，未经 Apple 开发者 ID 签名或公证。若打开受阻，请先核对来源与校验值，并查看 [Apple 说明](https://support.apple.com/zh-cn/guide/mac-help/mh40616/mac)。

### 渲染与实测

- 原生 1920×1080、同分辨率 MetalFX 时域抗锯齿、硬件光追、目标 24 FPS，关闭插帧。
- V20 复用小块参数和压缩索引块头，合并部分深度与模板读回，缩小 Metal 4 描述符并减少后处理计算。
- 在 M5 Pro、48 GB、macOS 27.3、Silvex 1.2.3 上复测，预热后开场场景可以显示。本机预热约 6 分钟，处理了 28,164 条管线中的 28,142 条。其他场景、设备和帧率仍需分别验证。

[完整安装和排障](https://github.com/Texasforever48/WinMac-Metal-Tuning/tree/v20#readme) · [改进记录](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/v20/docs/RENDERING.md) · [测试数据](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/v20/docs/RESULTS.md) · [源码与构建](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/v20/docs/BUILD.md)

**SHA-256**　`1a1107bbb96f14a413bec4fb38c5bbd8cd1801e334a13a5673c3e9bc1d6e7971`

Apple Silicon only. Requires your own game and initialized Silvex with WinMac 1.3-6. Unzip the app, drag it to Applications and choose your game folder. An ad hoc signed, unnotarized community build under GPL-3.0-or-later, without warranty.

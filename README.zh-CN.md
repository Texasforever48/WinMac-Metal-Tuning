<p align="center">
  <img src="docs/assets/winmac-v20.png" width="104" height="104" alt="">
</p>
<h1 align="center">WinMac V20</h1>
<p align="center">在 Apple 芯片 Mac 上运行 GTA 6 的启动器与 Metal 渲染桥</p>
<p align="center">
  <a href="README.md" lang="en">English</a> &nbsp;·&nbsp; <strong>简体中文</strong>
</p>
<p align="center">
  <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip"><strong>下载 Mac 版</strong></a> &nbsp; ZIP · 2.2 MB &nbsp;·&nbsp; <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20">发布说明</a>
</p>

V20 使用 Series X 画质预设，以原生 **1920 × 1080** 渲染。硬件光追保持开启，MetalFX 在原分辨率下做时域抗锯齿，目标 **24 FPS**，关闭插帧。

## 安装和启动

需要 **macOS 26.4 或更高版本**、你自己的游戏本体，以及带有 **WinMac 1.3-6** 的 [Silvex](https://github.com/zidhuship/silvex)。请先在 Silvex 里完成 Rosetta 和图形组件的安装。下载包里只有启动器、渲染桥、画质预设和许可文件。

1. 解压 [WinMac-V20-macOS-arm64.zip](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip)，把 **WinMac V20** 拖到“应用程序”。
2. 退出正在运行的 WinMac 游戏，双击 **WinMac V20**。选中 `Game` 文件夹或它的上一级，点 **选择并启动**。
3. 等着色器和 Metal 管线准备完毕，游戏会自动打开。看到 **Player** 提示后按回车。

在测试用的 M5 Pro 上，第一次准备花了约 6 分钟，缓存占用约 3.7 GiB。以后直接双击即可，V20 会记住目录并复用缓存。

> **第一次打开时**
>
> 这个版本使用本机临时签名，未经 Apple 公证。如果 macOS 阻止打开，请先确认下载来源，再参考 [Apple 的说明](https://support.apple.com/zh-cn/guide/mac-help/mh40616/mac)。如果系统提示文件已损坏或含有恶意软件，请停止运行。

## 常用操作

| 想做什么 | 操作 |
| --- | --- |
| 换一个游戏目录 | 按住 **Option** 打开 V20。 |
| 重新准备着色器和管线 | 按住 **Shift** 打开 V20。 |
| 只预热，稍后再玩 | 取消勾选“准备完成后启动游戏”。 |
| 备份进度 | 在访达按 **⇧⌘G**，输入 `~/Library/Application Support/WinMac-V20/session/Saves/`。 |

V20 首次启动使用空白存档。要继续原来的进度，退出 V20，再从 Silvex 启动。两边共用一套 Wine 环境，请一次只运行一个版本。

<details>
<summary><strong>找不到 WinMac 或游戏目录</strong></summary>

默认引擎目录是 `~/Library/Application Support/Silvex/Engines/WinMac-1.3`。如果装在别处，按提示选中对应文件夹。V20 需要的引擎版本是 **1.3-6**。

游戏目录下应有 `game_scarlett_master.exe`、`appdata0.rpf`、`shaders.rpf` 和 `MicrosoftGame.Config`。启动器会从原位置读取这些文件，无需移动游戏。

</details>

## V20 改了什么

早期测试时，空缓存启动会先看到开场字幕，字幕背后的房间却缺了一大片。现在启动器会在进入游戏前编译着色器和 Metal 管线。预热后两次复测，室内人物和后续场景都能正常显示。

渲染桥会复用小块着色器参数，合并符合条件的深度与模板读回，并让相邻三角形共用索引块头。在 9 对负载相近的片段中，从 V19 到 V20，超过 50 毫秒的帧间隔从 13 次降到 1 次。两版的平均帧率很接近，分别为 22.68 和 22.76 FPS。数据来自一台配备 48 GB 统一内存的 M5 Pro。

[渲染改进](docs/zh-CN/RENDERING.md) · [测试结果和局限](docs/zh-CN/RESULTS.md) · [从源码构建](docs/zh-CN/BUILD.md) · [反馈问题](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues/new/choose)

## 项目来源

基于 [Silvex 1.2.3](https://github.com/zidhuship/silvex) 所带的 [WinMac](https://github.com/sahib453/WinMac) 开发。独立社区项目，不含游戏文件或游戏着色器。

[GPL-3.0-or-later](LICENSE) · [修改说明](notices/CHANGES.md) · [WinMac 声明](notices/NOTICE) · [Silvex 声明](notices/NOTICE-Silvex)

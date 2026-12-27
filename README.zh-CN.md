<p align="center"><img src="docs/assets/winmac-v23.png" width="96" height="96" alt=""></p>
<h1 align="center">WinMac V23</h1>
<p align="center">面向 Apple 芯片 Mac 的独立 Metal 渲染桥与启动器</p>
<p align="center"><a href="README.md">English</a> · <strong>简体中文</strong></p>
<p align="center"><strong><a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v23/WinMac-V23-macOS-arm64.zip">下载 Mac 版（ZIP）</a></strong> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v23">发布说明</a> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20">V20</a></p>

原生 1080p，开启硬件光追和 MetalFX 时域抗锯齿，目标 24 FPS，关闭插帧。V23 为小批量光追任务分配更少的线程，也减少了间接计算指令的内存占用。

## 安装

需要 **macOS 26.4 或更高版本**。先在 [Silvex](https://github.com/zidhuship/silvex) 里完成 **WinMac 1.3-6**、Rosetta 和图形组件的安装。请自备合法取得的兼容游戏，下载包不含游戏或 Silvex。

1. 解压 [WinMac V23](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v23/WinMac-V23-macOS-arm64.zip)，把应用拖进“应用程序”。
2. 退出其他 WinMac 游戏。打开 V23，选择 `Game` 文件夹或它的上一级，点 **选择并启动**。
3. 第一次准备着色器和管线需要几分钟，请预留数 GB 空间。完成后游戏会自动打开，看到 Player 提示时按回车。

此版本使用本机临时签名，未经 Apple 公证。如 macOS 阻止打开，请先确认来源，再参考 [Apple 说明](https://support.apple.com/zh-cn/guide/mac-help/mh40616/mac)。

## 下次启动

直接双击即可。按住 **Option** 打开可更换游戏目录，按住 **Shift** 可重新预热。V23 独立存档位于 `~/Library/Application Support/WinMac-V23/session/Saves/`，与 V20 和 Silvex 的进度分开。

[渲染改进](docs/zh-CN/RENDERING.md) · [实测结果](docs/zh-CN/RESULTS.md) · [构建](docs/zh-CN/BUILD.md) · [问题反馈](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues/new/choose)

本项目基于 [WinMac](https://github.com/sahib453/WinMac)，与游戏开发商及发行商无隶属关系。[GPL-3.0-or-later](LICENSE) · [修改说明](notices/CHANGES.md) · [WinMac 声明](notices/NOTICE) · [Silvex 声明](notices/NOTICE-Silvex)

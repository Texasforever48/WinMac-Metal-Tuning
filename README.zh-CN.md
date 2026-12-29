<p align="center"><img src="docs/assets/winmac-v24.png" width="96" height="96" alt=""></p>
<h1 align="center">WinMac V24</h1>
<p align="center">为 Apple 芯片 Mac 制作的独立 Metal 渲染桥和启动器</p>
<p align="center"><a href="README.md">English</a> · <strong>简体中文</strong></p>
<p align="center"><strong><a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip">下载 Mac 版 V24（ZIP）</a></strong> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v24">发布说明</a> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v23">V23</a> · <a href="https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20">V20</a></p>

V24 采用**原生 1920 × 1080，目标 24 FPS**，默认关闭帧生成。启动器根据 GPU 能力和内存选择光照、MetalFX 和命令队列设置。在符合条件的 Apple10 系列 GPU 上，渲染桥会合并未填满的几何分块，批量提交短绘制命令。实际帧率因设备和场景而异。

## 安装

需要搭载 Apple 芯片的 Mac、**macOS 26.4 或更高版本**，以及自己合法取得的游戏文件。建议为首次设置预留约 **8 GB** 空间。

1. 在 [Silvex 1.2.3（构建 9）](https://github.com/zidhuship/silvex/releases/tag/v1.2.3) 中完成 Setup，准备好 **WinMac 1.3-6**、Rosetta 和 Apple Game Porting Toolkit。退出 Silvex 和其他正在运行的 WinMac 游戏。
2. 解压后将 **WinMac V24.app** 拖入“应用程序”。打开并确认导入，V24 会建立独立的运行环境。请保留原安装，方便日后修复。
3. 选择 `Game` 文件夹或上一级目录。首次打开会准备着色器和管线。如果只想完成设置，可取消勾选“准备完成后启动游戏”。

M1 和 M2 使用 Metal 3 和估算光照，阴影与反射会和硬件光追有所不同。M3 及更新机型按实际能力启用光追和 Metal 4。详见[硬件选择逻辑](app/Hardware.swift)。

## 再次使用

直接打开应用即可。启动时按住 **Option** 重选游戏目录，按住 **Shift** 重新准备缓存，按住 **Control** 重新导入引擎。V24 使用独立存档目录 `~/Library/Application Support/WinMac-V24/session/Saves/`，不会自动迁移旧存档。

压缩包仅包含启动器、两份 Metal 库、源码与许可说明。游戏、Silvex、完整引擎和 Apple 组件需自行准备。应用采用临时签名，未经 Apple 公证。请保持系统安全功能开启。[Apple 官方说明](https://support.apple.com/zh-cn/guide/mac-help/mh40616/mac)

[从源码构建](docs/zh-CN/BUILD.md) · [运行环境与缓存](app/README.md) · [渲染补丁](patches/) · [反馈问题](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues/new/choose)

基于 [WinMac](https://github.com/sahib453/WinMac) 独立制作，与游戏开发商、发行商无关联。[GPL-3.0-or-later](LICENSE) · [改动记录](notices/CHANGES.md) · [WinMac](notices/NOTICE) · [Silvex](notices/NOTICE-Silvex)

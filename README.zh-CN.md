# WinMac V24

[下载 Mac 版](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip) · [English](README.md) · [旧版本](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases)

试了几个新版，我还是用回了 V24。原生 1080p，目标 24 帧，没开插帧。

这版主要改了 M5 上的绘制提交，能合并的小批次就一起交给 GPU。启动时会先看显卡支不支持光追和 Metal 4。M1、M2 用 Metal 3 和估算光照，阴影和反射看起来会有些不同。

## 第一次用

需要 Apple 芯片的 Mac、macOS 26.4 或更高版本，留出约 8 GB 空间。游戏文件自己准备。

1. 打开 [Silvex 1.2.3（构建 9）](https://github.com/zidhuship/silvex/releases/tag/v1.2.3)，在 Setup 里装好 WinMac 1.3-6、Rosetta 和 Apple Game Porting Toolkit。之前装过就直接退出 Silvex。
2. 解压，把 WinMac V24 拖进“应用程序”。打开后确认导入，V24 会从本机复制一份运行环境。
3. 选 `Game` 文件夹或它的上一级目录。第一次要准备着色器和管线，会多等一会儿。

**从 V23 换过来，进游戏看不到旧存档？** 旧档还在原处。V24 单独存档，位置在 `~/Library/Application Support/WinMac-V24/session/Saves/`。

打开应用时，按住 **Option** 可以重新选目录，按住 **Shift** 重建缓存，按住 **Control** 重新导入引擎。

应用用了临时签名，没做 Apple 公证。下载包里没有游戏、Silvex 或 Apple 工具。

[自己编译](docs/zh-CN/BUILD.md) · [启动器](app/README.md) · [Metal 补丁](patches/) · [反馈问题](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues)

基于 [WinMac](https://github.com/sahib453/WinMac) 修改。[GPL-3.0-or-later](LICENSE) · [改动记录](notices/CHANGES.md) · [WinMac](notices/NOTICE) · [Silvex](notices/NOTICE-Silvex)

# ![WinMac Metal Tuning](metal-tuning.svg)

**[下载 WinMac V24 Mac 版 ↗](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip)** · [V31 预览版](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v31) · [版本历史](docs/zh-CN/VERSION-HISTORY.md) · [English](README.md)

WinMac Metal Tuning 改进了 [WinMac](https://github.com/sahib453/WinMac) 的 Metal 渲染器，并配套了一个能根据 Mac 的 GPU 能力选择渲染方式的启动器。

**我现在最常用的还是 V24。** 原生 1920 × 1080 渲染，关闭插帧，目标帧率为 24 FPS。实际帧率会随设备和场景变化。

| 版本 | 主要特点 |
| --- | --- |
| **[WinMac V24 · ZIP](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v24/WinMac-V24-macOS-arm64.zip)** | 本页介绍的推荐版。在支持的 M5 设备上，渲染器会合并小批量绘制请求，并将未填满的几何分块分组处理。 |
| **[Silvex V31 · DMG](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v31)** | 预览版，带有 Smart 2×，针对细线采用九点采样。尚未验证这个 DMG 的全新安装和实际游戏表现。 |

## V24 如何适配你的 Mac

启动器会分别检查 Metal 4 和硬件光追支持。M1、M2 使用 Metal 3 和估算光照，阴影和反射看起来会有所不同。不同渲染路径各自使用独立缓存。

[查看 Metal 补丁](patches/) · [查看 GPU 判断逻辑](app/Hardware.swift) · [自己编译](docs/zh-CN/BUILD.md)

## 第一次使用 V24

需要 **Apple 芯片的 Mac 和 macOS 26.4 或更高版本**，留出约 8 GB 空间。游戏文件自己准备。

1. 打开 [Silvex 1.2.3（构建 9）](https://github.com/zidhuship/silvex/releases/tag/v1.2.3)，在 Setup 里装好 WinMac 1.3-6、Rosetta 和 Apple Game Porting Toolkit。之前装过就直接退出 Silvex。
2. 解压，把 WinMac V24 拖进“应用程序”。打开后确认导入，V24 会从本机复制一份运行环境。
3. 选 `Game` 文件夹或它的上一级目录。第一次要准备着色器和管线，会多等一会儿。

**从 V23 换过来，进游戏看不到旧存档？** 旧档还在原处。V24 单独存档，位置在 `~/Library/Application Support/WinMac-V24/session/Saves/`。

### 启动快捷键

打开应用时，按住 **Option** 可以重新选目录，按住 **Shift** 重建缓存，按住 **Control** 重新导入引擎。

应用用了临时签名，没做 Apple 公证。下载包里没有游戏、Silvex 或 Apple 工具。

[自己编译](docs/zh-CN/BUILD.md) · [启动器](app/README.md) · [Metal 补丁](patches/) · [反馈问题](https://github.com/Texasforever48/WinMac-Metal-Tuning/issues)

## 版权与致谢

WinMac Metal Tuning 是 Texasforever48 独立维护的改编项目。

- **启动器** — 本项目改编了 [Silvex](https://github.com/zidhuship/silvex) 启动器。Silvex © 2026 Sidharth S (@zidhuship)。其他贡献者见 [Silvex 版权声明](notices/NOTICE-Silvex)。
- **渲染器** — V24 修改了 Silvex 1.2.3 所附 [WinMac](https://github.com/sahib453/WinMac) 1.3-6 Metal 桥接层的部分功能，包括几何分块分组和绘制请求合批。WinMac © 2026 [WinMac 贡献者](notices/NOTICE)。

[GPL-3.0-or-later](LICENSE) · [改动记录](notices/CHANGES.md)

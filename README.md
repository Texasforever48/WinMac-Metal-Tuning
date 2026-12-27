# WinMac Metal Tuning · V20

**让 Apple Silicon 上的 WinMac 以原生 1080p 运行。** 这个版本为 GTA 6 的 Series X 配置调整了 Metal 渲染桥，在 M5 Pro 上以 24 FPS 为目标，保留硬件光追，用 MetalFX 做同分辨率时域抗锯齿，关闭插帧。

**[下载 WinMac V20 for Mac](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip)**　·　[发布说明与校验值](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20)　·　[改进记录](docs/RENDERING.md)　·　[测试结果](docs/RESULTS.md)　·　[English](docs/EN.md)

> 独立社区项目。下载包只有启动器、自制渲染桥、预设和许可说明。请自备合法取得的完整游戏及可用的 Silvex 环境。本项目不提供游戏、存档、游戏着色器或下载来源。

## 在 Mac 上开始使用

| 准备项 | 要求 |
| --- | --- |
| Mac | Apple Silicon，macOS 26.4 或更新版本。实际测试机为 M5 Pro、48 GB 统一内存、macOS 27.3 |
| 运行环境 | [Silvex](https://github.com/zidhuship/silvex) 已完成初始化，包含 WinMac 1.3-6、Rosetta 和所需图形组件。测试使用 Silvex 1.2.3 |
| 游戏目录 | 自己电脑上的完整 `Game` 文件夹。建议额外预留数 GB 空间供本机缓存使用 |

1. 下载 **`WinMac-V20-macOS-arm64.zip`** 并解压。把里面的 **WinMac V20.app** 拖进“应用程序”。普通使用无需安装 Xcode、Python 或编译源码。
2. 退出其他 WinMac 游戏，双击 **WinMac V20**。选择 `Game` 文件夹或它的上一级，点“选择并启动”。引擎若不在默认位置，先按提示选择 `WinMac-1.3`。
3. 首次打开时，等待着色器和 Metal 管线两步准备完成。程序随后自动启动游戏。想稍后再玩，可以取消勾选“准备完成后启动游戏”。

以后双击就能用。按住 **Option ⌥** 打开可重选游戏，按住 **Shift ⇧** 打开可重新检查和准备缓存。第一次运行可能需要几分钟，进度按照已处理的条目数计算，最后一段可能较慢。

**首次打开提示**　这个构建使用本机临时签名，未通过 Apple 开发者 ID 签名或公证。如果 macOS 阻止打开，请先核对 [SHA-256](release/WinMac-V20-macOS-arm64.zip.sha256) 和来源，再参阅 [Apple 的打开说明](https://support.apple.com/zh-cn/guide/mac-help/mh40616/mac)。若看到文件损坏或恶意软件警告，请停止运行。无需关闭系统安全保护。

## V20 改了哪些地方

| 部件 | 主要改动 |
| --- | --- |
| WinMac 图形桥与 Metal 4 | 批量提交，复用只读参数，压缩计算描述符，合并符合条件的深度和模板读回 |
| 硬件光追 | 在解码相邻三角形索引时复用数据，减少重复读取，保留异常检查 |
| MetalFX 与后处理 | 原生分辨率时域抗锯齿，调整历史画面、日夜色彩、锐化、车身高光和细线 |
| 水面与反射 | 调整水面和反射参数，对相关计算阶段补充同步 |
| CPU 与显示 | CPU 预检指令和地址范围，按批次分配工作。游戏和显示限速均设为 24 FPS |
| Mac 启动器 | 选择游戏、预编译、复用缓存，使用独立存档和日志 |

[渲染工作记录](docs/RENDERING.md) 区分了前期积累和 V20 新增的五项改进。[实机与合成测试](docs/RESULTS.md) 解释了为何一局平均 23.61 FPS 并不代表能锁定 24 FPS。

## 存档和故障排查

在访达按 **⇧⌘G**，输入 `~/Library/Application Support/WinMac-V20/`。

| 位置 | 用途 |
| --- | --- |
| `session/Saves/` | 本机专用进度和设置。新安装从空白进度开始，不自动导入或同步 Silvex 存档 |
| `session/Cache/`、`session/MetalCache/` | 只在本机生成的缓存和准备标记 |
| `metal/` | 本地组装的渲染桥及配套文件 |
| `paths.json`、`Logs/` | 记住的目录和启动、预热日志。可能包含私人路径，请勿直接上传 |

- **找不到游戏**　选择同时含主程序、`appdata0.rpf`、`shaders.rpf` 和 `MicrosoftGame.Config` 的目录。发现这四项只能确认位置，无法验证游戏全部文件。
- **首次进入画面缺失**　确认两阶段准备完成。正常退出后按住 Shift 重新打开。部分网格着色器超过 Metal 限制，个别效果仍可能缺失。
- **画质或帧率与预设不同**　F10 存下的画面设置可能覆盖预设。可先在菜单里恢复默认值。启动器不会删除你的设置。
- **退回原版**　完全退出 V20，使用原来的 Silvex 入口。移走 App 会保留 V20 进度，清理本地数据之前先备份 `session/Saves/`。V20 沿用 Silvex 的 Wine 运行环境，请勿并发运行两个版本。

## 源码与许可

[原生启动器](app/) · [Metal 桥完整源码](bridge-src/) · [相对上游的补丁](patches/render.patch) · [普通版预设](launcher/profile.json) · [从源码构建](docs/BUILD.md)

本项目于 2026-12-27 修改了 Silvex 所带的 [WinMac](https://github.com/sahib453/WinMac) 渲染代码，以 [GPL-3.0-or-later](LICENSE) 提供，不附带担保。详见 [修改声明](CHANGES.md)、[WinMac 声明](NOTICE) 和 [Silvex 声明](NOTICE-Silvex)。项目与游戏开发商、发行商、Apple、Silvex 或 WinMac 官方无隶属或背书关系，商标归各权利人所有。

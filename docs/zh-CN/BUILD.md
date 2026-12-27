# 从源码构建 WinMac V20

[English](../BUILD.md) · [安装说明](../../README.zh-CN.md) · [渲染改进](RENDERING.md) · [测试结果](RESULTS.md)

使用装有 macOS 26.4 或更高版本的 Apple Silicon Mac。准备好 Python 3.9 及以上版本，以及带 macOS 26 或更新版 SDK 的 Xcode 或命令行工具。V20 发布版使用 Apple Clang 21、Swift 6.4.2 和 macOS 27.2 SDK 构建。

以下命令都在仓库根目录运行。每次构建请指定一个**尚不存在的输出目录**，放在游戏和引擎目录之外。构建可以离线完成，无需安装 Silvex 或游戏。

## 构建应用

```sh
python3 -I -B build/package.py --output ../V20-package
```

输出目录中会生成 `WinMac V20.app` 和 `WinMac-V20-macOS-arm64.zip`。[打包脚本](../../build/package.py) 会构建两个 Metal 桥接库，编译 [Swift 启动器](../../app/)，打包[画质预设](../../app/profile.json)和许可声明，最后为应用添加本机临时签名。修改启动器或预设后，请重新打包。

## 单独编译 Metal 渲染桥

调试渲染代码时，可以只编译两个桥接库，省去应用打包步骤。

```sh
python3 -I -B build/rebuild.py --output ../V20-bridges
```

[构建脚本](../../build/rebuild.py) 读取 [metal-bridge.sh](../../bridge-src/tools/macos/metal-bridge.sh) 中的 Objective-C 源码，不执行该 Shell 脚本。它会用[渲染桥源码](../../bridge-src/)在 `../V20-bridges/` 下生成两个库。

- `arm64-unix/winmac_metal.dylib` 供原生着色器预编译使用。
- `x86_64-unix/winmac_metal.so` 供 x86-64 Wine 进程使用。

[渲染补丁](../../patches/render.patch) 记录了相对 Silvex 1.2.3 所带 WinMac 1.3-6 的改动。源码已包含这些改动，无需给本机引擎打补丁。

## 测试打包后的应用

先在 Silvex 中完成 WinMac 1.3-6 初始化，并退出正在运行的 WinMac 游戏。两个测试会读取本机引擎的五个辅助文件，在临时目录内运行，无需游戏文件。

```sh
python3 -I -B tests/native_smoke.py "../V20-package/WinMac V20.app"
python3 -I -B tests/warmup_smoke.py "../V20-package/WinMac V20.app"
```

[启动器测试](../../tests/native_smoke.py) 检查路径处理、最终生效的预设，以及存档和缓存隔离。[预热测试](../../tests/warmup_smoke.py) 模拟着色器和管线准备过程，覆盖失败重试和缓存复用。若引擎装在其他位置，可在两条命令末尾分别加上 `--engine "/path/to/WinMac-1.3"`。

要查看本机游戏目录对应的启动配置，请替换下方示例路径。此命令不会启动游戏。

```sh
"../V20-package/WinMac V20.app/Contents/MacOS/WinMacV20" --check --game "/path/to/Game"
```

输出中含有本机路径，请勿直接公开。把 `--check` 改为 `--warm`，即可调用 WinMac 准备实际的着色器和管线，不进入游戏。生成的数据保存在 `~/Library/Application Support/WinMac-V20/` 下。画面和帧率仍需进游戏实测。

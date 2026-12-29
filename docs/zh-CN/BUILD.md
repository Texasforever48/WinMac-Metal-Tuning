# 从源码构建 WinMac V24

[English](../BUILD.md) · [安装说明](../../README.zh-CN.md)

使用搭载 Apple 芯片的 Mac、macOS 26.4 或更高版本、Python 3.9+，以及带有 macOS 26 或更新版 SDK 的 Apple 命令行工具。构建无需游戏或已安装的引擎。以下命令从仓库根目录运行，请使用游戏和引擎目录之外的新输出目录。

```sh
python3 -I -B build/package.py --output ../V24-package
```

要核对两份 Metal 库是否与发行版一致，请使用 Apple Clang 21.0.0（clang-2100.4.1.1）和 macOS 27.2 SDK。若已选中这套命令行工具，可省略第一行。

```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
python3 -I -B build/rebuild.py --verify-reference --output ../V24-bridges
python3 -I -B build/package.py --verified-metal ../V24-bridges --output ../V24-verified
```

工具链或 SDK 差异可能导致哈希值不同。复用已有构建时，打包脚本会核对签名和哈希值。自行修改[渲染桥](../../bridge-src/)后，请同步更新[补丁](../../patches/)和 `patches/manifest.json` 中的校验值。

## 本地验证

第一条命令只读取 GPU 能力和对应配置。第二条需提供自己的引擎安装和游戏目录，会临时导入本机引擎，核对硬件调整前的基础配置。两条命令均不会启动 Wine 或游戏。

```sh
"/Applications/WinMac V24.app/Contents/MacOS/WinMacV24" --hardware
python3 -I -B tests/verify_install.py "/Applications/WinMac V24.app" "/path/to/Game"
```

请勿公开包含本机路径的输出。应用采用临时签名，未经 Apple 公证。

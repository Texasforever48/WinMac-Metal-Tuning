# 从源码构建 · Building V20

普通用户可以直接[下载 Mac App](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20)。以下命令供开发者在源码根目录运行，所有输出目录都应选用尚不存在的新目录。

Use Apple Silicon, Apple Command Line Tools with a macOS SDK that supports Metal 4, and Python 3.9 or newer. The release machine used Apple Clang 21, Swift 6.4.2 and the macOS 27.2 SDK. Run these commands from the repository root. Building requires no engine, game, account, private key or network download.

## 构建 Mac 应用和压缩包 · Build the app and ZIP

```sh
/usr/bin/python3 -I -B build/package.py --output ../V20-package --verify-reference
/usr/bin/codesign --verify --deep --strict "../V20-package/WinMac V20.app"
(cd ../V20-package && /usr/bin/shasum -a 256 -c WinMac-V20-macOS-arm64.zip.sha256)
```

`--verify-reference` compares **both bridge libraries** against the recorded V20 hashes. Compiler, SDK and ad hoc signing differences can affect the hashes. For a port to a different toolchain, review the changes and omit this flag to build without that comparison. The ZIP digest checks the published archive itself. It does not promise identical archives on different machines.

[package.py](../build/package.py) invokes [rebuild.py](../build/rebuild.py), generates an icon from [Icon.swift](../build/Icon.swift), compiles the [Swift launcher](../app/), copies the [preset](../launcher/profile.json) and license notices, and signs the application locally. The installed WinMac supplies five runtime helper files when the user first sets up the app. Only their expected hashes are used during packaging.

## 单独构建渲染桥 · Build just the bridge

```sh
/usr/bin/python3 -I -B build/rebuild.py --output ../V20-bridges --verify-reference
```

The script extracts the Objective-C source embedded in [metal-bridge.sh](../bridge-src/tools/macos/metal-bridge.sh) without executing that shell script. It uses [bridge-src](../bridge-src/) directly, including all required headers, the GPU family definitions and DualSense code. It checks the Wine entry points and signatures on both Mach-O libraries.

| Output relative to `../V20-bridges` | SHA-256 on the release machine |
| --- | --- |
| `arm64-unix/winmac_metal.dylib` | `db9b14330690db1d89a2929a20c1acdc4575bfd11e0686b45eac16155bdfbe06` |
| `x86_64-unix/winmac_metal.so` | `8e1b7a8112e91e1982a722df569a915060b3a4a84f485959d0d1ac0fee3e248b` |

The [patch](../patches/render.patch) and [hashes](../patches/manifest.json) document changes to the Silvex 1.2.3 copy of WinMac 1.3-6. These changes are already present in `bridge-src`. Applying the patch to your installed engine is unnecessary.

## 离线验证 · Smoke tests

Quit other WinMac games first. The tests read five local helper files from an initialized WinMac 1.3-6. Add `--engine "/path/to/WinMac-1.3"` to each command if installed elsewhere. They use temporary game markers and a mock warm-up process. Neither test starts the real game.

```sh
/usr/bin/python3 -I -B tests/native_smoke.py "../V20-package/WinMac V20.app"
/usr/bin/python3 -I -B tests/warmup_smoke.py "../V20-package/WinMac V20.app"
```

To check the real configuration without starting the game, replace the sample directory with your own.

```sh
"../V20-package/WinMac V20.app/Contents/MacOS/WinMacV20" --check --game "/path/to/Game"
```

The output includes local paths. Keep it private. Use `--warm` in place of `--check` for real preparation without gameplay. This runs the local engine and writes to V20’s own data folder. See [the test report](RESULTS.md) for scope and limitations.

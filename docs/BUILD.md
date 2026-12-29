# Building WinMac V24

[简体中文](zh-CN/BUILD.md) · [Installation](../README.md)

Use an Apple Silicon Mac, macOS 26.4 or later, Python 3.9+ and Apple Command Line Tools with a macOS 26 or later SDK. Run from the repository root. Select a new output directory outside any engine or game.

```sh
python3 -I -B build/package.py --output ../V24-package
```

To check the original two library hashes, use Apple Clang 21.0.0 (clang-2100.4.1.1) and SDK 27.2 with the matching command line tools. The release was built with these commands. Omit the DEVELOPER_DIR setting if these tools are already selected.

```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
python3 -I -B build/rebuild.py --verify-reference --output ../V24-bridges
python3 -I -B build/package.py --verified-metal ../V24-bridges --output ../V24-verified
```

The optional reference check is sensitive to toolchain and SDK differences. Both library signatures and hashes are checked when reusing a build. See [bridge sources](../bridge-src/) and [patch](../patches/). To develop local bridge changes, refresh the affected patch and source hashes in patches/manifest.json before packaging. No game or installed engine is needed to build.

## Local validation

The launcher has a read-only `--hardware` command. It prints the actual Metal capabilities and device-adjusted settings. The optional verification script imports the recipient's own engine to a temporary folder. It checks the original preset before hardware adjustments, without launching Wine or the game. Pass the actual app and actual game directory as arguments.

```sh
"/Applications/WinMac V24.app/Contents/MacOS/WinMacV24" --hardware
python3 -I -B tests/verify_install.py "/Applications/WinMac V24.app" "/path/to/Game"
```

Keep output with local paths private. The GPL text and applicable notices are included. The package is locally signed. It is not notarized.

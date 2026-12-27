# Building WinMac V20

[简体中文](zh-CN/BUILD.md) · [Installation](../README.md) · [Rendering changes](RENDERING.md) · [Test results](RESULTS.md)

Use an Apple Silicon Mac with macOS 26.4 or later, Python 3.9+, and Xcode or Command Line Tools with a macOS 26 or newer SDK. The V20 release used Apple Clang 21, Swift 6.4.2 and the macOS 27.2 SDK.

Run the commands from the repository root. Choose a **new output directory** for each build, outside the game and engine folders. You can build offline without installing Silvex or the game.

## Build the app

```sh
python3 -I -B build/package.py --output ../V20-package
```

The output includes `WinMac V20.app` and `WinMac-V20-macOS-arm64.zip`. [The packaging script](../build/package.py) builds both Metal libraries, compiles the [Swift launcher](../app/), bundles the [preset](../app/profile.json) and license notices, then signs the app locally. Run it again after editing the launcher or preset.

## Work on the Metal bridge

For a faster build when editing rendering code, compile just the libraries.

```sh
python3 -I -B build/rebuild.py --output ../V20-bridges
```

[The build script](../build/rebuild.py) reads the Objective-C source embedded in [metal-bridge.sh](../bridge-src/tools/macos/metal-bridge.sh) without running the shell script. It compiles the [bridge sources](../bridge-src/) into two libraries under `../V20-bridges/`.

- `arm64-unix/winmac_metal.dylib` runs during native shader preparation.
- `x86_64-unix/winmac_metal.so` runs with the x86-64 Wine process.

[The rendering patch](../patches/render.patch) shows the changes from WinMac 1.3-6 as shipped with Silvex 1.2.3. The sources already include those changes. Leave the installed engine untouched.

## Test the packaged app

Finish setting up WinMac 1.3-6 in Silvex and quit any running WinMac game. The tests read five helper files from the local engine and use temporary folders. They require no game files.

```sh
python3 -I -B tests/native_smoke.py "../V20-package/WinMac V20.app"
python3 -I -B tests/warmup_smoke.py "../V20-package/WinMac V20.app"
```

The [launcher test](../tests/native_smoke.py) covers path handling, the effective preset and isolation of saves and caches. The [warm-up test](../tests/warmup_smoke.py) simulates shader and pipeline preparation, including failures, retries and cache reuse. Both accept `--engine "/path/to/WinMac-1.3"` for a custom installation.

To inspect the launch settings for your own game folder without starting the game, replace the example path below.

```sh
"../V20-package/WinMac V20.app/Contents/MacOS/WinMacV20" --check --game "/path/to/Game"
```

The output contains local paths. Keep it private. To prepare real shaders and pipelines without launching the game, replace `--check` with `--warm`. This runs WinMac and writes local data under `~/Library/Application Support/WinMac-V20/`. In-game rendering and performance still require a play test.

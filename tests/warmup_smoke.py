#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise --warm with a temporary mock engine. No real game or compiler runs."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from native_smoke import DEFAULT_ENGINE, GAME_FILES, LOCAL_INPUTS, require


STUBS = ("tools/macos/play-main-mac.sh", "tools/macos/winmac.sh", "tools/macos/prewarm-metal.sh",
         "tools/macos/rays.sh", "tools/macos/game-app.sh", "target/release/winmac",
         "target/x86_64-pc-windows-gnullvm/release/winmac.exe", "target/wine-cx/bin/wine",
         "target/wine-cx/lib/external/D3DMetal.framework/Versions/A/Resources/libmetalirconverter.dylib")

# Only this script receives the launch arguments. Never invoke another engine command.
MOCK = r"""#!/bin/bash
set -eu
base=$(cd .. && pwd -P)
session="$base/V23 测试/session"
cache="$session/Cache"
archive="$session/MetalCache/metal-cache-test"
printf '%s\n' "$WINMAC_PREWARM" >> calls
test "$#" = 1 && test "$1" = "$base/游戏 目录/Game/game_scarlett_master.exe" || exit 90
test "$WINMAC_PREWARM_WINDOW" = 0
test "$WINMAC_CACHE_DIR" = "$cache"
test "$WINMAC_METAL_CACHE" = "$session/MetalCache"
scenario=$(cat scenario)
case "$WINMAC_PREWARM" in
    only)
        if [ "$scenario" != no-cache ]; then
            mkdir -p "$cache/shaders/fixture" "$archive"
            printf ok > "$cache/shaders/fixture/warm-test.done"
            printf fixture > "$archive/pipelines-c-00.metallib"
        fi
        if [ "$scenario" = cached ]; then
            echo 'containers   2 in 0.1 s: 2 already cached, 0 translated, 0 refused'
        elif [ "$scenario" != empty-only ]; then
            echo 'containers   2 in 0.1 s: 0 already cached, 2 translated, 0 refused'
        fi
        ;;
    pipelines)
        mkdir -p "$cache/pipelines"
        printf fixture > "$cache/pipelines/prebuilt-metal-pipelines.txt"
        if [ "$scenario" = cached ]; then
            echo 'Metal pipelines: all 2 pipelines already cached'
        elif [ "$scenario" != empty-pipelines ]; then
            echo 'Metal pipelines: 2 of 2 resolved, 0 skipped, 0 archive hits, 2 added, 0 write failures, saved=1'
        fi
        if [ "$scenario" = failed ]; then exit 14; fi
        ;;
    *) exit 91 ;;
esac
"""


def smoke_test(app, source, root):
    engine, game, support = root / "模拟 WinMac", root / "游戏 目录/Game", root / "V23 测试"
    game.mkdir(parents=True)
    for name in GAME_FILES:
        (game / name).touch()
    for name in STUBS:
        file = engine / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.touch(mode=0o700)
    for name in LOCAL_INPUTS:
        file = engine / "target/metal" / name
        file.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / "target/metal" / name, file)
    (engine / ".silvex-prebuilt").write_text("1.3-6\n")
    (engine / "tools/macos/repro-native.sh").write_text(MOCK, encoding="utf-8")
    env = {"HOME": str(root), "TMPDIR": str(root) + "/", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}
    command = [app / "Contents/MacOS/WinMacV23", "--warm", "--engine", engine,
               "--game", game, "--support", support]

    def run(expected, scenario="normal", success=True):
        calls = engine / "calls"
        calls.write_text("")
        (engine / "scenario").write_text(scenario)
        result = subprocess.run(command, cwd=root, env=env, stdin=subprocess.DEVNULL,
                                capture_output=True, encoding="utf-8", timeout=30)
        stages = tuple(calls.read_text().splitlines())
        details = f"{scenario} returned {result.returncode}, stages {stages}, expected {expected}. {result.stderr}"
        require(stages == expected, details)
        require(result.returncode == 0 if success else result.returncode > 0, details)

    both = ("only", "pipelines")
    run(("only",), "no-cache", False)            # plausible output, no artifacts
    run(("only",), "empty-only", False)          # exit 0 and artifacts, no output
    run(both, "failed", False)                   # stage two fails despite plausible output
    run(("pipelines",), "empty-pipelines", False)
    run(("pipelines",))                          # resume from the completed first stage
    run(())                                      # fully prepared, no engine calls
    session = support / "session"
    cache = session / "Cache"
    (cache / "pipelines/prebuilt-metal-pipelines.txt").unlink()
    run(("pipelines",))
    (cache / "v23-only.stamp").unlink()
    run(both, "cached")
    (session / "MetalCache/metal-cache-test/pipelines-c-00.metallib").unlink()
    run(both)
    run(())
    require({p.name: p.stat().st_size for p in game.iterdir()} == dict.fromkeys(GAME_FILES, 0),
            "Game placeholders changed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path, help="Packaged V23 .app")
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE, help="Read five local helpers only")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="V23 预热 ") as temp:
        smoke_test(args.app.expanduser().resolve(strict=True), args.engine.expanduser().resolve(strict=True),
                   Path(temp).resolve())
    print("V23 mock warmup passed stage order, error handling, retries, reuse and cache recovery.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        sys.exit(f"V23 warmup smoke test failed: {exc}")

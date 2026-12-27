#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline smoke test for the packaged V20 app. Uses an empty temporary game fixture."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


REPO = Path(__file__).resolve().parents[1]
DEFAULT_ENGINE = Path.home() / "Library/Application Support/Silvex/Engines/WinMac-1.3"
GAME_FILES = ("game_scarlett_master.exe", "shaders.rpf", "appdata0.rpf", "MicrosoftGame.Config")
LIBRARIES = ("arm64-unix/winmac_metal.dylib", "x86_64-unix/winmac_metal.so")
LOCAL_INPUTS = ("gpu-family", "winmac-family.h", "x86_64-unix/dualsense-volume",
                "x86_64-unix/winmac-msc-worker", "x86_64-windows/winmac_metal.dll")
DATA_DIRS = ("Saves/7952987A/saves", "Saves/7952987A/storage", "Cache", "MetalCache")


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def fingerprint(file):
    require(file.is_file() and not file.is_symlink(), f"Expected a regular file at {file}")
    metadata = file.stat()
    return metadata.st_ino, metadata.st_mtime_ns, hashlib.sha256(file.read_bytes()).digest()


def expected_profile(engine, game, support):
    def wine(path):
        return "Z:" + str(path).replace("/", "\\")

    values = json.loads((REPO / "launcher/profile.json").read_bytes())
    require(len(values) == 92, "Unexpected number of fixed V20 settings")
    metal, session = support / "metal", support / "session"
    values.update(
        BRIDGE_DIR=os.path.relpath(metal, engine / "target"),
        WINMAC_METAL_DLL=wine(metal / "x86_64-windows/winmac_metal.dll"),
        WINMAC_METAL_DYLIB=str(metal / "arm64-unix/winmac_metal.dylib"),
        WINMAC_GAME_DIR=wine(game),
        WINMAC_DATA_DIR=wine(session / "Saves"),
        WINMAC_CONTROLS_FILE=wine(session / "Saves/controls.ini"),
        WINMAC_SUPPORT_DIR=str(session),
        WINMAC_CACHE_DIR=str(session / "Cache"),
        WINMAC_METAL_CACHE=str(session / "MetalCache"),
    )
    require(len(values) == 101, "V20 profile contains a path override")
    return values


def verify_products(app, engine, metal):
    names = set(LIBRARIES + LOCAL_INPUTS)
    require({str(p.relative_to(metal)) for p in metal.rglob("*") if p.is_file()} == names,
            "The local Metal directory must contain exactly the seven runtime files")
    products = {}
    for name in sorted(names):
        file = metal / name
        source = (app / "Contents/Frameworks" / file.name if name in LIBRARIES
                  else engine / "target/metal" / name)
        require(file.resolve() == file and not file.samefile(source), f"Redirected product {name}")
        products[name] = fingerprint(file)
        require(products[name][2] == fingerprint(source)[2], f"Content mismatch for {name}")
    return products


def smoke_test(app, engine, scratch):
    executable = app / "Contents/MacOS/WinMacV20"
    require(executable.is_file() and os.access(executable, os.X_OK), "Missing WinMacV20 executable")
    game, support = scratch / "测试 游戏" / "Game", scratch / "V20 运行目录"
    session = support / "session"
    game.mkdir(parents=True)
    for name in GAME_FILES:
        (game / name).touch()
    originals = {name: fingerprint(game / name) for name in GAME_FILES}
    expected = expected_profile(engine, game, support)
    env = {"HOME": str(scratch), "TMPDIR": str(scratch) + "/", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}

    def invoke(mode, *, folder=game, install=engine, destination=support, reject=False):
        require(mode in ("--check", "--prepare"), "Only offline operations are supported")
        require(scratch in destination.resolve().parents, "Output must stay inside this test")
        result = subprocess.run(
            [executable, mode, "--game", folder, "--engine", install, "--support", destination],
            cwd=scratch, env=env, stdin=subprocess.DEVNULL, capture_output=True, encoding="utf-8", timeout=45)
        if reject:
            require(result.returncode > 0, f"{mode} failed to reject invalid input cleanly")
            return
        require(result.returncode == 0, f"{mode} failed: {result.stderr.strip()}")
        values = json.loads(result.stdout)
        require(isinstance(values, dict), f"{mode} did not return a JSON object")
        differences = sorted(k for k in set(values) | set(expected) if values.get(k) != expected.get(k))
        require(values == expected, f"{mode} differs from the V20 profile for {differences}")

    for missing in GAME_FILES:
        incomplete = scratch / f"Missing {missing}"
        incomplete.mkdir()
        for name in GAME_FILES:
            if name != missing:
                (incomplete / name).touch()
        invoke("--check", folder=incomplete, reject=True)
    invoke("--check", install=scratch / "Missing WinMac", reject=True)
    invoke("--check")
    require(not support.exists(), "A read-only check created the support directory")

    invoke("--prepare")
    products = verify_products(app, engine, support / "metal")
    saved = {"game": str(game), "engine": str(engine)}
    require(json.loads((support / "paths.json").read_bytes()) == saved, "Incorrect saved paths")
    for name in DATA_DIRS:
        folder = session / name
        require(folder.resolve() == folder and folder.is_dir() and not any(folder.iterdir()),
                f"Expected an empty private directory for {name}")

    # Repeated setup must preserve generated data and preferences.
    sentinels = {}
    for name in [f"{sub}/example" for sub in DATA_DIRS] + ["Saves/controls.ini", "Saves/7952987A/settings.ini"]:
        file = session / name
        with file.open("xb") as handle:
            handle.write(b"# temporary V20 test marker\n")
        sentinels[file] = fingerprint(file)
    paths_before = fingerprint(support / "paths.json")
    invoke("--check")
    require(fingerprint(support / "paths.json") == paths_before, "Check modified the saved paths")
    invoke("--prepare")
    require(verify_products(app, engine, support / "metal") == products, "Replaced an identical build")
    require(all(fingerprint(p) == value for p, value in sentinels.items()), "User data changed")
    require(json.loads((support / "paths.json").read_bytes()) == saved, "Lost saved paths")

    redirected, outside = scratch / "Redirected", scratch / "Untouched"
    redirected.mkdir()
    outside.mkdir()
    (redirected / "session").symlink_to(outside, target_is_directory=True)
    invoke("--prepare", destination=redirected, reject=True)
    require(not any(outside.iterdir()), "Setup followed a redirected session directory")
    require({p.name: fingerprint(p) for p in game.iterdir()} == originals, "Game fixture changed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path, help="Path to the packaged macOS .app")
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE, help="Local WinMac-1.3 folder")
    args = parser.parse_args()
    app = args.app.expanduser().resolve(strict=True)
    engine = args.engine.expanduser().resolve(strict=True)
    require(app.suffix == ".app" and app.is_dir(), "Expected a macOS .app directory")
    with tempfile.TemporaryDirectory(prefix="V20 测试 ") as temp:
        smoke_test(app, engine, Path(temp).resolve())
    print("V20 passed offline checks for 101 settings, seven runtime files and isolated user data.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
        sys.exit(f"V20 smoke test failed: {exc}")

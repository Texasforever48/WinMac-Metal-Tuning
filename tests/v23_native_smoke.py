#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline smoke test for the packaged V23 app using empty temporary game files."""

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

    values = json.loads((REPO / "app/profile.json").read_bytes())
    require(len(values) == 92, "Unexpected number of fixed V23 settings")
    require(all("/" not in value and "\\" not in value for value in values.values()),
            "Machine-specific path in the portable preset")
    test_only = {"WINMAC_NATIVE_SAMPLE", "WINMAC_METAL_GPU_TIMES", "WINMAC_RT_DUP_METRICS",
                 "WINMAC_NATIVE_GPU_PROBE", "WINMAC_METAL_CPU_TIMES", "WINMAC_NATIVE_SHADOW_LIFT",
                 "WINMAC_CLAMP_MATH"}
    require(test_only.isdisjoint(values), "Diagnostic or experimental switch in the V23 preset")
    defaults = dict(WINMAC_FRAME_HZ="24", WINMAC_FRAME_RATE="24", WINMAC_OUTPUT="1920x1080",
                    WINMAC_RENDER_SIZE="1920x1080", WINMAC_NATIVE_AA="1", WINMAC_METAL4_CMD="1",
                    RAYS="1", WINMAC_PREWARM="0")
    require(defaults.items() <= values.items(), "Unexpected V23 gameplay defaults")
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
    require(len(values) == 101, "V23 profile contains a path override")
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
    executable = app / "Contents/MacOS/WinMacV23"
    require(executable.is_file() and os.access(executable, os.X_OK), "Missing WinMacV23 executable")
    fixtures, support = scratch / "测试 游戏", scratch / "V23 运行目录"
    session = support / "session"
    env = {"HOME": str(scratch), "TMPDIR": str(scratch) + "/", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}

    def fixture(folder, missing=None):
        folder.mkdir(parents=True)
        for name in GAME_FILES:
            if name != missing:
                (folder / name).touch()
        return folder

    def snapshot():
        entries = {}
        for p in fixtures.rglob("*"):
            info = p.lstat()
            entries[p] = info.st_ino, info.st_mode, info.st_size, info.st_mtime_ns
        return entries

    game = fixture(fixtures / "原位置/Game")
    # An incomplete parent should still resolve to its complete Game subdirectory.
    parent = fixture(fixtures / "新位置", "shaders.rpf")
    moved = fixture(parent / "Game")
    invalid = [fixture(fixtures / f"Missing {name}", name) for name in GAME_FILES]
    originals = snapshot()

    def invoke(mode, *, folder=game, resolved=game, install=engine, destination=support, reject=False):
        require(mode in ("--check", "--prepare"), "Only offline operations are supported")
        require(scratch in destination.resolve().parents, "Output must stay inside this test")
        result = subprocess.run(
            [executable, mode, "--game", folder, "--engine", install, "--support", destination],
            cwd=scratch, env=env, stdin=subprocess.DEVNULL, capture_output=True, encoding="utf-8", timeout=45)
        require(snapshot() == originals, f"{mode} changed a game fixture")
        if reject:
            require(result.returncode > 0, f"{mode} failed to reject invalid input cleanly")
            return
        require(result.returncode == 0, f"{mode} failed: {result.stderr.strip()}")
        values = json.loads(result.stdout)
        require(isinstance(values, dict), f"{mode} did not return a JSON object")
        expected = expected_profile(install, resolved, destination)
        differences = sorted(k for k in set(values) | set(expected) if values.get(k) != expected.get(k))
        require(values == expected, f"{mode} differs from the V23 profile for {differences}")

    for incomplete in invalid:
        invoke("--check", folder=incomplete, reject=True)
    invoke("--check", install=scratch / "Missing WinMac", reject=True)
    invoke("--check")
    invoke("--check", folder=game.parent)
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
            handle.write(b"# temporary V23 test marker\n")
        sentinels[file] = fingerprint(file)
    paths = support / "paths.json"
    paths_before = fingerprint(paths)
    invoke("--check", folder=moved.parent, resolved=moved)
    invoke("--prepare", folder=invalid[0], reject=True)
    require(fingerprint(paths) == paths_before, "Preview or invalid selection modified saved paths")
    invoke("--prepare", folder=moved.parent, resolved=moved)
    saved["game"] = str(moved)
    require(json.loads(paths.read_bytes()) == saved, "New selection did not save the resolved Game path")
    invoke("--prepare", folder=moved, resolved=moved)
    require(verify_products(app, engine, support / "metal") == products, "Replaced an identical build")
    require(all(fingerprint(p) == value for p, value in sentinels.items()), "User data changed")
    require(json.loads(paths.read_bytes()) == saved, "Lost saved paths")

    redirected, outside = scratch / "Redirected", scratch / "Untouched"
    redirected.mkdir()
    outside.mkdir()
    (redirected / "session").symlink_to(outside, target_is_directory=True)
    invoke("--prepare", destination=redirected, reject=True)
    require(not any(outside.iterdir()), "Setup followed a redirected session directory")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path, help="Path to the packaged macOS .app")
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE, help="Local WinMac-1.3 folder")
    args = parser.parse_args()
    app = args.app.expanduser().resolve(strict=True)
    engine = args.engine.expanduser().resolve(strict=True)
    require(app.suffix == ".app" and app.is_dir(), "Expected a macOS .app directory")
    with tempfile.TemporaryDirectory(prefix="V23 测试 ") as temp:
        smoke_test(app, engine, Path(temp).resolve())
    print("V23 passed offline checks for folder selection, 101 settings, seven runtime files and isolated user data.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
        sys.exit(f"V23 smoke test failed: {exc}")

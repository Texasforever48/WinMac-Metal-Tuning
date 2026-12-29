#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a self-contained launcher ZIP. Does not read a game, engine or user session."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import struct
import sys
import tempfile
import zipfile

BASE = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(BASE / "build"))
import rebuild

NAME = "WinMac V24"
ARCHIVE = "WinMac-V24-macOS-arm64.zip"
PLIST = dict(
    CFBundleName=NAME, CFBundleDisplayName=NAME, CFBundleExecutable="WinMacV24",
    CFBundleIdentifier="io.github.texasforever48.winmac-v24", CFBundlePackageType="APPL",
    CFBundleVersion="24", CFBundleShortVersionString="24.0", CFBundleIconFile="WinMac.icns",
    CFBundleDevelopmentRegion="en", CFBundleLocalizations=["en", "zh-Hans", "zh-Hant"],
    LSApplicationCategoryType="public.app-category.utilities", LSMinimumSystemVersion="26.4",
    LSUIElement=True, NSHighResolutionCapable=True,
    NSHumanReadableCopyright="V24 · 2026 Texasforever48 and upstream contributors · GPL-3.0-or-later",
    NSDownloadsFolderUsageDescription="Read the game folder you selected in Downloads.",
    NSDocumentsFolderUsageDescription="Read the game or WinMac folder you selected in Documents.",
    NSDesktopFolderUsageDescription="Read the game or WinMac folder you selected on the Desktop.",
    NSRemovableVolumesUsageDescription="Read the game or WinMac folder on the drive you selected.",
)
HELPERS = ("gpu-family", "winmac-family.h", "x86_64-unix/dualsense-volume",
           "x86_64-unix/winmac-msc-worker", "x86_64-windows/winmac_metal.dll")


def command(*args):
    subprocess.run(args, cwd=BASE, check=True, env=rebuild.ENV)


SWIFT = ("app/Hardware.swift","app/Runtime.swift","app/Provision.swift","app/Setup.swift",
         "app/Warmup.swift","app/main.swift")
PUBLIC = ("LICENSE","README.md","Start Here.txt","notices/NOTICE","notices/NOTICE-Silvex","notices/CHANGES.md",
          "app/README.md","app/profile.json","app/engine-pins.json","build/package.py","build/rebuild.py",
          "build/Icon.swift","build/winmac-inputs.json","patches/README.md","patches/manifest.json",
          "patches/render.patch","bridge-src/README.md","bridge-src/winmac-family.h",
          "tests/verify_install.py")


def source_archive(file):
    changes = json.loads((BASE / "patches/manifest.json").read_bytes())
    original = json.loads((BASE / "build/winmac-inputs.json").read_bytes())
    sources = {**changes["sources"], **{k:v for k,v in original.items() if k.startswith("tools/")}}
    if len(changes["sources"]) != 25 or rebuild.digest(BASE/"patches/render.patch") != changes["patch"]:
        raise ValueError("Check the rendering patch")
    if rebuild.digest(BASE/"bridge-src/winmac-family.h") != original["target/metal/winmac-family.h"]:
        raise ValueError("Unexpected GPU-family header")
    for name, expected in sources.items():
        if rebuild.digest(BASE/"bridge-src"/name) != expected:
            raise ValueError("Bridge source mismatch: " + name)
    files = sorted(list(PUBLIC) + list(SWIFT) + ["bridge-src/" + key for key in sources])
    with zipfile.ZipFile(file, "x") as out:
        for name in files:
            path = BASE / name
            if not path.is_file() or path.resolve() != path or not path.is_relative_to(BASE):
                raise ValueError(name)
            data = path.read_bytes()
            data.decode("utf-8")
            if str(BASE).encode() in data or str(Path.home()).encode() in data:
                raise ValueError("Local file path in " + name)
            add_file(out, "WinMac-V24-Source/" + name, data)


def add_file(bundle, name, data, executable=False):
    item = zipfile.ZipInfo(name, (2026, 12, 28, 0, 0, 0))
    item.create_system = 3
    item.external_attr = (0o100755 if executable else 0o100644) << 16
    bundle.writestr(item, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=7)


def make_icon(iconset, output):
    def chunk(key, payload):
        return key.encode() + struct.pack(">I", 8+len(payload)) + payload
    body = b""
    for side, a, b in [(16,"icp4","ic11"),(32,"icp5","ic12"),(128,"ic07","ic13"),
                       (256,"ic08","ic14"),(512,"ic09","ic10")]:
        for field, suffix, scale in ((a, "", 1), (b, "@2x", 2)):
            data = (iconset / f"icon_{side}x{side}{suffix}.png").read_bytes()
            if struct.unpack(">II", data[16:24]) != (side*scale,)*2:
                raise ValueError("Icon dimensions")
            body += chunk(field, data)
    output.write_bytes(chunk("icns", body))


def package(work, verify, cached=None):
    metal = cached or rebuild.compile_bridges(work, verify)
    if cached:
        for arch, name in rebuild.LIBS.items():
            if rebuild.digest(metal / name) != rebuild.REFERENCE[arch]:
                raise ValueError("Wrong V24 library")
            command("/usr/bin/codesign","--verify","--strict",metal / name)
    package = work / (NAME + ".app")
    contents = package / "Contents"
    frameworks, resources, executable = (contents / k for k in ("Frameworks", "Resources", "MacOS"))
    for directory in (frameworks, resources, executable):
        directory.mkdir(parents=True)
    (contents / "Info.plist").write_bytes(plistlib.dumps(PLIST))
    shutil.copyfile(BASE / "LICENSE", resources / "LICENSE")
    for name in ("NOTICE", "NOTICE-Silvex", "CHANGES.md"):
        shutil.copyfile(BASE / "notices" / name, resources / name)
    shutil.copyfile(BASE / "app/profile.json", resources / "profile.json")
    shutil.copyfile(BASE / "app/engine-pins.json", resources / "engine-pins.json")
    local = json.loads((BASE / "build/winmac-inputs.json").read_bytes())
    hashes = {name: local["target/metal/" + name] for name in HELPERS}
    hashes["profile.json"] = rebuild.digest(resources / "profile.json")
    for name in rebuild.LIBS.values():
        file = frameworks / Path(name).name
        shutil.copyfile(metal / name, file)
        file.chmod(0o755)
        hashes[name] = rebuild.digest(file)
    (resources / "manifest.json").write_text(json.dumps(hashes, sort_keys=True, indent=2) + "\n")
    swift = ["/usr/bin/swiftc", "-swift-version", "5", "-j", "1", "-whole-module-optimization", "-num-threads", "1", "-Osize", "-target", "arm64-apple-macosx26.4",
             "-module-cache-path", work / "swift-cache", "-file-prefix-map", str(BASE) + "=."]
    iconset = work / "WinMac.iconset"
    iconset.mkdir()
    command(*swift, "build/Icon.swift", "-o", work / "icon")
    command(work / "icon", iconset)
    make_icon(iconset, resources / "WinMac.icns")
    command(*swift, *SWIFT, "-o", executable / "WinMacV24")
    source_archive(resources / "Source.zip")
    command("/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none", package)
    command("/usr/bin/codesign", "--verify", "--strict", "--deep", package)
    return package


def archive(app, output):
    # Only regular files built above. No resource forks, host paths or Finder metadata.
    with zipfile.ZipFile(output, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as bundle:
        add_file(bundle, "Start Here.txt", (BASE / "Start Here.txt").read_bytes())
        for path in sorted(app.rglob("*")):
            if path.is_symlink():
                raise ValueError("Unexpected symlink")
            if path.is_dir():
                continue
            data = path.read_bytes()
            if b"/" + b"Users/" in data or b"/private" + b"/var/folders/" in data or str(BASE).encode() in data:
                raise ValueError(f"Unexpected host path in {path.name}")
            name = path.relative_to(app.parent).as_posix()
            add_file(bundle, name, data, path.parent.name in ("MacOS", "Frameworks"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="New directory for the app and ZIP")
    parser.add_argument("--verify-reference", action="store_true", help="Check the original V24 bridge hashes")
    parser.add_argument("--verified-metal", type=Path, help="Reuse an exact match of both V24 reference libraries.")
    args = parser.parse_args()
    if os.path.lexists(args.output):
        parser.error("Choose a new output directory.")
    out = args.output.resolve()
    if any((p / ".winmac-root").exists() or (p / "game_scarlett_master.exe").exists() for p in out.parents):
        parser.error("Build outside the engine and game.")
    rebuild.toolchain()
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent, prefix=".package-") as tmp:
        work = Path(tmp)
        app = package(work, args.verify_reference, args.verified_metal.resolve() if args.verified_metal else None)
        finish = work / "finished"
        finish.mkdir()
        archive(app, finish / ARCHIVE)
        app.rename(finish / app.name)
        finish.rename(out)
    print(f"Packaged {out / ARCHIVE}")


if __name__ == "__main__":
    main()

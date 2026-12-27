#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a self-contained launcher ZIP. Does not read a game, engine or user session."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import zipfile

BASE = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(BASE / "build"))
import rebuild

NAME = "WinMac V20"
ARCHIVE = "WinMac-V20-macOS-arm64.zip"
PLIST = dict(
    CFBundleName=NAME, CFBundleDisplayName=NAME, CFBundleExecutable="WinMacV20",
    CFBundleIdentifier="io.github.texasforever48.winmac-v20", CFBundlePackageType="APPL",
    CFBundleVersion="20", CFBundleShortVersionString="20.0", CFBundleIconFile="WinMac.icns",
    CFBundleDevelopmentRegion="en", CFBundleLocalizations=["en", "zh-Hans", "zh-Hant"],
    LSApplicationCategoryType="public.app-category.utilities", LSMinimumSystemVersion="26.4",
    LSUIElement=True, NSHighResolutionCapable=True,
    NSHumanReadableCopyright="V20 · 2026 Texasforever48 and upstream contributors · GPL-3.0-or-later",
    NSDownloadsFolderUsageDescription="Read the game folder you selected in Downloads.",
    NSDocumentsFolderUsageDescription="Read the game or WinMac folder you selected in Documents.",
    NSDesktopFolderUsageDescription="Read the game or WinMac folder you selected on the Desktop.",
    NSRemovableVolumesUsageDescription="Read the game or WinMac folder on the drive you selected.",
)
HELPERS = ("gpu-family", "winmac-family.h", "x86_64-unix/dualsense-volume",
           "x86_64-unix/winmac-msc-worker", "x86_64-windows/winmac_metal.dll")


def command(*args):
    subprocess.run(args, cwd=BASE, check=True, env=rebuild.ENV)


def package(work, verify):
    metal = rebuild.compile_bridges(work, verify)
    package = work / (NAME + ".app")
    contents = package / "Contents"
    frameworks, resources, executable = (contents / k for k in ("Frameworks", "Resources", "MacOS"))
    for directory in (frameworks, resources, executable):
        directory.mkdir(parents=True)
    (contents / "Info.plist").write_bytes(plistlib.dumps(PLIST))
    shutil.copyfile(BASE / "LICENSE", resources / "LICENSE")
    for name in ("NOTICE", "NOTICE-Silvex", "CHANGES.md"):
        shutil.copyfile(BASE / "notices" / name, resources / name)
    shutil.copyfile(BASE / "launcher/profile.json", resources / "profile.json")
    local = json.loads((BASE / "build/winmac-inputs.json").read_bytes())
    hashes = {name: local["target/metal/" + name] for name in HELPERS}
    hashes["profile.json"] = rebuild.digest(resources / "profile.json")
    for name in rebuild.LIBS.values():
        file = frameworks / Path(name).name
        shutil.copyfile(metal / name, file)
        file.chmod(0o755)
        hashes[name] = rebuild.digest(file)
    (resources / "manifest.json").write_text(json.dumps(hashes, sort_keys=True, indent=2) + "\n")
    swift = ["/usr/bin/swiftc", "-swift-version", "5", "-O", "-target", "arm64-apple-macosx26.4",
             "-module-cache-path", work / "swift-cache", "-file-prefix-map", str(BASE) + "=."]
    iconset = work / "WinMac.iconset"
    iconset.mkdir()
    command(*swift, "build/Icon.swift", "-o", work / "icon")
    command(work / "icon", iconset)
    command("/usr/bin/iconutil", "-c", "icns", "-o", resources / "WinMac.icns", iconset)
    command(*swift, "app/Runtime.swift", "app/Warmup.swift", "app/main.swift", "-o", executable / "WinMacV20")
    command("/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none", package)
    command("/usr/bin/codesign", "--verify", "--strict", "--deep", package)
    return package


def archive(app, output):
    # Only regular files built above. No resource forks, host paths or Finder metadata.
    with zipfile.ZipFile(output, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as bundle:
        for path in sorted(app.rglob("*")):
            if path.is_symlink():
                raise ValueError("Unexpected symlink")
            if path.is_dir():
                continue
            data = path.read_bytes()
            if b"/Users/" in data or b"/private/var/folders/" in data or str(BASE).encode() in data:
                raise ValueError(f"Unexpected host path in {path.name}")
            name = path.relative_to(app.parent).as_posix()
            item = zipfile.ZipInfo(name, (2026, 12, 27, 0, 0, 0))
            item.create_system = 3
            item.external_attr = (0o100755 if path.parent.name in ("MacOS", "Frameworks") else 0o100644) << 16
            bundle.writestr(item, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)
    digest = hashlib.sha256(output.read_bytes()).hexdigest()
    output.with_suffix(".zip.sha256").write_text(f"{digest}  {output.name}\n")
    print(digest, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="New directory for app, ZIP and checksum")
    parser.add_argument("--verify-reference", action="store_true", help="Check the original V20 bridge hashes")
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
        app = package(work, args.verify_reference)
        finish = work / "finished"
        finish.mkdir()
        archive(app, finish / ARCHIVE)
        app.rename(finish / app.name)
        finish.rename(out)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the two V24 Metal libraries from bridge-src with Apple Command Line Tools."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve()
SOURCE = HERE.parents[1] / "bridge-src"
BRIDGE = "tools/macos/metal-bridge.sh"
LIBS = {"x86_64": "x86_64-unix/winmac_metal.so", "arm64": "arm64-unix/winmac_metal.dylib"}
# The ad-hoc signatures and Mach-O contents can change with a different SDK or compiler.
REFERENCE = {
    "x86_64": "0bca5e7a47be6d9d70563345f3943db01163a40863ca02d1f9973e78c2ebecfb",
    "arm64": "1070d31296e133339fcb426869de8e01cbcaf10c47e378cb9314b53093b380b0",
}
FRAMEWORKS = ("IOKit", "CoreAudio", "GameController", "CoreHaptics", "Metal", "MetalFX",
              "QuartzCore", "Foundation", "AppKit")
# Ignore unrelated include paths and linker flags in the user's shell.
ENV = {k: os.environ[k] for k in ("HOME", "TMPDIR", "DEVELOPER_DIR") if k in os.environ}
ENV["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def toolchain():
    if sys.platform != "darwin":
        raise ValueError("Building V24 requires macOS and Apple Command Line Tools.")
    sdk = subprocess.check_output(["/usr/bin/xcrun", "--no-cache", "--sdk", "macosx",
                                   "--show-sdk-version"], env=ENV, text=True).strip()
    if int(sdk.split(".")[0]) < 26:
        raise ValueError("Metal 4 requires a macOS 26 or newer SDK.")
    clang = subprocess.check_output(["/usr/bin/clang", "--version"], env=ENV, text=True)
    return sdk, clang.splitlines()[0]


def compile_library(work, arch, name):
    bridge = Path("tools/metal/bridge")
    binary = work / "metal" / name
    binary.parent.mkdir(parents=True)
    flags = ["/usr/bin/clang", "-include", "winmac-family.h", "-arch", arch,
             "-mmacosx-version-min=15.0", "-O2", "-fobjc-arc", "-fvisibility=hidden",
             "-iquote", bridge, "-iquote", bridge.parent / "frame-replay", "-I", bridge,
             "-I", ".", "-Wall", "-Wno-unused-function", "-DWM_USB_AUDIO_TRIAL"]
    subprocess.run(flags + ["-dynamiclib", "-install_name", "@rpath/" + binary.name, "-o",
                            binary, bridge / "dualsense.m", work / "bridge.m"] +
                   [arg for fw in FRAMEWORKS for arg in ("-framework", fw)], cwd=SOURCE, env=ENV, check=True)
    subprocess.run(["/usr/bin/codesign", "-s", "-", "-f", binary], env=ENV, check=True)
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", binary], env=ENV, check=True)
    symbols = subprocess.check_output(["/usr/bin/nm", "-gU", binary], env=ENV)
    if b"___wine_unix_call_funcs" not in symbols:
        raise ValueError(f"Missing Wine entry points in {arch}.")
    return digest(binary)


def compile_bridges(work, verify_reference=False):
    # This shell file stores Objective-C in a here document. Never run the script.
    source = (SOURCE / BRIDGE).read_bytes()
    start = source.index(b"<<'OBJC'\n") + len(b"<<'OBJC'\n")
    (work / "bridge.m").write_bytes(source[start:source.index(b"\nOBJC\n", start) + 1])
    for arch, name in LIBS.items():
        sha = compile_library(work, arch, name)
        print(f"Built {arch} Metal bridge.", flush=True)
        if verify_reference and sha != REFERENCE[arch]:
            raise ValueError(f"{arch} SHA-256 differs from V24. Check your toolchain and sources.")
    return work / "metal"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path, help="New directory for the two bridge libraries.")
    parser.add_argument("--verify-reference", action="store_true",
                        help="Require byte-for-byte agreement with the published V24 libraries.")
    args = parser.parse_args()
    os.umask(0o077)
    output = args.output.expanduser()
    if os.path.lexists(output):
        raise ValueError("Choose a new output directory.")
    output = output.resolve()
    if SOURCE in output.parents or any((p / ".winmac-root").exists() or
                                      (p / ".silvex-prebuilt").exists() for p in output.parents):
        raise ValueError("Build outside the source and engine directories.")
    sdk, compiler = toolchain()
    print(f"{compiler}, macOS SDK {sdk}", flush=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".v24-") as tmp:
        new = compile_bridges(Path(tmp), args.verify_reference)
        new.rename(output)
    print(f"V24 libraries ready in {output}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"V24 rebuild failed: {error}")

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check a real local installation and game directory. No Wine, gameplay or shader compilation."""
import argparse
from pathlib import Path
import hashlib
import json
import subprocess
import tempfile

args = argparse.ArgumentParser(description=__doc__)
args.add_argument("app", type=Path)
args.add_argument("game", type=Path)
args.add_argument("--silvex", type=Path, default=Path("/Applications/Silvex.app"))
args.add_argument("--engine", type=Path, default=Path.home()/"Library/Application Support/Silvex/Engines/WinMac-1.3")
options = args.parse_args()
app = options.app.expanduser().resolve(strict=True)
exe = app / "Contents/MacOS/WinMacV24"
resources = app / "Contents/Resources"

def run(*args):
    if args[0] not in ("--stage-runtime","--check","--prepare"):
        raise ValueError("Offline modes only")
    return subprocess.check_output([exe, *args], stdin=subprocess.DEVNULL, timeout=180, text=True)

def verify(condition, label):
    if not condition:
        raise ValueError(label)

subprocess.run(["/usr/bin/codesign","--verify","--deep","--strict",app],check=True)
with tempfile.TemporaryDirectory(prefix="V24 Local ") as folder:
    tmp = Path(folder).resolve()
    engine, support = tmp / "Private engine", tmp / "Application data"
    run("--stage-runtime","--silvex",options.silvex.expanduser(),"--engine",options.engine.expanduser(),"--support",engine)
    for path in engine.rglob("*"):
        if path.is_symlink():
            verify(path.resolve(strict=True).is_relative_to(engine),"Engine reference outside private folder")
    paths = ("--game",options.game.expanduser(),"--engine",engine,"--support",support)
    settings = json.loads(run("--check",*paths))
    verify(not support.exists(),"Directory written by read-only check")
    verify(settings == json.loads(run("--prepare",*paths)),"Settings changed on preparation")
    base = json.loads((resources/"profile.json").read_bytes())
    verify(len(settings)==101 and base.items() <= settings.items(), "Wrong base environment")
    verify((engine/"target"/settings["BRIDGE_DIR"]).resolve() == support/"metal","Bridge not isolated")
    verify(not (engine/"target/wineprefix-play").exists(),"Unexpected prefix")
    verify(not any(f.is_file() for f in (support/"session").rglob("*")),"Session not empty")
    for name,sha in json.loads((resources/"manifest.json").read_bytes()).items():
        if name == "profile.json": continue
        verify(hashlib.sha256((support/"metal"/name).read_bytes()).hexdigest()==sha,"Changed component")
print("Real local import, base settings and isolated staging passed.")

#!/usr/bin/env python3
"""Build a self-contained desktop executable with PyInstaller on the target OS."""

import os
from pathlib import Path

import PyInstaller.__main__


root = Path(__file__).resolve().parent.parent
version = (root / "VERSION").read_text().strip()
output = root / "build" / "hub"
suffix = "windows" if os.name == "nt" else "linux"
PyInstaller.__main__.run([
    "--noconfirm", "--onefile", "--name", f"Hikari-Hub-{version}-{suffix}",
    "--add-data", f"{root / 'VERSION'}{os.pathsep}.",
    "--collect-all", "imageio_ffmpeg", "--collect-data", "certifi",
    "--distpath", str(output), "--workpath", str(root / "build/hub-work"),
    "--specpath", str(root / "build/hub-work"), str(root / "tools/hub_desktop.py"),
])

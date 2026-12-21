import argparse
import os
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZIP_STORED, ZipFile


parser = argparse.ArgumentParser(description="Package the SOTR Native Decky plugin.")
parser.add_argument("appimage", type=Path, help="Built x86-64 installer AppImage")
installer = parser.parse_args().appimage
if not installer.is_file() or not os.access(installer, os.X_OK):
    parser.error("Expected an executable installer AppImage")

output = Path("SOTR-Native-Decky.zip")
with ZipFile(output, "w", compression=ZIP_DEFLATED) as archive:
    for name in ("package.json", "plugin.json", "main.py", "dist/index.js", "dist/index.js.map"):
        archive.write(name, f"sotr-native/{name}")
    archive.write("node_modules/@decky/api/LICENSE", "sotr-native/LICENSE-decky-api")
    archive.write(installer, "sotr-native/bin/SOTR-Native-Installer-x86_64.AppImage", ZIP_STORED)
print(output.resolve())

#!/usr/bin/env python3
"""Download the Qt 6.10.2 MinGW runtime, headers and import libraries for cross builds."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import xml.etree.ElementTree as ET

DEST = Path(__file__).resolve().parents[1] / "build" / "tools"
BASE = "https://download.qt.io/online/qtsdkrepository/windows_x86/"
PACKAGES = {
    "desktop/qt6_6102/qt6_6102": "qt.qt6.6102.win64_mingw",
    "extensions/qtpdf/6102/mingw": "extensions.qtpdf.6102.win64_mingw",
}


def get(url):
    return subprocess.check_output(["curl", "-fsSL", "--retry", "3", url])


def main():
    DEST.mkdir(parents=True, exist_ok=True)
    seven = shutil.which("7z") or shutil.which("7zz") or DEST/"usr/lib/7zip/7z"
    for folder, package in PACKAGES.items():
        url = BASE + folder + "/"
        root = ET.fromstring(get(url+"Updates.xml"))
        node = next(p for p in root.findall("PackageUpdate") if p.findtext("Name") == package)
        for archive in node.findtext("DownloadableArchives").split(", "):
            if not archive.startswith(("qtbase-", "qtpdf-", "MinGW-", "qttranslations-", "d3dcompiler")):
                continue
            full = url + package + "/" + node.findtext("Version") + archive
            file = DEST / archive
            expected = get(full+".sha1").decode().split()[0]
            if not file.exists() or hashlib.sha1(file.read_bytes()).hexdigest() != expected:
                data = get(full)
                if hashlib.sha1(data).hexdigest() != expected:
                    raise RuntimeError(f"Checksum mismatch: {archive}")
                file.write_bytes(data)
            subprocess.run([seven, "x", "-y", file, "-o"+str(DEST/"qt")], check=True)


if __name__ == "__main__":
    main()

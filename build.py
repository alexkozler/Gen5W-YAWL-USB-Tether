#!/usr/bin/env python3
"""Build the standalone NEMESIS package and the installer USB archive."""
import argparse
from configparser import ConfigParser
import os
from pathlib import Path
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile


ROOT = Path(__file__).resolve().parent
BUILD = ROOT / "build"
NATIVE = BUILD / "linux"
DIST = ROOT / "dist"
PACKAGE = ROOT / "package"
IMAGE = "nemesis-usb-tether-build"


def run(*args):
    subprocess.run(args, check=True)


def archive_file(archive, file, name):
    content = file.read_bytes()
    if file.suffix == ".sh" or file.name == "NEMESIS.data":
        content = content.replace(b"\r\n", b"\n")
    archive.writestr(name, content)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package-only", action="store_true", help="use existing build/linux binaries")
    args = parser.parse_args()
    if not args.package_only:
        BUILD.mkdir(exist_ok=True)
        run("docker", "build", "-t", IMAGE, "-f", str(ROOT / "tools/Dockerfile"),
            str(ROOT / "tools"))
        run("docker", "run", "--rm", "-v", f"{ROOT}:/work", IMAGE,
            "sh", "/work/tools/build-native.sh")

    descriptor = ConfigParser(interpolation=None)
    descriptor.read(PACKAGE / "NEMESIS.data", encoding="utf-8")
    version = descriptor["nemesis"]["package-version"]
    name = descriptor["nemesis"]["id"]
    binaries = [NATIVE / "bin" / binary for binary in ("usb-tether", "udhcpc", "usbmuxd")]
    for binary in binaries:
        with binary.open("rb") as file:
            elf = file.read(20)
        if elf[:6] != b"\x7fELF\x01\x01" or elf[18:20] != b"\x28\x00":
            raise SystemExit(f"{binary} is not a 32-bit ARM Linux ELF")

    DIST.mkdir(exist_ok=True)
    standalone = DIST / f"{name}-{version}.zip"
    installer = DIST / f"YAWL-USB-Tether-{version}-USB.zip"
    with ZipFile(standalone.with_suffix(".tmp"), "w", ZIP_DEFLATED) as archive:
        for file in sorted(PACKAGE.rglob("*")):
            if file.is_file():
                archive_file(archive, file, file.relative_to(PACKAGE).as_posix())
        for binary in binaries:
            archive.write(binary, f"bin/{binary.name}")
        for notice in sorted((NATIVE / "notices").iterdir()):
            archive.write(notice, f"licenses/{notice.name}")
        for notice in ("LICENSE", "THIRD-PARTY.md"):
            archive_file(archive, ROOT / notice, notice)
    os.replace(standalone.with_suffix(".tmp"), standalone)
    with ZipFile(installer.with_suffix(".tmp"), "w", ZIP_DEFLATED) as archive:
        path = f"packages/{standalone.name}"
        archive.writestr("NEMESIS.data", f"[nemesis]\nversion=1.0\ntype=install\npath={path}\n")
        archive.write(standalone, path)
    os.replace(installer.with_suffix(".tmp"), installer)
    print(standalone)
    print(installer)


if __name__ == "__main__":
    main()

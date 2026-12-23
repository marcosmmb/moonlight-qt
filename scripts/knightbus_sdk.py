"""Prepare the pinned KnightBus headers, runtime and notices in a qmake build."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import urllib.request
import zipfile

VERSION = "v0.2.0-rc.1"
BASE = f"https://github.com/marcosmmb/knightbus/releases/download/{VERSION}"
DOWNLOAD_TIMEOUT = 120
# Pin the archive itself, independently of the checksums shipped inside it.
PACKAGES = {
    "macos-arm64": ("aarch64-apple-darwin", "59a17a515ba737711fcb5d6e65f28edaa753dc7e230702071dde01827f515ab9"),
    "macos-x64": ("x86_64-apple-darwin", "a61ddea5a4dc8ee4046a4957e9fea6f4060b15a5a906b67cac1cf8e96b13f60d"),
    "windows-x64": ("x86_64-pc-windows-msvc", "36492e6c161cb630a80134401162ddde62ed18730e88c7cc9275603091388e24"),
    "linux-x64": ("x86_64-unknown-linux-gnu", "67a3f966406bab28c09d8e4dfdb77427c403c610cdf930a4ce8b6409c6f5d374"),
}
LIBRARIES = {"macos": "libknightbus.dylib", "windows": "knightbus.dll", "linux": "libknightbus.so"}
HEADERS = ("include/knightbus.h", "include/knightbus.hpp")


def download(cache, platform, directory):
    name = f"knightbus-sdk-{platform}.zip"
    archive = cache / name
    if not archive.exists():
        with urllib.request.urlopen(f"{BASE}/{name}", timeout=DOWNLOAD_TIMEOUT) as response:
            data = response.read()
    else:
        data = archive.read_bytes()
    if hashlib.sha256(data).hexdigest() != PACKAGES[platform][1]:
        raise ValueError(f"Bad SHA-256 for {name}. Remove {archive} and retry.")
    if not archive.exists():
        archive.write_bytes(data)
    # Extract the exact bytes that passed verification, even if another build
    # replaces the cache entry after the check.
    with zipfile.ZipFile(io.BytesIO(data)) as sdk:
        sdk.extractall(directory)


def copy(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.is_file() or source.read_bytes() != target.read_bytes():
        shutil.copyfile(source, target)


def prepare(output, platforms, local=None):
    universal = len(platforms) > 1
    if universal and (local or set(platforms) != {"macos-arm64", "macos-x64"}):
        raise ValueError("Universal builds require both published macOS SDKs")
    cache = output / VERSION
    cache.mkdir(parents=True, exist_ok=True)
    library = "lib/" + LIBRARIES[platforms[0].split("-")[0]]
    with tempfile.TemporaryDirectory(dir=output) as temp:
        libraries = []
        for platform in platforms:
            sdk = local or Path(temp) / platform
            if not local:
                download(cache, platform, sdk)
            manifest = json.loads((sdk / "release.json").read_bytes())
            if (manifest["component"] != "sdk" or manifest["target"] != PACKAGES[platform][0]
                    or (not local and manifest["version"] != VERSION)):
                raise ValueError(f"Expected a KnightBus SDK for {platform}")
            checksums = (sdk / "SHA256SUMS").read_text(encoding="utf-8").splitlines()
            for name in (*HEADERS, library):
                digest = hashlib.sha256((sdk / name).read_bytes()).hexdigest()
                if f"{digest}  {name}" not in checksums:
                    raise ValueError(f"KnightBus SDK checksum mismatch for {name}")
            for header in HEADERS:
                if libraries and (sdk / header).read_bytes() != (output / header).read_bytes():
                    raise ValueError("Universal SDK headers disagree")
                copy(sdk / header, output / header)
            libraries.append(sdk / library)
            notices = output / "KnightBus" / platform
            for name in ("LICENSE", "THIRD-PARTY-NOTICES.txt", "release.json"):
                copy(sdk / name, notices / name)
            for folder in ("licenses", "sources"):
                for path in (sdk / folder).rglob("*"):
                    if path.is_file():
                        copy(path, notices / path.relative_to(sdk))
        if universal:
            merged = Path(temp) / "libknightbus.dylib"
            subprocess.run(["lipo", "-create", *libraries, "-output", merged], check=True)
            subprocess.run(["codesign", "--verify", "--all-architectures", merged], check=True)
            copy(merged, output / library)
        else:
            copy(libraries[0], output / library)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("platforms", choices=PACKAGES, nargs="+")
    args = parser.parse_args()
    override = os.environ.get("KNIGHTBUS_SDK_DIR")
    prepare(args.output, args.platforms, Path(override) if override else None)

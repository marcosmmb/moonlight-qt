"""Install Moonlight prebuilt dependencies or stage the optional KnightBus SDK."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

ORGANIZATION = "moonlight-stream"
PREBUILT_REPO = "moonlight-qt-deps"
TAG = "v27"


def get_platform_config():
    system = platform.system()
    if system == "Darwin":
        return "mac", "macos-universal.zip"
    if system == "Linux":
        return "steamlink", "steamlink.zip"

    print(f"Error: Unsupported platform ({system})")
    sys.exit(1)


def download_and_extract():
    subfolder, asset_name = get_platform_config()

    target_dir = os.path.join(os.getcwd(), "libs", subfolder)
    url = f"https://github.com/{ORGANIZATION}/{PREBUILT_REPO}/releases/download/{TAG}/{asset_name}"

    if os.path.exists(target_dir):
        print("Cleaning target directory...")
        shutil.rmtree(target_dir)

    os.makedirs(target_dir, exist_ok=True)

    archive_path = os.path.join(target_dir, asset_name)

    print(f"Downloading {asset_name}...")
    try:
        urllib.request.urlretrieve(url, archive_path)
    except Exception as e:
        print(f"Download failed: {e}")
        sys.exit(1)

    print(f"Extracting {asset_name}...")
    with zipfile.ZipFile(archive_path, 'r') as zip_ref:
        zip_ref.extractall(target_dir)

    os.remove(archive_path)
    print(f"Dependencies successfully deployed")


# KnightBus ships independently of moonlight-qt-deps. qmake supplies the target
# architecture(s) and a build-local directory, including for cross builds.
KNIGHTBUS_VERSION = "v0.2.0-rc.1"
KNIGHTBUS_URL = f"https://github.com/marcosmmb/knightbus/releases/download/{KNIGHTBUS_VERSION}"
DOWNLOAD_TIMEOUT = 120
# Pin the archive itself, independently of the checksums shipped inside it.
SDK_PACKAGES = {
    "macos-arm64": ("aarch64-apple-darwin", "59a17a515ba737711fcb5d6e65f28edaa753dc7e230702071dde01827f515ab9"),
    "macos-x64": ("x86_64-apple-darwin", "a61ddea5a4dc8ee4046a4957e9fea6f4060b15a5a906b67cac1cf8e96b13f60d"),
    "windows-x64": ("x86_64-pc-windows-msvc", "36492e6c161cb630a80134401162ddde62ed18730e88c7cc9275603091388e24"),
    "linux-x64": ("x86_64-unknown-linux-gnu", "67a3f966406bab28c09d8e4dfdb77427c403c610cdf930a4ce8b6409c6f5d374"),
}
SDK_LIBRARIES = {"macos": "libknightbus.dylib", "windows": "knightbus.dll", "linux": "libknightbus.so"}
SDK_HEADERS = ("include/knightbus.h", "include/knightbus.hpp")


def download_sdk(cache, platform, directory):
    name = f"knightbus-sdk-{platform}.zip"
    archive = cache / name
    if not archive.exists():
        with urllib.request.urlopen(f"{KNIGHTBUS_URL}/{name}", timeout=DOWNLOAD_TIMEOUT) as response:
            data = response.read()
    else:
        data = archive.read_bytes()
    if hashlib.sha256(data).hexdigest() != SDK_PACKAGES[platform][1]:
        raise ValueError(f"Bad SHA-256 for {name}. Remove {archive} and retry.")
    if not archive.exists():
        archive.write_bytes(data)
    # Extract the exact bytes that passed verification, even if another build
    # replaces the cache entry after the check.
    with zipfile.ZipFile(io.BytesIO(data)) as sdk:
        sdk.extractall(directory)


def copy_if_changed(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.is_file() or source.read_bytes() != target.read_bytes():
        shutil.copyfile(source, target)


def prepare_knightbus(output, platforms, local=None):
    universal = len(platforms) > 1
    if universal and (local or set(platforms) != {"macos-arm64", "macos-x64"}):
        raise ValueError("Universal builds require both published macOS SDKs")
    cache = output / KNIGHTBUS_VERSION
    cache.mkdir(parents=True, exist_ok=True)
    library = "lib/" + SDK_LIBRARIES[platforms[0].split("-")[0]]
    with tempfile.TemporaryDirectory(dir=output) as temp:
        libraries = []
        for platform in platforms:
            sdk = local or Path(temp) / platform
            if not local:
                download_sdk(cache, platform, sdk)
            manifest = json.loads((sdk / "release.json").read_bytes())
            if (manifest["component"] != "sdk" or manifest["target"] != SDK_PACKAGES[platform][0]
                    or (not local and manifest["version"] != KNIGHTBUS_VERSION)):
                raise ValueError(f"Expected a KnightBus SDK for {platform}")
            checksums = (sdk / "SHA256SUMS").read_text(encoding="utf-8").splitlines()
            for name in (*SDK_HEADERS, library):
                digest = hashlib.sha256((sdk / name).read_bytes()).hexdigest()
                if f"{digest}  {name}" not in checksums:
                    raise ValueError(f"KnightBus SDK checksum mismatch for {name}")
            for header in SDK_HEADERS:
                if libraries and (sdk / header).read_bytes() != (output / header).read_bytes():
                    raise ValueError("Universal SDK headers disagree")
                copy_if_changed(sdk / header, output / header)
            libraries.append(sdk / library)
            notices = output / "KnightBus" / platform
            for name in ("LICENSE", "THIRD-PARTY-NOTICES.txt", "release.json"):
                copy_if_changed(sdk / name, notices / name)
            for folder in ("licenses", "sources"):
                for path in (sdk / folder).rglob("*"):
                    if path.is_file():
                        copy_if_changed(path, notices / path.relative_to(sdk))
        if universal:
            merged = Path(temp) / "libknightbus.dylib"
            subprocess.run(["lipo", "-create", *libraries, "-output", merged], check=True)
            subprocess.run(["codesign", "--verify", "--all-architectures", merged], check=True)
            copy_if_changed(merged, output / library)
        else:
            copy_if_changed(libraries[0], output / library)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command")
    sdk = commands.add_parser("knightbus", help="Stage only the KnightBus SDK")
    sdk.add_argument("output", type=Path)
    sdk.add_argument("platforms", choices=SDK_PACKAGES, nargs="+")
    args = parser.parse_args()

    if args.command == "knightbus":
        override = os.environ.get("KNIGHTBUS_SDK_DIR")
        prepare_knightbus(args.output, args.platforms, Path(override) if override else None)
    else:
        download_and_extract()


if __name__ == "__main__":
    main()

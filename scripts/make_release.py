#!/usr/bin/env python3
"""Build a release firmware binary for WatersysPro.

The script:
  1. reads the current version from the ``VERSION`` file;
  2. builds the firmware with PlatformIO (``pio run -e <env>``);
  3. copies the produced ``firmware.bin`` into ``dist/`` under a versioned
     name and writes a matching ``.sha256`` checksum file;
  4. optionally builds a merged full-flash image (``--merged``) that can be
     flashed onto a blank board with a single ``esptool write_flash`` call;
  5. optionally copies the LittleFS web-UI image (``--fs``).

The OTA image is the plain ``firmware.bin`` produced by PlatformIO: it is
exactly what the device accepts via ``POST /api/firmware_upload`` (Web UI) or
``POST /api/firmware_from_sd`` (SD card, path ``/firmware.bin``).

Usage:
    python scripts/make_release.py
    python scripts/make_release.py --merged
    python scripts/make_release.py --merged --fs
    python scripts/make_release.py --no-build --env esp32dev

The merged image is produced with ``esptool merge_bin`` using the offsets from
``partitions_ota.csv``:
    bootloader.bin  0x1000
    partitions.bin  0x8000
    boot_app0.bin   0xe000
    firmware.bin    0x10000
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys

# Repository root is the parent of this script's directory.
ROOT = os.path.abspath(os.path.dirname(os.path.dirname(__file__)))
VERSION_FILE = os.path.join(ROOT, "VERSION")

DEFAULT_ENV = "esp32dev-prod"
DEFAULT_OUT = "dist"
DEFAULT_PIO = "pio"

# Flash offsets (see partitions_ota.csv).
OFFSET_BOOTLOADER = "0x1000"
OFFSET_PARTITIONS = "0x8000"
OFFSET_BOOT_APP0 = "0xe000"
OFFSET_FIRMWARE = "0x10000"
FLASH_MODE = "dio"
FLASH_FREQ = "40m"
FLASH_SIZE = "4MB"


def read_version():
    """Return the version string stored in the VERSION file."""
    if not os.path.isfile(VERSION_FILE):
        raise SystemExit(f"error: VERSION file not found: {VERSION_FILE}")
    with open(VERSION_FILE, "r", encoding="utf-8") as fh:
        version = fh.read().strip()
    if not version:
        raise SystemExit(f"error: VERSION file is empty: {VERSION_FILE}")
    return version


def run(cmd, cwd=ROOT):
    """Echo and execute a command, raising on non-zero exit code."""
    print("+ " + " ".join(str(part) for part in cmd))
    subprocess.check_call(cmd, cwd=cwd)


def sha256_file(path):
    """Compute the SHA256 hex digest of a file."""
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def write_sha256(path, digest):
    """Write a ``<digest>  <basename>`` checksum file next to ``path``."""
    with open(path + ".sha256", "w", encoding="utf-8") as fh:
        fh.write(f"{digest}  {os.path.basename(path)}\n")


def _find_in_platformio_packages(keyword, *filenames):
    """Search the global PlatformIO packages directory for a file."""
    home = os.path.expanduser("~")
    packages = os.path.join(home, ".platformio", "packages")
    if not os.path.isdir(packages):
        return None
    for sub in os.listdir(packages):
        if keyword in sub.lower():
            for name in filenames:
                candidate = os.path.join(packages, sub, name)
                if os.path.isfile(candidate):
                    return candidate
    return None


def esptool_command():
    """Return a command prefix list that runs esptool.

    Prefers whatever is available on PATH, then the copy bundled with
    PlatformIO, and finally falls back to ``python -m esptool``.
    """
    for exe in ("esptool", "esptool.py"):
        found = shutil.which(exe)
        if found:
            return [sys.executable, found] if found.endswith(".py") else [found]

    bundled = _find_in_platformio_packages(
        "esptool", "esptool.py", "esptool.exe", "esptool"
    )
    if bundled:
        if bundled.endswith(".py"):
            return [sys.executable, bundled]
        return [bundled]

    # Last resort: rely on the module being importable in the current Python.
    return [sys.executable, "-m", "esptool"]


def find_boot_app0():
    """Locate ``boot_app0.bin`` shipped with the arduino-esp32 framework."""
    return _find_in_platformio_packages(
        "framework-arduinoespressif32",
        os.path.join("tools", "partitions", "boot_app0.bin"),
    )


def build_merged(build_dir, out_dir, base_name, boot_app0):
    """Create a merged full-flash image and return its path."""
    parts = [
        (OFFSET_BOOTLOADER, os.path.join(build_dir, "bootloader.bin")),
        (OFFSET_PARTITIONS, os.path.join(build_dir, "partitions.bin")),
        (OFFSET_BOOT_APP0, boot_app0),
        (OFFSET_FIRMWARE, os.path.join(build_dir, "firmware.bin")),
    ]
    for offset, path in parts:
        if not os.path.isfile(path):
            raise SystemExit(f"error: required file not found: {path}")

    merged = os.path.join(out_dir, base_name + "_full.bin")
    cmd = esptool_command() + [
        "--chip", "esp32",
        "merge_bin",
        "-o", merged,
        "--flash_mode", FLASH_MODE,
        "--flash_freq", FLASH_FREQ,
        "--flash_size", FLASH_SIZE,
    ]
    for offset, path in parts:
        cmd += [offset, path]
    run(cmd)
    return merged


def parse_args(argv=None):
    parser = argparse.ArgumentParser(
        description="Build a versioned WatersysPro release firmware binary.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "--env",
        default=DEFAULT_ENV,
        help="PlatformIO environment to build",
    )
    parser.add_argument(
        "--out",
        default=DEFAULT_OUT,
        help="output directory for release artifacts (relative to repo root)",
    )
    parser.add_argument(
        "--merged",
        action="store_true",
        help="also build a merged full-flash image for a blank board",
    )
    parser.add_argument(
        "--fs",
        action="store_true",
        help="also build and copy the LittleFS web-UI image",
    )
    parser.add_argument(
        "--no-build",
        action="store_true",
        help="skip the PlatformIO build and reuse the existing firmware.bin",
    )
    parser.add_argument(
        "--boot-app0",
        default=None,
        help="explicit path to boot_app0.bin (used with --merged)",
    )
    parser.add_argument(
        "--pio",
        default=DEFAULT_PIO,
        help="PlatformIO executable name or path",
    )
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)

    version = read_version()
    out_dir = args.out if os.path.isabs(args.out) else os.path.join(ROOT, args.out)
    build_dir = os.path.join(ROOT, ".pio", "build", args.env)
    os.makedirs(out_dir, exist_ok=True)

    print(f"WatersysPro release build")
    print(f"  version : {version}")
    print(f"  env     : {args.env}")
    print(f"  out dir : {out_dir}")

    if args.no_build:
        print("  build   : skipped (--no-build)")
    else:
        run([args.pio, "run", "-e", args.env])
        if args.fs:
            run([args.pio, "run", "-e", args.env, "-t", "buildfs"])

    firmware = os.path.join(build_dir, "firmware.bin")
    if not os.path.isfile(firmware):
        raise SystemExit(
            f"error: firmware not found: {firmware}\n"
            f"Build it first: {args.pio} run -e {args.env}"
        )

    base_name = f"WatersysPro_v{version}_{args.env}"

    out_firmware = os.path.join(out_dir, base_name + ".bin")
    shutil.copy2(firmware, out_firmware)
    firmware_digest = sha256_file(out_firmware)
    write_sha256(out_firmware, firmware_digest)
    print(f"firmware : {out_firmware}")
    print(f"sha256   : {firmware_digest}")

    if args.fs:
        littlefs = os.path.join(build_dir, "littlefs.bin")
        if os.path.isfile(littlefs):
            out_fs = os.path.join(out_dir, base_name + "_littlefs.bin")
            shutil.copy2(littlefs, out_fs)
            fs_digest = sha256_file(out_fs)
            write_sha256(out_fs, fs_digest)
            print(f"littlefs : {out_fs}")
            print(f"sha256   : {fs_digest}")
        else:
            print(f"warning  : littlefs image not found: {littlefs}")

    if args.merged:
        boot_app0 = args.boot_app0 or find_boot_app0()
        if not boot_app0 or not os.path.isfile(boot_app0):
            raise SystemExit(
                "error: boot_app0.bin not found; pass --boot-app0 <path>"
            )
        merged = build_merged(build_dir, out_dir, base_name, boot_app0)
        merged_digest = sha256_file(merged)
        write_sha256(merged, merged_digest)
        print(f"merged   : {merged}")
        print(f"sha256   : {merged_digest}")

    print("\nRelease artifacts written to:", out_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())

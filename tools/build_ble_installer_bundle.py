#!/usr/bin/env python3
"""Build the universal wired bootstrap that boots straight into BLE flashing."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

FLASH_SIZE = 8 * 1024 * 1024
BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0x8000
RECOVERY_OFFSET = 0x700000
BOOTLOADER_LIMIT = 0x8000
RECOVERY_LIMIT = 0x100000


def require_esp_image(name: str, data: bytes, limit: int) -> None:
    if not data or data[0] != 0xE9:
        raise ValueError(f"{name} is not an ESP image")
    if len(data) > limit:
        raise ValueError(f"{name} is {len(data)} bytes, limit is {limit}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--recovery-build", type=Path, default=Path("recovery/build"))
    parser.add_argument("--partition-csv", type=Path, default=Path("recovery/partitions.csv"))
    parser.add_argument(
        "--output",
        type=Path,
        default=Path("build/FoloToy-AI-Passport-Universal-BLE-Flasher-full.bin"),
    )
    args = parser.parse_args()

    bootloader_path = args.recovery_build / "bootloader" / "bootloader.bin"
    recovery_path = args.recovery_build / "AI-Passport-Recovery.bin"
    missing = [str(path) for path in (bootloader_path, args.partition_csv, recovery_path) if not path.is_file()]
    if missing:
        raise SystemExit(f"Missing build artifacts: {', '.join(missing)}")

    bootloader = bootloader_path.read_bytes()
    recovery = recovery_path.read_bytes()
    require_esp_image("bootloader", bootloader, BOOTLOADER_LIMIT)
    require_esp_image("recovery", recovery, RECOVERY_LIMIT)
    idf_path = Path(os.environ.get("IDF_PATH", ""))
    generator = idf_path / "components" / "partition_table" / "gen_esp32part.py"
    if not generator.is_file():
        raise SystemExit("IDF_PATH is not set; source the ESP-IDF export script first")
    with tempfile.TemporaryDirectory(prefix="ai-passport-partitions-") as temporary:
        partition_path = Path(temporary) / "partition-table.bin"
        subprocess.run(
            [sys.executable, str(generator), str(args.partition_csv), str(partition_path)],
            check=True,
        )
        partition_table = partition_path.read_bytes()
    if len(partition_table) > 0x1000:
        raise ValueError("partition table exceeds one sector")

    output = bytearray(b"\xff" * FLASH_SIZE)
    output[BOOTLOADER_OFFSET:BOOTLOADER_OFFSET + len(bootloader)] = bootloader
    output[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + len(partition_table)] = partition_table
    # The bootstrap partition table boots this immutable copy directly. Never
    # execute the receiver from 0x10000: that is the first region it replaces.
    output[RECOVERY_OFFSET:RECOVERY_OFFSET + len(recovery)] = recovery

    last = RECOVERY_OFFSET + len(recovery)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(output[:last])
    print(f"Created {args.output} ({last} bytes)")
    print(f"  0x{BOOTLOADER_OFFSET:06x} bootloader       {len(bootloader):8d} bytes")
    print(f"  0x{PARTITION_TABLE_OFFSET:06x} partition table  {len(partition_table):8d} bytes")
    print(f"  0x{RECOVERY_OFFSET:06x} BLE installer/recovery {len(recovery):8d} bytes")


if __name__ == "__main__":
    main()

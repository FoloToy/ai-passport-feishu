#!/usr/bin/env python3
"""Build a factory image containing a complete default play and permanent BLE recovery."""

from __future__ import annotations

import argparse
import hashlib
import struct
from dataclasses import dataclass
from pathlib import Path

FLASH_SIZE = 8 * 1024 * 1024
BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_SIZE = 0x0C00
PARTITION_SECTOR_SIZE = 0x1000
RECOVERY_OFFSET = 0x700000
RECOVERY_SIZE = 0x100000
CARDID_OFFSET = 0x356000
CARDID_SIZE = 0x4000
ENTRY = struct.Struct("<HBBII16sI")


@dataclass(frozen=True)
class Partition:
    type: int
    subtype: int
    offset: int
    size: int
    label: str
    flags: int = 0

    @property
    def end(self) -> int:
        return self.offset + self.size


def require_esp_image(name: str, data: bytes, limit: int) -> None:
    if not data or data[0] != 0xE9:
        raise ValueError(f"{name} is not an ESP image")
    if len(data) > limit:
        raise ValueError(f"{name} is {len(data)} bytes, limit is {limit}")


def parse_partition_table(raw: bytes) -> list[Partition]:
    if len(raw) < PARTITION_TABLE_SIZE:
        raise ValueError("default firmware does not contain a complete partition table")
    partitions: list[Partition] = []
    for cursor in range(0, PARTITION_TABLE_SIZE, ENTRY.size):
        magic = int.from_bytes(raw[cursor:cursor + 2], "little")
        if magic in (0xFFFF, 0xEBEB):
            break
        if magic != 0x50AA:
            raise ValueError(f"invalid partition entry magic at 0x{cursor:x}")
        _, kind, subtype, offset, size, label_raw, flags = ENTRY.unpack_from(raw, cursor)
        label = label_raw.split(b"\0", 1)[0].decode("ascii", "strict")
        if not size or offset >= FLASH_SIZE or size > FLASH_SIZE - offset:
            raise ValueError(f"invalid partition bounds for {label!r}")
        partitions.append(Partition(kind, subtype, offset, size, label, flags))
    if not partitions:
        raise ValueError("default firmware partition table is empty")
    return partitions


def ranges_overlap(left: Partition, right: Partition) -> bool:
    return left.offset < right.end and right.offset < left.end


def factory_partitions(source: list[Partition]) -> list[Partition]:
    recovery = Partition(0, 0x20, RECOVERY_OFFSET, RECOVERY_SIZE, "recovery")
    cardid = Partition(1, 2, CARDID_OFFSET, CARDID_SIZE, "cardid")
    result = [item for item in source if item.label not in {"recovery", "cardid"}]
    for item in result:
        if item.end > RECOVERY_OFFSET:
            raise ValueError(f"partition {item.label!r} overlaps permanent recovery")
        if ranges_overlap(item, cardid):
            raise ValueError(f"partition {item.label!r} overlaps protected cardid")
    result.extend((cardid, recovery))
    result.sort(key=lambda item: item.offset)
    for left, right in zip(result, result[1:]):
        if ranges_overlap(left, right):
            raise ValueError(f"partitions {left.label!r} and {right.label!r} overlap")
    if not any(item.type == 0 and item.subtype != 0x20 for item in result):
        raise ValueError("default firmware has no bootable application")
    return result


def encode_partition_table(partitions: list[Partition]) -> bytes:
    if len(partitions) > 94:
        raise ValueError("too many partition entries")
    output = bytearray(b"\xff" * PARTITION_TABLE_SIZE)
    for index, item in enumerate(partitions):
        label = item.label.encode("ascii")
        if len(label) > 15:
            raise ValueError(f"partition label is too long: {item.label!r}")
        ENTRY.pack_into(output, index * ENTRY.size, 0x50AA, item.type, item.subtype,
                        item.offset, item.size, label.ljust(16, b"\0"), item.flags)
    marker = len(partitions) * ENTRY.size
    output[marker:marker + 2] = b"\xeb\xeb"
    output[marker + 16:marker + 32] = hashlib.md5(output[:marker]).digest()
    return bytes(output)


def build_factory_image(default_firmware: bytes, bootloader: bytes, recovery: bytes) -> tuple[bytes, list[Partition]]:
    require_esp_image("bootloader", bootloader, PARTITION_TABLE_OFFSET)
    require_esp_image("recovery", recovery, RECOVERY_SIZE)
    if len(default_firmware) <= PARTITION_TABLE_OFFSET + PARTITION_TABLE_SIZE:
        raise ValueError("default firmware is truncated")
    source_table = default_firmware[
        PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + PARTITION_TABLE_SIZE
    ]
    partitions = factory_partitions(parse_partition_table(source_table))
    table = encode_partition_table(partitions)

    # Copy the complete default play, including packaged resources such as
    # imgava. Replace its bootloader/table with the permanent-Recovery versions.
    output = bytearray(b"\xff" * FLASH_SIZE)
    source_end = min(len(default_firmware), RECOVERY_OFFSET)
    output[:source_end] = default_firmware[:source_end]
    output[BOOTLOADER_OFFSET:BOOTLOADER_OFFSET + len(bootloader)] = bootloader
    output[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + PARTITION_SECTOR_SIZE] = \
        b"\xff" * PARTITION_SECTOR_SIZE
    output[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + len(table)] = table

    # A public factory image must never clone one unit's identity to another.
    output[CARDID_OFFSET:CARDID_OFFSET + CARDID_SIZE] = b"\xff" * CARDID_SIZE
    output[RECOVERY_OFFSET:RECOVERY_OFFSET + len(recovery)] = recovery
    last = RECOVERY_OFFSET + len(recovery)
    return bytes(output[:last]), partitions


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--recovery-build", type=Path, default=Path("recovery/build"))
    parser.add_argument("--application", type=Path, required=True,
                        help="complete merged 0x0 image for the factory-default play")
    parser.add_argument(
        "--output", type=Path,
        default=Path("build/FoloToy-AI-Passport-Factory-Default-Recovery-full.bin"),
    )
    args = parser.parse_args()
    bootloader_path = args.recovery_build / "bootloader" / "bootloader.bin"
    recovery_path = args.recovery_build / "AI-Passport-Recovery.bin"
    missing = [str(path) for path in (args.application, bootloader_path, recovery_path) if not path.is_file()]
    if missing:
        raise SystemExit(f"Missing build artifacts: {', '.join(missing)}")

    image, partitions = build_factory_image(
        args.application.read_bytes(), bootloader_path.read_bytes(), recovery_path.read_bytes()
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(image)
    print(f"Created {args.output} ({len(image)} bytes)")
    print(f"  SHA-256 {hashlib.sha256(image).hexdigest()}")
    for item in partitions:
        print(f"  0x{item.offset:06x} 0x{item.size:06x} {item.label}")
    print("  cardid payload intentionally blank; provision each device separately")


if __name__ == "__main__":
    main()

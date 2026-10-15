<p align="right">
  <a href="ble-recovery.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Permanent BLE recovery

AI Passport reserves the final 1 MB of its 8 MB Flash (`0x700000`–`0x7fffff`) for a permanent recovery application. The customized second-stage bootloader loads that image directly when GPIO 0 (the Up button) stays low for five seconds during power-on. This path does not depend on the active partition table, so it remains available after an interrupted update or a damaged partition table.

The first migration is a one-time wired flash of `FoloToy-AI-Passport-BLE-Recovery-full.bin` at `0x0`. Later play changes use the official mini program and BLE; they do not overwrite the bootloader or recovery area.

## Existing `0x0` firmware compatibility

Community authors continue to upload an ordinary merged ESP binary for offset `0x0`. No OTA-specific build is required. The mini program:

1. downloads the original merged binary from the official API;
2. verifies its SHA-256 value and ESP application checksum;
3. reads the partition table at `0x8000`;
4. selects the bootable application and preserves non-system data partitions, labels, subtypes, flags, and populated resource bytes;
5. repacks those partitions below `0x700000`, adds the permanent recovery entry, and creates a new partition table;
6. writes every section with an acknowledged BLE transfer and per-section SHA-256 verification; and
7. commits the partition table last, then restarts.

The updater rejects images whose populated application and resource data cannot fit below the recovery area. Firmware that hardcodes raw Flash offsets instead of locating partitions through ESP-IDF may still require a project-specific compatibility rule; normal ESP-IDF partition-label access is supported.

## Recovery procedure

1. Turn AI Passport off.
2. Hold the Up button and turn it on.
3. Keep holding for five seconds, then release when the screen shows `READY`.
4. In the mini program, open a play, choose **Install via Bluetooth**, scan, and select the device named `AI-Passport-OTA`.
5. Keep the phone nearby and the device powered until it restarts.

The recovery app never enables Wi-Fi and does not receive account credentials. Production authenticity still depends on HTTPS and the firmware digest supplied by the official API; Secure Boot is not enabled by this feature.

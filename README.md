# UniXNU-meizu21-ios27

Native **iOS 27.0.1 (`24A446`, V57AP / `iPhone18,3` donor)** bring-up repository for **Meizu 21 (M2461, SM8650)** using UniXNU Format 2 (`arm64e`, 16 KiB CPU / 4 KiB GPU hybrid paging, `xnu-12377.121.6`).

## Current Scope (Stage 1)
- Format 2 board definition (`board.toml`, `feeds.toml`, `configs/meizu21_defconfig`)
- Verified V57AP OS profile (`os-profiles/ios-27.0.1-24A446-v57ap/`)
- Stock Meizu 21 M2461 DTS memory/reserved-memory/CPU topology (`dts/meizu21.dts`)
- Generalized 96 MiB AVB footer sealer (`scripts/seal-meizu21-avb.py`)

## Proprietary Inputs (Never Commit)
Place your own phone's Flyme 12.6.0.0A backups under `F:\unixnu-ios27\inputs\` (WSL: `/mnt/f/unixnu-ios27/inputs/`):
- `stock-boot.img` — 96 MiB (`0x6000000`) own-phone stock `boot_a`/`boot_b` backup with AVB footer
- `stock-uefi.img` — own-phone stock `uefi_a`/`uefi_b` backup (for UEFI `Stock/*.efi` DXE extraction)
- `running-fdt.dtb` / `stock-firmware.dtb` — own-phone stock DTB
- `vendor-firmware/` — `/vendor/firmware` dump (needed in later UFS/Wi-Fi/GPU/audio stages)

## Safety Rules
- Meizu 21 does **not** support `fastboot boot`; always verify the 96 MiB AVB footer with `scripts/seal-meizu21-avb.py` before flashing `boot_a`/`boot_b`.
- Never commit Apple IPSW contents, extracted stock DXE binaries, or vendor firmware to Git.

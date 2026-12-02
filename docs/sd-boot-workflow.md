# Unbrickable SD-Card BL31 Testing Workflow (No MaskROM Required)

The RK3588 internal BootROM searches boot media in this priority order:

```text
SPI NOR (FSPI) -> Serial NAND -> eMMC -> microSD (SDMMC) -> USB MaskROM
```

Because **SPI NOR has higher priority than microSD**, flashing an untested custom BL31 directly to `/dev/mtd0` will prevent SD-card recovery if BL31 hangs before U-Boot.

To test custom TF-A BL31 builds safely **without needing USB-C MaskROM or UART access**, back up and erase SPI NOR once so the BootROM always falls through to the microSD slot. As long as SPI NOR stays blank, you can always recover a failed BL31 build simply by removing the microSD card and rewriting it on another PC.

---

## Prerequisites

- An RK3588 board with SPI NOR (`/dev/mtd0`), NVMe rootfs, and a microSD slot (`/dev/mmcblk1`)
- A spare microSD card whose existing contents can be wiped
- Another PC with a microSD card reader (your offline recovery tool)
- A known-good mainline/Armbian `u-boot-rockchip.bin` for your board (with NVMe support and board DTB)

---

## Step 1: Back Up Original SPI NOR

```bash
mkdir -p backup
sudo dd if=/dev/mtd0ro of=backup/spi_mtd0_orig.bin bs=64K status=progress
sha256sum backup/spi_mtd0_orig.bin | tee backup/spi_mtd0_orig.sha256
```

Keep a copy of `backup/spi_mtd0_orig.bin` and your stock `u-boot-rockchip.bin` safe.

## Step 2: Prepare a Bootloader-Only SD Card (Stock Baseline First)

Wiping the SD card's partition table (including the backup GPT at the end of the disk) ensures U-Boot (`boot_targets=mmc1 mmc0 nvme ...`) finds no OS partition on `mmc1` and automatically boots your existing NVMe Linux rootfs:

```bash
# Double-check /dev/mmcblk1 is the microSD card, NOT your NVMe drive!
lsblk -o NAME,SIZE,TYPE,TRAN,MOUNTPOINTS

# Erase primary + backup GPT/MBR signatures and first 16 MiB
sudo wipefs -a /dev/mmcblk1
sudo dd if=/dev/zero of=/dev/mmcblk1 bs=1M count=16 conv=fsync status=progress

# Write stock verified u-boot-rockchip.bin at sector 64
sudo dd if=u-boot-rockchip-stock.bin of=/dev/mmcblk1 bs=512 seek=64 conv=fsync status=progress
```

Verify exact byte-for-byte read-back **before** touching SPI NOR:

```bash
SECTORS=$(( ($(stat -c%s u-boot-rockchip-stock.bin) + 511) / 512 ))
sudo blockdev --flushbufs /dev/mmcblk1
sudo dd if=/dev/mmcblk1 of=sd_rb.bin bs=512 skip=64 count="$SECTORS" status=none
cmp u-boot-rockchip-stock.bin sd_rb.bin && echo "SD VERIFIED OK"
```

## Step 3: Erase SPI NOR and Verify Stage 1 Baseline Boot

Only after `SD VERIFIED OK`:

```bash
sudo flash_erase /dev/mtd0 0 0
sudo reboot
```

After reboot, confirm the board booted your mainline SD bootloader into NVMe (vendor `androidboot.fwver=...bl31-v1.54...` will no longer appear in `/proc/cmdline`).

## Step 4: Flash Custom BL31 to SD Card Only

Never touch `/dev/mtd0` again during iteration. Swap only sector 64 on `/dev/mmcblk1`:

```bash
sudo dd if=u-boot-rockchip-npu-m0.bin of=/dev/mmcblk1 bs=512 seek=64 conv=fsync status=progress

SECTORS=$(( ($(stat -c%s u-boot-rockchip-npu-m0.bin) + 511) / 512 ))
sudo blockdev --flushbufs /dev/mmcblk1
sudo dd if=/dev/mmcblk1 of=sd_custom_rb.bin bs=512 skip=64 count="$SECTORS" status=none
cmp u-boot-rockchip-npu-m0.bin sd_custom_rb.bin && echo "CUSTOM SD VERIFIED OK"

sudo reboot
```

---

## Recovery & Rollback

### If a Custom BL31 Fails to Boot
1. Power off the board and move the microSD card to another PC.
2. Rewrite `u-boot-rockchip-stock.bin` at sector 64 (or flash any official Armbian/Radxa SD image).
3. Reinsert the microSD card and power on — no MaskROM button or USB-C cable needed.

### Restore Original Standalone NVMe Boot (Reflash SPI NOR)
```bash
sha256sum -c backup/spi_mtd0_orig.sha256
sudo flashcp -v backup/spi_mtd0_orig.bin /dev/mtd0
```
Once restored, the microSD card can be removed and the board returns to its original SPI-boot state.

# rk3588-npu-m0

Open-source bare-metal bring-up, interrupt-driven `MAILBOX2` IPC, direct `RKNN C0` hardware control, 16 KB I/D Cache, and 64 KB TCM execution for the **unused Cortex-M0 coprocessor (`NPU_M0`)** inside the Rockchip RK3588 NPU subsystem.

## Background

The RK3588 embeds three ARM Cortex-M0 (`r0p0`, ARMv6-M) microcontrollers:

| Core | Domain | TCM / Cache | Vendor BSP Usage |
| :--- | :--- | :--- | :--- |
| `PMU_M0` | `VD_PMU` | 16 KB TCM / 16 KB Cache | Used by BL31 for suspend/resume & wakeups |
| `DDR_M0` | `PD_CENTER` | 32 KB TCM / No Cache | Used by BL31 for runtime DDR frequency scaling |
| **`NPU_M0`** | **`VD_NPU`** | **64 KB TCM / 16 KB Cache** | **Unused** (left in reset in both vendor `rknpu` and mainline `rocket`) |

Booting custom code on `NPU_M0` requires EL3 (TrustZone Secure) support because its address-remap registers (`BUS_SGRF_MCU_CON0..4` at `0xFD586380..0xFD586390`) are Secure-only, power on to `0x00000000` (inside the Secure 0–1 MiB DDR firewall window), and Rockchip's proprietary `rkbin` BL31 returns `-2` (`SIP_RET_NOT_SUPPORTED`) for `NPUMCU` on `SIP_MCU_CFG (0x82000028)`.

This repository provides a minimal TF-A `v2.13.0` patch, a safe SD-card BL31 repack script, a bare-metal ARMv6-M firmware, and a Linux kernel verification module tested end-to-end on live RK3588 hardware.

## Architecture

```text
+----------------------------------+        EL3 SiP SMC (0x82000028)
|  Linux Host (Cortex-A76/A55)     | ----------------------------------> TF-A v2.13.0 (BL31)
|  npu_cm0_loader.ko               |                                       -> BUS_SGRF_MCU_CON0..4
+---+--------------------------+---+
    | MAILBOX2 A2B / B2A       | Shared coherent DDR (non-IOMMU DMA32)
    | GIC_SPI 77 <-> NVIC #12  | + IOMMU-mapped RKNN C0 regcmd/tensors
    v                          v
+----------------------------------+        Fixed 0x4000_0000 window
|  NPU_M0 (Cortex-M0 @ 396 MHz)    | <---------------------------------> RKNN Core 0 (0x4DAB_0000)
|  - 64 KB TCM @ 0x2000_0000       |        Direct MMIO submit &           2x2 FP16 MaxPool (PPU)
|  - 16 KB Unified I/D Cache       |        NVIC IRQ 4 (C0_RKNN)
+----------------------------------+
```

## Hardware-Verified Results

Measured on a **Radxa ROCK 5B+** running **Linux `7.2.0+` (Armbian / mainline `rocket` driver)** and **TF-A `v2.13.0`**, with `FCLK_NPU_CM0_CORE = 396 MHz`:

| Test / Workload | Uncached DDR | 16 KB I/D Cache ON | 64 KB TCM (`0x2000_0000`) |
| :--- | ---: | ---: | ---: |
| **Reset release → `BOOT_READY` IRQ (`GIC_SPI 77`)** | `35 µs` | — | — |
| **`MAILBOX2` bidirectional IRQ RTT (100/100)** | `min 19.5 µs` / `avg 22.9 µs` | — | — |
| **Single `NPU_M0 → RKNN C0` FP16 2×2 MaxPool** | `153.7 µs` (`8/8` bit-exact) | — | — |
| **50-task autonomous `NPU_M0` `IRQ 4` batch (1 host IRQ)** | `16.020 µs/task` (`801.0 µs`) | **`5.232 µs/task`** (`261.6 µs`, **3.06×**) | — |
| **CPU + memory kernel (20,000 iters, checksum match)** | `35,704.1 µs` (`1.0×`) | `2,494.7 µs` (**14.3×**, `99.9%` hit rate) | **`944.4 µs` (37.8×)** |

Key hardware confirmations:
- **`SCB_CPUID` (`0xE000ED00`)**: `0x410cc200` (ARM Cortex-M0 `r0p0`)
- **`RKNN C0` ID read directly by `NPU_M0` (`0x4DAB0000`)**: `0x46495245` (`"FIRE"`)
- **FP16 2×2×8ch MaxPool hardware output**: `4400 4500 4600 4700 4800 4900 5140 4900` (`4.0, 5.0, 6.0, 7.0, 8.0, 10.0, 42.0, 10.0` — 8/8 exact)
- **Cache controller (`0x46F10000`)**: `CACHE_REVISION = 0x00000100`, PMU hit rate `99.9%` (`163,698 / 163,741` reads)
- **64 KB TCM alias check (`CON3 = CON4 = 0xF6F0`)**: `[0x20000000] == [0x46F00000] == 0xa55a1234`
- **Clean shutdown**: `CMD_SLEEP_HALT` → `NPU_GRF_NPU_STS = 0x40` (`sleeping=1`, `lockup=0`), `fault=0`

## Repository Layout

```text
.
├── tfa/
│   └── 0001-plat-rockchip-rk3588-add-npu-m0-remap-smc.patch
├── scripts/
│   └── repack_uboot_sd.py
├── firmware/
│   ├── Makefile
│   ├── link.ld
│   └── main.c
├── kmod/
│   ├── Makefile
│   └── npu_cm0_loader.c
└── docs/
    ├── hardware-notes.md      # Registers, remapping, Cache, TCM, and silicon pitfalls
    └── sd-boot-workflow.md    # Unbrickable SD-card BL31 testing without MaskROM
```

## Quick Start

### 1. Build Patched TF-A `v2.13.0` (`bl31.elf`)

```bash
git clone --depth 1 --branch v2.13.0 \
    https://github.com/TrustedFirmware-A/trusted-firmware-a.git tfa-src
git -C tfa-src apply "$PWD/tfa/0001-plat-rockchip-rk3588-add-npu-m0-remap-smc.patch"
make -C tfa-src PLAT=rk3588 DEBUG=0 CROSS_COMPILE=aarch64-linux-gnu- bl31 -j"$(nproc)"
```

### 2. Repack an Existing RK3588 SD `u-boot-rockchip.bin`

Replace only the `atf-*` BL31 segments inside an existing Armbian/mainline `u-boot-rockchip.bin` (requires `dtc` and `mkimage`):

```bash
python3 scripts/repack_uboot_sd.py \
    --orig-uboot /usr/lib/linux-u-boot-current-rock-5b-plus/u-boot-rockchip.bin \
    --bl31-elf tfa-src/build/rk3588/release/bl31/bl31.elf \
    --output u-boot-rockchip-npu-m0.bin
```

Flash to an SD card at sector 64 and boot with blank SPI NOR so you can always recover by rewriting the SD card on another PC (see [docs/sd-boot-workflow.md](docs/sd-boot-workflow.md)).

### 3. Build Cortex-M0 Firmware and Linux Loader Module

Requires `clang`, `lld`, `llvm-objcopy`, and kernel headers for the running kernel:

```bash
make -C firmware
make -C kmod KDIR="/lib/modules/$(uname -r)/build"
```

### 4. Run End-to-End Hardware Verification

```bash
sudo insmod kmod/npu_cm0_loader.ko
cat /sys/module/npu_cm0_loader/parameters/report
sudo rmmod npu_cm0_loader
```

Module parameters: `ipc_iters=100`, `batch_count=50`, `cpu_iters=20000`.

## Critical Silicon Pitfalls

See [docs/hardware-notes.md](docs/hardware-notes.md) for full details; the four most important rules are:

1. **Do not assert `hresetn_npu_cm0_biu` (CRU `SOFTRST_CON30` bit 2)**: leave bit 2 at `0` and toggle only `fresetn_npu_cm0_core` (bit 3: `0x00080000` release / `0x00080008` assert).
2. **Wait for `WFI` (`NPU_GRF_NPU_STS` bit 6 = `sleeping`) before resetting `NPU_M0`**: resetting the core mid-bus-transaction can stall the interconnect and trigger a hardware watchdog reset.
3. **Separate non-IOMMU DMA32 memory (for `NPU_M0`) from IOMMU DMA memory (for `RKNN C0`)**: `fdab0000.npu` sits behind `rknn_mmu_0` (`IOMMU_DOMAIN_DMA`), whereas `NPU_M0` accesses physical DDR directly via `BUS_SGRF_MCU_CON0`.
4. **Never touch `0xFDAB_2xxx` (`0x4DAB_2xxx`) or access `NPU_GRF` while `PD_NPUTOP` is powered off**: hold `pm_runtime_resume_and_get()` on `fdab0000.npu` for the entire session.

## License

- `tfa/*.patch`: `BSD-3-Clause` (matching Trusted Firmware-A)
- `kmod/*`: `GPL-2.0`
- `firmware/*`, `scripts/*`, `docs/*`: `MIT`

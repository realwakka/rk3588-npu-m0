# RK3588 `NPU_M0` Hardware Bring-Up Notes

Hardware notes verified against the Rockchip RK3588 TRM (Part 1, V1.0) and confirmed on live RK3588 silicon (Radxa ROCK 5B+, Linux `7.2.0+`, TF-A `v2.13.0`).

---

## 1. Why EL3 (BL31) Support Is Required

- `NPU_M0` is an ARM Cortex-M0 (`r0p0-03rel0`, ARMv6-M, no VTOR). On reset deassertion it fetches initial `MSP` from `0x0000_0000` and reset `PC` from `0x0000_0004`.
- Its address remap registers live in **`BUS_SGRF` (`0xFD586000`)**, which is TrustZone Secure-only (EL3):

| Register | Physical Address | Remapped Window (M0 view) | Formula (After Remap) |
| :--- | :--- | :--- | :--- |
| `BUS_SGRF_MCU_CON0` | `0xFD586380` | `0x0000_0000 – 0x1FFF_FFFF` (Normal WT, Code) | `Before + {CON0[15:0], 16'h0}` |
| `BUS_SGRF_MCU_CON1` | `0xFD586384` | `0xA000_0000 – 0xDFFF_FFFF` (Device XN, Periph) | `Before - 0xA000_0000 + {CON1[15:0], 16'h0}` |
| `BUS_SGRF_MCU_CON2` | `0xFD586388` | `0x6000_0000 – 0x9FFF_FFFF` (Off-chip RAM) | `Before - 0x6000_0000 + {CON2[15:0], 16'h0}` |
| `BUS_SGRF_MCU_CON3` | `0xFD58638C` | `0x2000_0000 – 0x3FFF_FFFF` (Normal WBWA, On-chip RAM) | `Before - 0x2000_0000 + {CON3[15:0], 16'h0}` |
| `BUS_SGRF_MCU_CON4` | `0xFD586390` | 64 KB TCM base address (post-remap match) | `{CON4[15:0], 16'h0}` |

All five registers use Rockchip's 16-bit write-enable mask in bits `[31:16]` (`0xFFFF0000 | val16`), and remapping takes effect upon MCU reset release (TRM 9.5.2).

- **Measured silicon power-on reset values**: reading `BUS_SGRF_MCU_CON0..4` from EL3 before any writes returned **`0x00000000`** for all five registers.
- At reset (`CON0 = 0x0000`), `0x0000_0000` maps to physical DDR `0x0000_0000` (inside the 0–1 MiB Secure DDR firewall configured by `FIREWALL_DDR_RGN0`), which Non-Secure Linux and Non-Secure `NPU_M0` cannot access.
- Internal 64 KB TCM is private to `NPU_M0` — the host Cortex-A cluster cannot write to it directly (TRM 9.5.7).
- Disassembly of vendor `rk3588_bl31_v1.56.elf` (`rkbin`) confirmed `SIP_MCU_CFG (0x82000028)` only accepts `PMUMCU_0_ID (0x10)` and returns `-2` (`SIP_RET_NOT_SUPPORTED`) for `NPUMCU`, while `SIP_ACCESS_REG (0x82000002)` unconditionally returns `-4`.

### TrustZone Security State (TF-A `v2.13.0` `secure.c`)
- `NPU_M0` is a **Non-Secure** bus master.
- DDR `>= 1 MiB` (`0x0010_0000 .. 0xEFFF_FFFF`) and `SYSTEM_SRAM` `4 KiB .. 960 KiB` (`0xFF00_1000 .. 0xFF0E_FFFF`) are Non-Secure accessible.
- `NPU_GRF (0xFD5A2000)`, `MAILBOX2 (0xFECE0000)`, `TIMER_NPU (0xFDB00000)`, `WDT_NPU (0xFDAF8000)`, and `RKNN C0/C1/C2 (0xFDAB/C/D_0000)` are all **Non-Secure**.

---

## 2. Fixed Peripheral Window (`0x4000_0000 – 0x5FFF_FFFF`)

Per TRM Table 9-4, accesses in `0x4000_0000 – 0x5FFF_FFFF` (`Device XN`) are statically remapped to `Before - 0x4000_0000 + 0xF000_0000`:

| Peripheral | SoC Physical Address | `NPU_M0` Address | Notes |
| :--- | :--- | :--- | :--- |
| `MCU_TCM` (data alias) | `0xF6F0_0000` | `0x46F0_0000` | Execute-Never (`XN`); use `0x2000_0000` to execute code |
| `MCU_CACHE` | `0xF6F1_0000` | `0x46F1_0000` | 16 KB unified I/D Cache regs (`CACHE_REVISION = 0x100`) |
| `NPU_GRF` | `0xFD5A_2000` | `0x4D5A_2000` | Requires `PD_NPUTOP` ON |
| `RKNN C0` | `0xFDAB_0000` | `0x4DAB_0000` | **Never access `0xFDAB_2xxx` (`0x4DAB_2xxx`)** |
| `RKNN C1` | `0xFDAC_0000` | `0x4DAC_0000` | Requires `PD_NPU1` ON |
| `RKNN C2` | `0xFDAD_0000` | `0x4DAD_0000` | Requires `PD_NPU2` ON |
| `MAILBOX2` | `0xFECE_0000` | `0x4ECE_0000` | Requires `PCLK_MAILBOX2` enabled |

---

## 3. Clocks, Power Domain, and Reset Sequence

### Power Domain & Clocks
- Power domain: **`RK3588_PD_NPUTOP`** — keep awake via `pm_runtime_resume_and_get()` on `fdab0000.npu` before reading `NPU_GRF` or starting `NPU_M0`.
- CRU clocks (`dt-bindings/clock/rockchip,rk3588-cru.h`):
  - `HCLK_NPU_CM0_ROOT` (ID `280`, measured `396 MHz`)
  - `FCLK_NPU_CM0_CORE` (ID `281`, measured `396 MHz`)
  - `CLK_NPU_CM0_RTC` (ID `282`, measured `32768 Hz`)
  - `PCLK_NPU_GRF` (ID `284`, measured `100 MHz`)
  - `PCLK_MAILBOX2` (ID `70`, measured `100 MHz`)
- Also ensure `CRU_GATE_CON30` (`0xFD7C_0878`) bit 2 (`hclk_npu_cm0_biu_en`, omitted from `clk-rk3588.c`) is `0` (un-gated) by writing `0x00040000`.

### Safe Reset & Stop Pitfall (Verified on Silicon)
`CRU_SOFTRST_CON30` (`0xFD7C_0A78`) resets to `0x00000008`:
- Bit 2 (`hresetn_npu_cm0_biu`): reset value `0` (already released)
- Bit 3 (`fresetn_npu_cm0_core`): reset value `1` (core held in reset)
- Bit 4 (`tresetn_npu_cm0_jtag`): reset value `0`

**Do not assert bit 2 (`hresetn_npu_cm0_biu`), and do not assert bit 3 while `NPU_M0` has active bus transactions.** Doing so can wedge the AXI/AHB interconnect and trigger a hardware watchdog reboot. Instead:
1. Start: toggle only bit 3 (`writel(0x00080008, ...)` → `udelay(10)` → `writel(0x00080000, ...)`).
2. Stop: instruct `NPU_M0` via `MAILBOX2` to mask interrupts (`cpsid i; dsb();`) and execute `wfi`.
3. Poll `NPU_GRF_NPU_STS` (`0xFD5A_2028`) bit 6 (`npu_mcu_sleeping`) until `1` (`0x00000040`).
4. Only then re-assert bit 3 (`writel(0x00080008, ...)`).

---

## 4. Interrupt Routing

### `NPU_M0` Direct NVIC IRQs (TRM Table 9-8, No INTMUX)
| NVIC IRQ | Vector Offset | Source |
| :--- | :--- | :--- |
| `0`, `1` | `0x40`, `0x44` | `Timer0_NPU`, `Timer1_NPU` |
| `2` | `0x48` | `PVTM_NPU` |
| `3` | `0x4C` | `WDT_NPU` |
| **`4`, `5`, `6`** | **`0x50`, `0x54`, `0x58`** | **`C0_RKNN`, `C1_RKNN`, `C2_RKNN`** |
| `7` | `0x5C` | `CACHE_NPU` |
| `8 .. 11` | `0x60 .. 0x6C` | `MAILBOX2_AP[0..3]` (B2A) |
| **`12 .. 15`** | **`0x70 .. 0x7C`** | **`MAILBOX2_BB[0..3]` (A2B)** |

### Linux GICv3 IRQs (TRM Table 1-3, `SPI = INTID - 32`)
- `irq_mailbox2_ap0..3`: INTID `109..112` → **`GIC_SPI 77..80`** (`IRQ_TYPE_LEVEL_HIGH`)
- `irq_rknn_c0..2`: INTID `142..144` → **`GIC_SPI 110..112`** (`IRQ_TYPE_LEVEL_HIGH`)
- When `NPU_M0` handles `C0_RKNN` (`NVIC IRQ 4`) while mainline `rocket.ko` is loaded, mask Linux's `GIC_SPI 110` via `disable_irq()` for the duration of the run to avoid competing interrupt clears.

---

## 5. 16 KB Unified I/D Cache & 64 KB TCM

### 16 KB Cache (`0x46F1_0000`)
- `NPU_GRF_CACHE_START` (`0xFD5A_2030`) resets to `0x000F0000` (`0xF000_0000`), and `NPU_GRF_CACHE_END` (`0xFD5A_2034`) resets to `0x000FEFFF` (`0xFEFF_FFFF`), automatically keeping all peripheral MMIO uncached.
- Enable sequence (TRM 9.5.4) in Write-Through mode (`cache_wt_en=1`, `cache_stb_en=0`, `cache_hb_en=1`, `cache_pmu_en=1`):
  1. Write `CACHE_CTRL (+0x00) = 0x67` (`cache_bypass=1 | cache_en=1`)
  2. Poll `CACHE_STATUS (+0x30)` bit 0 (`cache_init_finish == 1`) — completes in `~105 µs`
  3. Write `CACHE_CTRL (+0x00) = 0x27` (`cache_bypass=0`)
- Write-Through guarantees every `NPU_M0` write to the shared DDR `SHM` block is immediately visible to Linux without manual cache cleans.
- Before stopping `NPU_M0`, re-enable bypass (`bit 6`) and run a full flush (`bit 4`, poll `CACHE_STATUS` bit 2 `cache_flush_done`).

### 64 KB TCM (`CON3 = CON4 = 0xF6F0`)
- `BUS_SGRF_MCU_CON4` matches **post-remap** addresses (`0xF6F0_0000`).
- Although `0x46F0_0000` reaches `0xF6F0_0000` via the fixed peripheral window, that window is `Device XN` (Execute-Never).
- Setting **`BUS_SGRF_MCU_CON3 = 0xF6F0`** alongside **`BUS_SGRF_MCU_CON4 = 0xF6F0`** maps the executable `Normal WBWA` SRAM region **`0x2000_0000 – 0x2000_FFFF`** directly onto the 64 KB TCM (`0xF6F0_0000`), delivering zero-wait-state 396 MHz instruction fetch and read/write data access (`37.8×` faster than uncached DDR).

---

## 6. Upstream Path Considerations

The TF-A patch in `tfa/` is intentionally minimal for hardware bring-up. An upstreamable TF-A + Linux implementation should:
1. Replace raw `SET_CON(idx, val)` register writes with high-level semantic SMC calls (e.g., setting a validated boot address / TCM mapping) and validate every `CON0..4` window against Secure DDR, Secure SRAM (`0..4 KiB`, `960..1024 KiB`), and Secure MMIO boundaries.
2. Gracefully fall back when running under proprietary `rkbin` BL31 (`-2` / `SMC_UNK`).
3. Upstream the `mailbox2` (`0xFECE0000`) DT node and driver independently first, followed by a `remoteproc` or `rocket` RFC on `linux-rockchip` and `dri-devel`.

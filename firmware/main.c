/* SPDX-License-Identifier: MIT
 *
 * Bare-metal ARMv6-M firmware for the Rockchip RK3588 NPU_M0 (Cortex-M0 r0p0).
 *
 * Features verified on RK3588 silicon:
 *  - Interrupt-driven MAILBOX2 IPC via NVIC IRQ 12 (MAILBOX2_BB[0]) & WFI sleep
 *  - Direct RKNN Core 0 MMIO control (0x4DAB_0000 -> 0xFDAB_0000) & NVIC IRQ 4
 *  - Autonomous multi-task RKNN C0 batch chaining inside Rknn0_IRQHandler
 *  - 16 KB unified I/D Cache controller (0x46F1_0000) with hardware PMU counters
 *  - 64 KB zero-wait-state TCM execution at 0x2000_0000 (CON3 = CON4 = 0xF6F0)
 *  - Clean cache flush + interrupt-masked WFI halt for safe host core reset
 */

#include <stdint.h>

/* Cortex-M0 System Control Block & NVIC (ARMv6-M) */
#define SCB_CPUID		(*(volatile uint32_t *)0xE000ED00U)
#define NVIC_ISER		(*(volatile uint32_t *)0xE000E100U)
#define NVIC_ICER		(*(volatile uint32_t *)0xE000E180U)
#define NVIC_ICPR		(*(volatile uint32_t *)0xE000E280U)

/* Fixed Peripheral Window on NPU_M0: 0x4000_0000..0x5FFF_FFFF -> 0xF000_0000..0xFFFF_FFFF */
#define MAILBOX2_BASE		0x4ECE0000U
#define MBOX_A2B_INTEN		(*(volatile uint32_t *)(MAILBOX2_BASE + 0x00U))
#define MBOX_A2B_STATUS		(*(volatile uint32_t *)(MAILBOX2_BASE + 0x04U))
#define MBOX_A2B_CMD0		(*(volatile uint32_t *)(MAILBOX2_BASE + 0x08U))
#define MBOX_A2B_DAT0		(*(volatile uint32_t *)(MAILBOX2_BASE + 0x0CU))
#define MBOX_B2A_CMD0		(*(volatile uint32_t *)(MAILBOX2_BASE + 0x30U))
#define MBOX_B2A_DAT0		(*(volatile uint32_t *)(MAILBOX2_BASE + 0x34U))

/* NPU_M0 16 KB Unified I/D Cache Controller (SoC 0xF6F1_0000 -> M0 0x46F1_0000) */
#define CACHE_BASE		0x46F10000U
#define CACHE_CTRL		(*(volatile uint32_t *)(CACHE_BASE + 0x00U))
#define CACHE_STATUS		(*(volatile uint32_t *)(CACHE_BASE + 0x30U))
#define CACHE_PMU_RD_NUM	(*(volatile uint32_t *)(CACHE_BASE + 0x40U))
#define CACHE_PMU_WR_NUM	(*(volatile uint32_t *)(CACHE_BASE + 0x44U))
#define CACHE_PMU_SRAM_RD_HIT	(*(volatile uint32_t *)(CACHE_BASE + 0x48U))
#define CACHE_PMU_HB_RD_HIT	(*(volatile uint32_t *)(CACHE_BASE + 0x4CU))
#define CACHE_REVISION		(*(volatile uint32_t *)(CACHE_BASE + 0xF0U))

/* 64 KB TCM mapped via BUS_SGRF_MCU_CON3=0xF6F0, CON4=0xF6F0:
 *  - 0x2000_0000: Normal WBWA executable SRAM region
 *  - 0x46F0_0000: Device XN data alias via fixed peripheral window
 */
#define TCM_EXEC_BASE		0x20000000U
#define TCM_DATA_ALIAS		0x46F00000U
#define TCM_CODE_ADDR		0x20001000U
#define TCM_ARRAY_ADDR		0x20002000U

/* RKNN Core 0 MMIO via fixed window: 0x4DAB_0000 -> 0xFDAB_0000
 * WARNING: Never touch 0x4DAB_2xxx (undecoded gap hangs the interconnect).
 */
#define RKNN0_BASE		0x4DAB0000U
#define RKNN0_PC_VERSION	(*(volatile uint32_t *)(RKNN0_BASE + 0x0000U))
#define RKNN0_PC_VERSION_NUM	(*(volatile uint32_t *)(RKNN0_BASE + 0x0004U))
#define RKNN0_PC_OP_ENABLE	(*(volatile uint32_t *)(RKNN0_BASE + 0x0008U))
#define RKNN0_PC_BASE_ADDR	(*(volatile uint32_t *)(RKNN0_BASE + 0x0010U))
#define RKNN0_PC_REG_AMOUNTS	(*(volatile uint32_t *)(RKNN0_BASE + 0x0014U))
#define RKNN0_PC_INT_MASK	(*(volatile uint32_t *)(RKNN0_BASE + 0x0020U))
#define RKNN0_PC_INT_CLEAR	(*(volatile uint32_t *)(RKNN0_BASE + 0x0024U))
#define RKNN0_PC_INT_RAW_STATUS	(*(volatile uint32_t *)(RKNN0_BASE + 0x002CU))
#define RKNN0_PC_TASK_CON	(*(volatile uint32_t *)(RKNN0_BASE + 0x0030U))
#define RKNN0_PC_TASK_DMA_BASE	(*(volatile uint32_t *)(RKNN0_BASE + 0x0034U))
#define RKNN0_CNA_S_POINTER	(*(volatile uint32_t *)(RKNN0_BASE + 0x1004U))
#define RKNN0_CORE_S_POINTER	(*(volatile uint32_t *)(RKNN0_BASE + 0x3004U))

#define RKNN0_IRQ_MASK_BITS	0x00013F00U /* DPU0/1 | PPU0/1 | DMA_ERR | 0x10000 */
#define RKNN0_IRQ_ERR_BITS	0x00013000U

/* NPU_M0 Direct External IRQs (RK3588 TRM Part 1, Table 9-8) */
#define NPU_M0_IRQ_RKNN0	4U
#define NPU_M0_IRQ_MBOX2_BB0	12U

/* MAILBOX2 IPC Command IDs */
#define CMD_BOOT_READY		0x8000U
#define CMD_PING		0x0001U
#define CMD_ECHO_XOR		0x0002U
#define CMD_GET_CPUID		0x0003U
#define CMD_READ_RKNN0_VER	0x0010U
#define CMD_RUN_RKNN0		0x0011U
#define CMD_RUN_RKNN0_BATCH	0x0012U
#define CMD_CPU_BENCH_DDR	0x0020U
#define CMD_ENABLE_CACHE	0x0021U
#define CMD_CPU_BENCH_TCM	0x0022U
#define CMD_READ_CACHE_PMU	0x0023U
#define CMD_SLEEP_HALT		0x00FFU
#define CMD_REPLY_FLAG		0x8000U

/* DDR scratch array (+0xE400) and shared host/M0 status struct (+0xF000) */
#define DDR_ARRAY_ADDR		0x0000E400U
#define SHM_ADDR		0x0000F000U
#define SHM_MAGIC_OK		0x4D304F4BU /* "M0OK" */
#define SHM_MAGIC_FAULT		0xDEADF00DU

struct npu_cm0_shm {
	uint32_t magic;
	uint32_t version;
	uint32_t cpuid;
	uint32_t mbox_irq_count;
	uint32_t rknn_irq_count;
	uint32_t rknn_ver;
	uint32_t rknn_ver_num;
	uint32_t regcmd_iova;
	uint32_t regcmd_count;
	uint32_t batch_done;
	uint32_t cache_rev;
	uint32_t cache_ctrl;
	uint32_t cache_status;
	uint32_t pmu_rd_num;
	uint32_t pmu_wr_num;
	uint32_t pmu_sram_rd_hit;
	uint32_t pmu_hb_rd_hit;
	uint32_t tcm_probe_2000;
	uint32_t tcm_probe_46f0;
	uint32_t tcm_fn_bytes;
	uint32_t halted;
	uint32_t fault_magic;
	uint32_t fault_ipsr;
};

#define SHM ((volatile struct npu_cm0_shm *)SHM_ADDR)

extern uint32_t _estack;
extern uint32_t __bss_start;
extern uint32_t __bss_end;
extern uint32_t __tcm_bench_start;
extern uint32_t __tcm_bench_end;

static volatile uint32_t g_halt_req;
static volatile uint32_t g_batch_remaining;
static volatile uint32_t g_active_cmd;
static volatile uint32_t g_cache_enabled;
static uint32_t g_regcmd_iova;
static uint32_t g_regcmd_count;

static inline void dsb(void)
{
	__asm__ volatile ("dsb" ::: "memory");
}

static inline void isb(void)
{
	__asm__ volatile ("isb" ::: "memory");
}

/* Position-independent Thumb-1 compute/memory benchmark copied into 64 KB TCM */
__attribute__((noinline, section(".tcm_bench")))
uint32_t bench_kernel(volatile uint32_t *arr, uint32_t iters)
{
	uint32_t acc = 0x12345678U;
	uint32_t i;

	for (i = 0U; i < 64U; i++)
		arr[i] = i * 3U + 1U;

	for (i = 0U; i < iters; i++) {
		uint32_t idx = i & 63U;
		uint32_t v = arr[idx];
		acc = ((acc << 5) ^ (acc >> 3)) + v + i;
		arr[idx] = acc;
	}
	return acc;
}

void Reset_Handler(void);
void Fault_Handler(void);
void Default_Handler(void);
void Rknn0_IRQHandler(void);
void Mbox2_BB0_IRQHandler(void);

__attribute__((section(".vectors"), used))
const uint32_t vector_table[32] = {
	(uint32_t)&_estack,		/* 0: Initial MSP */
	(uint32_t)Reset_Handler,	/* 1: Reset */
	(uint32_t)Fault_Handler,	/* 2: NMI */
	(uint32_t)Fault_Handler,	/* 3: HardFault */
	0, 0, 0, 0, 0, 0, 0,		/* 4..10: Reserved */
	(uint32_t)Default_Handler,	/* 11: SVCall */
	0, 0,				/* 12..13: Reserved */
	(uint32_t)Default_Handler,	/* 14: PendSV */
	(uint32_t)Default_Handler,	/* 15: SysTick */
	/* 16..31: NPU_M0 Direct External IRQs 0..15 */
	(uint32_t)Default_Handler,	/* IRQ 0: Timer0_NPU */
	(uint32_t)Default_Handler,	/* IRQ 1: Timer1_NPU */
	(uint32_t)Default_Handler,	/* IRQ 2: PVTM_NPU */
	(uint32_t)Default_Handler,	/* IRQ 3: WDT_NPU */
	(uint32_t)Rknn0_IRQHandler,	/* IRQ 4: C0_RKNN */
	(uint32_t)Default_Handler,	/* IRQ 5: C1_RKNN */
	(uint32_t)Default_Handler,	/* IRQ 6: C2_RKNN */
	(uint32_t)Default_Handler,	/* IRQ 7: CACHE_NPU */
	(uint32_t)Default_Handler,	/* IRQ 8: MAILBOX2_AP[0] */
	(uint32_t)Default_Handler,	/* IRQ 9: MAILBOX2_AP[1] */
	(uint32_t)Default_Handler,	/* IRQ 10: MAILBOX2_AP[2] */
	(uint32_t)Default_Handler,	/* IRQ 11: MAILBOX2_AP[3] */
	(uint32_t)Mbox2_BB0_IRQHandler,	/* IRQ 12: MAILBOX2_BB[0] */
	(uint32_t)Default_Handler,	/* IRQ 13: MAILBOX2_BB[1] */
	(uint32_t)Default_Handler,	/* IRQ 14: MAILBOX2_BB[2] */
	(uint32_t)Default_Handler,	/* IRQ 15: MAILBOX2_BB[3] */
};

void Fault_Handler(void)
{
	uint32_t ipsr;
	__asm__ volatile ("mrs %0, ipsr" : "=r"(ipsr));
	SHM->fault_ipsr = ipsr;
	SHM->fault_magic = SHM_MAGIC_FAULT;
	dsb();
	__asm__ volatile ("cpsid i" ::: "memory");
	for (;;)
		__asm__ volatile ("wfi");
}

void Default_Handler(void)
{
	Fault_Handler();
}

static void mbox_reply(uint32_t cmd, uint32_t dat)
{
	/* TRM 16.3.1: write CMD then DAT in order to raise B2A interrupt */
	MBOX_B2A_CMD0 = cmd;
	MBOX_B2A_DAT0 = dat;
	dsb();
}

static void rknn0_submit(uint32_t regcmd_iova, uint32_t regcmd_count)
{
	RKNN0_PC_BASE_ADDR = 0x1U;
	RKNN0_CNA_S_POINTER = 0xEU;
	RKNN0_CORE_S_POINTER = 0xEU;

	RKNN0_PC_BASE_ADDR = regcmd_iova;
	RKNN0_PC_REG_AMOUNTS = ((regcmd_count + 1U) / 2U) - 1U;

	RKNN0_PC_INT_MASK = RKNN0_IRQ_MASK_BITS;
	RKNN0_PC_INT_CLEAR = RKNN0_IRQ_MASK_BITS;

	/* RESERVED_0(1)<<14 | TASK_COUNT_CLEAR(1)<<13 | TASK_PP_EN(1)<<12 | TASK_NUMBER(1) */
	RKNN0_PC_TASK_CON = 0x7001U;
	RKNN0_PC_TASK_DMA_BASE = 0x0U;
	dsb();

	RKNN0_PC_OP_ENABLE = 0x1U;
	dsb();
}

void Rknn0_IRQHandler(void)
{
	uint32_t raw_sts = RKNN0_PC_INT_RAW_STATUS;

	RKNN0_PC_OP_ENABLE = 0x0U;
	RKNN0_PC_INT_MASK = 0x0U;
	RKNN0_PC_INT_CLEAR = 0x1FFFFU;
	(void)RKNN0_PC_INT_RAW_STATUS;

	SHM->rknn_irq_count = SHM->rknn_irq_count + 1U;
	SHM->batch_done = SHM->batch_done + 1U;
	dsb();

	/* Autonomous batch chaining: immediately launch next task without host wakeup */
	if ((raw_sts & RKNN0_IRQ_ERR_BITS) == 0U && g_batch_remaining > 1U) {
		g_batch_remaining--;
		rknn0_submit(g_regcmd_iova, g_regcmd_count);
		return;
	}

	g_batch_remaining = 0U;
	mbox_reply(g_active_cmd | CMD_REPLY_FLAG, raw_sts);
}

static void cache_disable_and_flush(void)
{
	if (!g_cache_enabled)
		return;
	/* Enter bypass, flush and invalidate all lines (TRM 9.5.5) */
	CACHE_CTRL = (1U << 6) | (1U << 2) | (1U << 1) | (1U << 0);
	dsb();
	CACHE_CTRL = (1U << 6) | (1U << 4) | (1U << 2) | (1U << 1) | (1U << 0);
	while ((CACHE_STATUS & (1U << 2)) == 0U)
		;
	CACHE_CTRL = (1U << 6) | (1U << 2) | (1U << 1) | (1U << 0);
	dsb();
	g_cache_enabled = 0U;
}

void Mbox2_BB0_IRQHandler(void)
{
	uint32_t sts = MBOX_A2B_STATUS;

	if (sts & 1U) {
		uint32_t cmd = MBOX_A2B_CMD0;
		uint32_t dat = MBOX_A2B_DAT0;

		MBOX_A2B_STATUS = 1U;
		(void)MBOX_A2B_STATUS;

		SHM->mbox_irq_count = SHM->mbox_irq_count + 1U;

		switch (cmd) {
		case CMD_PING:
			mbox_reply(cmd | CMD_REPLY_FLAG, dat + 1U);
			break;

		case CMD_ECHO_XOR:
			mbox_reply(cmd | CMD_REPLY_FLAG, dat ^ 0xA5A55A5AU);
			break;

		case CMD_GET_CPUID:
			mbox_reply(cmd | CMD_REPLY_FLAG, SCB_CPUID);
			break;

		case CMD_READ_RKNN0_VER: {
			uint32_t v = RKNN0_PC_VERSION;
			uint32_t vn = RKNN0_PC_VERSION_NUM;
			SHM->rknn_ver = v;
			SHM->rknn_ver_num = vn;
			dsb();
			mbox_reply(cmd | CMD_REPLY_FLAG, v + (vn & 0xFFFFU));
			break;
		}

		case CMD_RUN_RKNN0:
			g_active_cmd = cmd;
			g_batch_remaining = 1U;
			SHM->batch_done = 0U;
			rknn0_submit(g_regcmd_iova, g_regcmd_count);
			break;

		case CMD_RUN_RKNN0_BATCH:
			if (dat == 0U || dat > 200U) {
				mbox_reply(cmd | CMD_REPLY_FLAG, 0xBAD00001U);
				break;
			}
			g_active_cmd = cmd;
			g_batch_remaining = dat;
			SHM->batch_done = 0U;
			rknn0_submit(g_regcmd_iova, g_regcmd_count);
			break;

		case CMD_CPU_BENCH_DDR: {
			uint32_t acc = bench_kernel((volatile uint32_t *)DDR_ARRAY_ADDR, dat);
			mbox_reply(cmd | CMD_REPLY_FLAG, acc);
			break;
		}

		case CMD_ENABLE_CACHE: {
			uint32_t rev = CACHE_REVISION;
			SHM->cache_rev = rev;
			/* TRM 9.5.4: Write-Through (wt=1, stb=0), hot-buf=1, PMU=1, bypass=1, en=1 */
			CACHE_CTRL = (1U << 6) | (1U << 5) | (1U << 2) | (1U << 1) | (1U << 0);
			dsb();
			while ((CACHE_STATUS & 1U) == 0U)
				;
			/* Clear bypass bit -> 16 KB unified I/D Cache active */
			CACHE_CTRL = (1U << 5) | (1U << 2) | (1U << 1) | (1U << 0);
			dsb();
			isb();
			g_cache_enabled = 1U;
			SHM->cache_ctrl = CACHE_CTRL;
			SHM->cache_status = CACHE_STATUS;
			dsb();
			mbox_reply(cmd | CMD_REPLY_FLAG, rev);
			break;
		}

		case CMD_CPU_BENCH_TCM: {
			volatile uint32_t *tcm_exec = (volatile uint32_t *)TCM_EXEC_BASE;
			volatile uint32_t *tcm_alias = (volatile uint32_t *)TCM_DATA_ALIAS;
			const uint32_t *src = &__tcm_bench_start;
			volatile uint32_t *dst = (volatile uint32_t *)TCM_CODE_ADDR;
			uint32_t words = (uint32_t)(&__tcm_bench_end - &__tcm_bench_start);
			uint32_t i, acc = 0U;

			*tcm_exec = 0xA55A1234U;
			dsb();
			SHM->tcm_probe_2000 = *tcm_exec;
			SHM->tcm_probe_46f0 = *tcm_alias;
			SHM->tcm_fn_bytes = words * 4U;

			if (SHM->tcm_probe_2000 == 0xA55A1234U && words > 0U && words < 512U) {
				uint32_t (*fn)(volatile uint32_t *, uint32_t);
				for (i = 0U; i < words; i++)
					dst[i] = src[i];
				dsb();
				isb();
				fn = (uint32_t (*)(volatile uint32_t *, uint32_t))(TCM_CODE_ADDR | 1U);
				acc = fn((volatile uint32_t *)TCM_ARRAY_ADDR, dat);
			}
			dsb();
			mbox_reply(cmd | CMD_REPLY_FLAG, acc);
			break;
		}

		case CMD_READ_CACHE_PMU:
			SHM->pmu_rd_num = CACHE_PMU_RD_NUM;
			SHM->pmu_wr_num = CACHE_PMU_WR_NUM;
			SHM->pmu_sram_rd_hit = CACHE_PMU_SRAM_RD_HIT;
			SHM->pmu_hb_rd_hit = CACHE_PMU_HB_RD_HIT;
			dsb();
			mbox_reply(cmd | CMD_REPLY_FLAG, SHM->pmu_rd_num);
			break;

		case CMD_SLEEP_HALT:
			cache_disable_and_flush();
			g_halt_req = 1U;
			NVIC_ICER = (1U << NPU_M0_IRQ_RKNN0) | (1U << NPU_M0_IRQ_MBOX2_BB0);
			SHM->halted = 1U;
			dsb();
			mbox_reply(cmd | CMD_REPLY_FLAG, SHM->rknn_irq_count);
			break;

		default:
			mbox_reply(cmd | CMD_REPLY_FLAG, 0xBAD00000U | (cmd & 0xFFFFU));
			break;
		}
	}
}

void Reset_Handler(void)
{
	volatile uint32_t *p;
	uint32_t cpuid;

	for (p = &__bss_start; p < &__bss_end; p++)
		*p = 0;

	/* Latch host-provided RKNN regcmd metadata before enabling cache */
	g_regcmd_iova = SHM->regcmd_iova;
	g_regcmd_count = SHM->regcmd_count;
	g_halt_req = 0U;
	g_batch_remaining = 0U;
	g_active_cmd = 0U;
	g_cache_enabled = 0U;

	cpuid = SCB_CPUID;
	SHM->version = 1U;
	SHM->cpuid = cpuid;
	SHM->mbox_irq_count = 0U;
	SHM->rknn_irq_count = 0U;
	SHM->batch_done = 0U;
	SHM->halted = 0U;
	SHM->fault_magic = 0U;
	SHM->fault_ipsr = 0U;
	SHM->magic = SHM_MAGIC_OK;
	dsb();

	MBOX_A2B_STATUS = 0xFU;
	MBOX_A2B_INTEN = 0x1U;
	NVIC_ICPR = (1U << NPU_M0_IRQ_RKNN0) | (1U << NPU_M0_IRQ_MBOX2_BB0);
	NVIC_ISER = (1U << NPU_M0_IRQ_RKNN0) | (1U << NPU_M0_IRQ_MBOX2_BB0);
	dsb();
	__asm__ volatile ("cpsie i" ::: "memory");

	mbox_reply(CMD_BOOT_READY, cpuid);

	while (!g_halt_req)
		__asm__ volatile ("wfi");

	__asm__ volatile ("cpsid i" ::: "memory");
	dsb();
	for (;;)
		__asm__ volatile ("wfi");
}

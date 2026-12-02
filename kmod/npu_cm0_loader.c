// SPDX-License-Identifier: GPL-2.0
/*
 * RK3588 NPU_M0 (Cortex-M0) loader and end-to-end hardware verification module.
 *
 * Demonstrates:
 *  1. EL3 SiP SMC (0x82000028) programming of BUS_SGRF_MCU_CON0/CON3/CON4
 *  2. Bidirectional interrupt-driven MAILBOX2 IPC (GIC_SPI 77 <-> NVIC IRQ 12)
 *  3. Direct NPU_M0 control of RKNN Core 0 (0x4DAB_0000) & NVIC IRQ 4 handling
 *     with bit-exact FP16 2x2 MaxPool verification
 *  4. Autonomous M0-chained multi-task RKNN C0 batch dispatch (1 host IRQ)
 *  5. 16 KB unified I/D Cache (PMU hit rate) and 64 KB zero-wait-state TCM
 *     execution benchmarks
 *  6. Safe WFI/sleeping handshake prior to core-only reset assertion
 */

#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <dt-bindings/interrupt-controller/arm-gic.h>

#include "../firmware/npu_cm0_fw.h"

#define RK_SIP_MCU_CFG			0x82000028UL
#define RK_MCU_NPU_SET_CON		0x30UL
#define RK_MCU_NPU_GET_CON		0x31UL
#define RK_MCU_NPU_INFO			0x32UL
#define RK_MCU_NPU_MAGIC		0x4e505530UL

#define CRU_PHYS_BASE			0xfd7c0000UL
#define CRU_GATE_CON30			0x0878
#define CRU_SOFTRST_CON16		0x0a40
#define CRU_SOFTRST_CON30		0x0a78

#define NPU_GRF_PHYS_BASE		0xfd5a2000UL
#define NPU_GRF_NPU_STS			0x0028

#define MAILBOX2_PHYS_BASE		0xfece0000UL
#define MBOX_A2B_INTEN			0x0000
#define MBOX_A2B_STATUS			0x0004
#define MBOX_A2B_CMD0			0x0008
#define MBOX_A2B_DAT0			0x000c
#define MBOX_B2A_INTEN			0x0028
#define MBOX_B2A_STATUS			0x002c
#define MBOX_B2A_CMD0			0x0030
#define MBOX_B2A_DAT0			0x0034

/* RK3588 TRM Part 1, Table 1-3: irq_mailbox2_ap0 = INTID 109 = GIC_SPI 77 */
#define MBOX2_AP0_GIC_SPI		77

#define CMD_BOOT_READY			0x8000U
#define CMD_PING			0x0001U
#define CMD_ECHO_XOR			0x0002U
#define CMD_GET_CPUID			0x0003U
#define CMD_READ_RKNN0_VER		0x0010U
#define CMD_RUN_RKNN0			0x0011U
#define CMD_RUN_RKNN0_BATCH		0x0012U
#define CMD_CPU_BENCH_DDR		0x0020U
#define CMD_ENABLE_CACHE		0x0021U
#define CMD_CPU_BENCH_TCM		0x0022U
#define CMD_READ_CACHE_PMU		0x0023U
#define CMD_SLEEP_HALT			0x00FFU
#define CMD_REPLY_FLAG			0x8000U

#define SHM_OFFSET			0xf000U

/* RK3588 PPU regcmd encoding (standalone PPU + PPU_RDMA FP16 pooling) */
#define NPUOP(op, value, reg) \
	((((u64)((op) & 0xffffU)) << 48) | (((u64)((value) & 0xffffffffU)) << 16) | ((u64)((reg) & 0xffffU)))

#define OP_NONE				0x0000U
#define OP_40				0x0041U
#define OP_ENABLE			0x0081U
#define OP_REG_PC			0x0101U
#define OP_REG_PPU			0x4001U
#define OP_REG_PPU_RDMA			0x8001U

#define PC_OPERATION_ENABLE		0x0008U
#define PC_REGISTER_AMOUNTS		0x0014U

#define PPU_S_POINTER			0x6004U
#define PPU_DATA_CUBE_IN_WIDTH		0x600CU
#define PPU_DATA_CUBE_IN_HEIGHT		0x6010U
#define PPU_DATA_CUBE_IN_CHANNEL	0x6014U
#define PPU_DATA_CUBE_OUT_WIDTH		0x6018U
#define PPU_DATA_CUBE_OUT_HEIGHT	0x601CU
#define PPU_DATA_CUBE_OUT_CHANNEL	0x6020U
#define PPU_OPERATION_MODE_CFG		0x6024U
#define PPU_POOLING_KERNEL_CFG		0x6034U
#define PPU_RECIP_KERNEL_WIDTH		0x6038U
#define PPU_RECIP_KERNEL_HEIGHT		0x603CU
#define PPU_POOLING_PADDING_CFG		0x6040U
#define PPU_PADDING_VALUE_1_CFG		0x6044U
#define PPU_PADDING_VALUE_2_CFG		0x6048U
#define PPU_DST_BASE_ADDR		0x6070U
#define PPU_DST_SURF_STRIDE		0x607CU
#define PPU_DATA_FORMAT			0x6084U
#define PPU_MISC_CTRL			0x60DCU

#define PPU_RDMA_S_POINTER		0x7004U
#define PPU_RDMA_CUBE_IN_WIDTH		0x700CU
#define PPU_RDMA_CUBE_IN_HEIGHT		0x7010U
#define PPU_RDMA_CUBE_IN_CHANNEL	0x7014U
#define PPU_RDMA_SRC_BASE_ADDR		0x701CU
#define PPU_RDMA_SRC_LINE_STRIDE	0x7024U
#define PPU_RDMA_SRC_SURF_STRIDE	0x7028U
#define PPU_RDMA_DATA_FORMAT		0x7030U

struct npu_cm0_shm {
	u32 magic;
	u32 version;
	u32 cpuid;
	u32 mbox_irq_count;
	u32 rknn_irq_count;
	u32 rknn_ver;
	u32 rknn_ver_num;
	u32 regcmd_iova;
	u32 regcmd_count;
	u32 batch_done;
	u32 cache_rev;
	u32 cache_ctrl;
	u32 cache_status;
	u32 pmu_rd_num;
	u32 pmu_wr_num;
	u32 pmu_sram_rd_hit;
	u32 pmu_hb_rd_hit;
	u32 tcm_probe_2000;
	u32 tcm_probe_46f0;
	u32 tcm_fn_bytes;
	u32 halted;
	u32 fault_magic;
	u32 fault_ipsr;
};

static int ipc_iters = 100;
module_param(ipc_iters, int, 0444);
MODULE_PARM_DESC(ipc_iters, "Number of MAILBOX2 PING round-trips to measure");

static int batch_count = 50;
module_param(batch_count, int, 0444);
MODULE_PARM_DESC(batch_count, "Number of autonomous M0-chained RKNN C0 tasks");

static int cpu_iters = 20000;
module_param(cpu_iters, int, 0444);
MODULE_PARM_DESC(cpu_iters, "Loop iterations for DDR vs Cache vs TCM CPU benchmark");

static char report[3072];
static size_t report_len;
module_param_string(report, report, sizeof(report), 0444);

static void rep_add(const char *fmt, ...)
{
	va_list ap;
	int n;

	if (report_len >= sizeof(report) - 1)
		return;

	va_start(ap, fmt);
	n = vscnprintf(report + report_len, sizeof(report) - report_len, fmt, ap);
	va_end(ap);

	if (n > 0) {
		pr_info("npu_cm0: %.*s", n, report + report_len);
		report_len += n;
	}
}

/* RK3588 CRU clock IDs (dt-bindings/clock/rockchip,rk3588-cru.h) */
static const u32 npu_cm0_clk_ids[] = {
	280, /* HCLK_NPU_CM0_ROOT */
	281, /* FCLK_NPU_CM0_CORE */
	282, /* CLK_NPU_CM0_RTC */
	284, /* PCLK_NPU_GRF */
	70,  /* PCLK_MAILBOX2 */
};

static struct platform_device *g_npu_pdev;
static struct platform_device *g_dma_pdev;
static struct clk *g_clks[ARRAY_SIZE(npu_cm0_clk_ids)];
static void __iomem *g_cru;
static void __iomem *g_npu_grf;
static void __iomem *g_mbox2;
static void *g_dma_virt;
static dma_addr_t g_dma_phys;
static size_t g_align_off;
static void *g_npu_virt;
static dma_addr_t g_npu_iova;
static bool g_pm_active;
static bool g_mcu_running;
static int g_rknn0_irq = -1;
static bool g_rknn0_irq_disabled;

static unsigned int g_mbox_irq;
static bool g_irq_registered;
static DECLARE_COMPLETION(g_mbox_done);
static atomic_t g_ap_irq_count = ATOMIC_INIT(0);
static u32 g_rx_cmd;
static u32 g_rx_dat;

static irqreturn_t npu_cm0_mbox_isr(int irq, void *dev_id)
{
	u32 sts = readl(g_mbox2 + MBOX_B2A_STATUS);

	if (!(sts & 1U))
		return IRQ_NONE;

	g_rx_cmd = readl(g_mbox2 + MBOX_B2A_CMD0);
	g_rx_dat = readl(g_mbox2 + MBOX_B2A_DAT0);

	/* Clear level-high B2A ch0 status (W1C) and flush posted write */
	writel(1U, g_mbox2 + MBOX_B2A_STATUS);
	(void)readl(g_mbox2 + MBOX_B2A_STATUS);

	atomic_inc(&g_ap_irq_count);
	complete(&g_mbox_done);
	return IRQ_HANDLED;
}

static int npu_cm0_send_rpc(u32 cmd, u32 dat, u32 *out_cmd, u32 *out_dat, u64 *rtt_ns)
{
	ktime_t t0;
	unsigned long rem;

	reinit_completion(&g_mbox_done);
	t0 = ktime_get();

	writel(cmd, g_mbox2 + MBOX_A2B_CMD0);
	writel(dat, g_mbox2 + MBOX_A2B_DAT0);

	rem = wait_for_completion_timeout(&g_mbox_done, msecs_to_jiffies(2000));
	if (rtt_ns)
		*rtt_ns = (u64)ktime_to_ns(ktime_sub(ktime_get(), t0));
	if (!rem)
		return -ETIMEDOUT;

	if (out_cmd)
		*out_cmd = g_rx_cmd;
	if (out_dat)
		*out_dat = g_rx_dat;
	return 0;
}

static u32 build_maxpool2x2_fp16_regcmd(u64 *ops, u32 input_iova, u32 output_iova)
{
	const u32 iw = 2, ih = 2, ow = 1, oh = 1, c = 8;
	const u32 in_line_stride = iw * 8 * 2;
	const u32 in_surf_stride = ih * iw * 8 * 2;
	const u32 out_surf_stride = oh * ow * 8 * 2;
	const u32 kcfg = 1U | (1U << 8) | (1U << 16) | (1U << 20);
	u32 i = 0;

	ops[i++] = NPUOP(OP_REG_PPU,      0xE, PPU_S_POINTER);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, 0xE, PPU_RDMA_S_POINTER);

	ops[i++] = NPUOP(OP_REG_PPU, iw - 1, PPU_DATA_CUBE_IN_WIDTH);
	ops[i++] = NPUOP(OP_REG_PPU, ih - 1, PPU_DATA_CUBE_IN_HEIGHT);
	ops[i++] = NPUOP(OP_REG_PPU, c  - 1, PPU_DATA_CUBE_IN_CHANNEL);
	ops[i++] = NPUOP(OP_REG_PPU, ow - 1, PPU_DATA_CUBE_OUT_WIDTH);
	ops[i++] = NPUOP(OP_REG_PPU, oh - 1, PPU_DATA_CUBE_OUT_HEIGHT);
	ops[i++] = NPUOP(OP_REG_PPU, c  - 1, PPU_DATA_CUBE_OUT_CHANNEL);

	ops[i++] = NPUOP(OP_REG_PPU, (1U << 4) | 1U, PPU_OPERATION_MODE_CFG);
	ops[i++] = NPUOP(OP_REG_PPU, kcfg, PPU_POOLING_KERNEL_CFG);
	ops[i++] = NPUOP(OP_REG_PPU, 0U, PPU_RECIP_KERNEL_WIDTH);
	ops[i++] = NPUOP(OP_REG_PPU, 0U, PPU_RECIP_KERNEL_HEIGHT);
	ops[i++] = NPUOP(OP_REG_PPU, 0U, PPU_POOLING_PADDING_CFG);
	ops[i++] = NPUOP(OP_REG_PPU, 0U, PPU_PADDING_VALUE_1_CFG);
	ops[i++] = NPUOP(OP_REG_PPU, 0U, PPU_PADDING_VALUE_2_CFG);

	ops[i++] = NPUOP(OP_REG_PPU, output_iova, PPU_DST_BASE_ADDR);
	ops[i++] = NPUOP(OP_REG_PPU, out_surf_stride, PPU_DST_SURF_STRIDE);
	ops[i++] = NPUOP(OP_REG_PPU, out_surf_stride | 0x2U, PPU_DATA_FORMAT);
	ops[i++] = NPUOP(OP_REG_PPU, 0x3U, PPU_MISC_CTRL);

	ops[i++] = NPUOP(OP_REG_PPU_RDMA, iw - 1, PPU_RDMA_CUBE_IN_WIDTH);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, ih - 1, PPU_RDMA_CUBE_IN_HEIGHT);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, c  - 1, PPU_RDMA_CUBE_IN_CHANNEL);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, input_iova, PPU_RDMA_SRC_BASE_ADDR);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, in_line_stride, PPU_RDMA_SRC_LINE_STRIDE);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, in_surf_stride, PPU_RDMA_SRC_SURF_STRIDE);
	ops[i++] = NPUOP(OP_REG_PPU_RDMA, 0x2U, PPU_RDMA_DATA_FORMAT);

	ops[i++] = NPUOP(OP_NONE, 0x0U, 0x0U);
	ops[i++] = NPUOP(OP_REG_PC, 0x0U, PC_REGISTER_AMOUNTS);
	ops[i++] = NPUOP(OP_40, 0x0U, 0x0U);
	ops[i++] = NPUOP(OP_ENABLE, 0x60U, PC_OPERATION_ENABLE);
	return i;
}

static int npu_cm0_get_clks(void)
{
	struct device_node *cru_np = of_find_compatible_node(NULL, NULL, "rockchip,rk3588-cru");
	unsigned int i;
	int ret;

	if (!cru_np)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(npu_cm0_clk_ids); i++) {
		struct of_phandle_args clkspec = {
			.np = cru_np,
			.args_count = 1,
			.args = { npu_cm0_clk_ids[i] },
		};
		struct clk *clk = of_clk_get_from_provider(&clkspec);

		if (IS_ERR(clk)) {
			ret = PTR_ERR(clk);
			goto err_put;
		}
		ret = clk_prepare_enable(clk);
		if (ret) {
			clk_put(clk);
			goto err_put;
		}
		g_clks[i] = clk;
	}
	of_node_put(cru_np);
	return 0;

err_put:
	while (i--) {
		if (g_clks[i]) {
			clk_disable_unprepare(g_clks[i]);
			clk_put(g_clks[i]);
			g_clks[i] = NULL;
		}
	}
	of_node_put(cru_np);
	return ret;
}

static void npu_cm0_cleanup(void)
{
	unsigned int i;

	if (g_mbox2) {
		writel(0, g_mbox2 + MBOX_B2A_INTEN);
		writel(0, g_mbox2 + MBOX_A2B_INTEN);
		writel(0xf, g_mbox2 + MBOX_B2A_STATUS);
		writel(0xf, g_mbox2 + MBOX_A2B_STATUS);
		(void)readl(g_mbox2 + MBOX_B2A_STATUS);
	}
	if (g_irq_registered) {
		free_irq(g_mbox_irq, &g_mbox_done);
		g_irq_registered = false;
	}
	if (g_mbox_irq) {
		irq_dispose_mapping(g_mbox_irq);
		g_mbox_irq = 0;
	}
	if (g_mcu_running && g_cru) {
		/* Assert ONLY core reset bit 3 (leave BIU bit 2 = 0) */
		writel(0x00080008, g_cru + CRU_SOFTRST_CON30);
		udelay(20);
		g_mcu_running = false;
	}
	if (g_rknn0_irq_disabled && g_rknn0_irq >= 0) {
		enable_irq(g_rknn0_irq);
		g_rknn0_irq_disabled = false;
	}
	if (g_npu_virt && g_npu_pdev) {
		dma_free_coherent(&g_npu_pdev->dev, SZ_16K, g_npu_virt, g_npu_iova);
		g_npu_virt = NULL;
	}
	if (g_dma_virt && g_dma_pdev) {
		dma_free_coherent(&g_dma_pdev->dev, SZ_128K, g_dma_virt, g_dma_phys);
		g_dma_virt = NULL;
	}
	if (g_dma_pdev) {
		platform_device_unregister(g_dma_pdev);
		g_dma_pdev = NULL;
	}
	if (g_mbox2) {
		iounmap(g_mbox2);
		g_mbox2 = NULL;
	}
	if (g_npu_grf) {
		iounmap(g_npu_grf);
		g_npu_grf = NULL;
	}
	if (g_cru) {
		iounmap(g_cru);
		g_cru = NULL;
	}
	for (i = 0; i < ARRAY_SIZE(g_clks); i++) {
		if (g_clks[i]) {
			clk_disable_unprepare(g_clks[i]);
			clk_put(g_clks[i]);
			g_clks[i] = NULL;
		}
	}
	if (g_pm_active && g_npu_pdev) {
		pm_runtime_put_autosuspend(&g_npu_pdev->dev);
		g_pm_active = false;
	}
	if (g_npu_pdev) {
		put_device(&g_npu_pdev->dev);
		g_npu_pdev = NULL;
	}
}

static int __init npu_cm0_init(void)
{
	static const u16 test_in[4][8] = {
		{ 0x3C00, 0x4500, 0xBC00, 0x3C00, 0x3800, 0x4900, 0xBC00, 0x3C00 },
		{ 0x4000, 0xBC00, 0x4600, 0x4000, 0x4800, 0x3C00, 0xBC00, 0x4000 },
		{ 0x4200, 0x3800, 0x3C00, 0x4700, 0x4400, 0x4000, 0x5140, 0x4200 },
		{ 0x4400, 0x4000, 0x4000, 0xBC00, 0x4200, 0x4200, 0x3800, 0x4900 },
	};
	static const u16 expect_out[8] = {
		0x4400, 0x4500, 0x4600, 0x4700, 0x4800, 0x4900, 0x5140, 0x4900,
	};
	struct arm_smccc_res res;
	struct device_node *npu_np, *gic_np;
	struct of_phandle_args oirq;
	struct platform_device_info pinfo = {
		.name = "npu-cm0-dma",
		.id = PLATFORM_DEVID_NONE,
		.dma_mask = DMA_BIT_MASK(32),
	};
	dma_addr_t aligned_phys;
	void *aligned_virt;
	volatile struct npu_cm0_shm *shm;
	u64 regcmd_buf[32];
	u16 out_vals[8];
	u32 regcmd_cnt, con0_val, rcmd, rdat, sts = 0;
	u32 csum_ddr = 0, csum_cache = 0, csum_tcm = 0;
	u64 t_boot_ns, t_cpu_ddr = 0, t_cpu_cache = 0, t_cpu_tcm = 0;
	u64 t_npu_uncached = 0, t_npu_cached = 0;
	u64 rtt_ns, rtt_min = ~0ULL, rtt_max = 0, rtt_sum = 0;
	ktime_t t0;
	unsigned long rem;
	int i, ok_cnt = 0, match_cnt = 0, ret;

	report[0] = '\0';
	report_len = 0;
	atomic_set(&g_ap_irq_count, 0);

	arm_smccc_smc(RK_SIP_MCU_CFG, RK_MCU_NPU_INFO, 0, 0, 0, 0, 0, 0, &res);
	if (res.a0 != 0 || res.a1 != RK_MCU_NPU_MAGIC) {
		rep_add("ERR: patched TF-A BL31 SMC (0x%lx) not active (a0=%ld a1=0x%lx)\n",
			RK_SIP_MCU_CFG, (long)res.a0, res.a1);
		return 0;
	}

	npu_np = of_find_compatible_node(NULL, NULL, "rockchip,rk3588-rknn-core");
	if (!npu_np)
		return 0;
	g_npu_pdev = of_find_device_by_node(npu_np);
	of_node_put(npu_np);
	if (!g_npu_pdev)
		return 0;

	ret = pm_runtime_resume_and_get(&g_npu_pdev->dev);
	if (ret < 0)
		goto done_clean;
	g_pm_active = true;

	ret = npu_cm0_get_clks();
	if (ret)
		goto done_clean;

	g_cru = ioremap(CRU_PHYS_BASE, SZ_4K);
	g_npu_grf = ioremap(NPU_GRF_PHYS_BASE, SZ_4K);
	g_mbox2 = ioremap(MAILBOX2_PHYS_BASE, SZ_4K);
	if (!g_cru || !g_npu_grf || !g_mbox2)
		goto done_clean;

	/* Ensure hclk_npu_cm0_biu un-gated and MAILBOX2 out of reset */
	writel(0x00040000, g_cru + CRU_GATE_CON30);
	writel(0x20000000, g_cru + CRU_SOFTRST_CON16);

	/* Allocate IOMMU-mapped buffer for RKNN Core 0 (regcmd + input + output) */
	g_npu_virt = dma_alloc_coherent(&g_npu_pdev->dev, SZ_16K, &g_npu_iova, GFP_KERNEL);
	if (!g_npu_virt || g_npu_iova + SZ_16K > 0x100000000ULL) {
		rep_add("ERR: RKNN0 DMA alloc failed (iova=0x%llx)\n", (u64)g_npu_iova);
		goto done_clean;
	}
	memset_io((void __iomem *)g_npu_virt, 0, SZ_16K);
	regcmd_cnt = build_maxpool2x2_fp16_regcmd(regcmd_buf,
						  (u32)(g_npu_iova + 0x1000),
						  (u32)(g_npu_iova + 0x2000));
	memcpy_toio((void __iomem *)g_npu_virt, regcmd_buf, regcmd_cnt * sizeof(u64));
	memcpy_toio((void __iomem *)(g_npu_virt + 0x1000), test_in, sizeof(test_in));
	for (i = 0; i < 8; i++)
		writew(0xDEAD, (void __iomem *)(g_npu_virt + 0x2000 + i * 2));
	dsb(sy);

	/* Temporarily mask GIC_SPI 110 on Cortex-A so NPU_M0 owns NVIC IRQ 4 */
	g_rknn0_irq = platform_get_irq(g_npu_pdev, 0);
	if (g_rknn0_irq < 0)
		goto done_clean;
	disable_irq(g_rknn0_irq);
	g_rknn0_irq_disabled = true;

	writel(0, g_mbox2 + MBOX_A2B_INTEN);
	writel(0, g_mbox2 + MBOX_B2A_INTEN);
	writel(0xf, g_mbox2 + MBOX_A2B_STATUS);
	writel(0xf, g_mbox2 + MBOX_B2A_STATUS);
	(void)readl(g_mbox2 + MBOX_B2A_STATUS);

	gic_np = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!gic_np)
		goto done_clean;
	oirq.np = gic_np;
	oirq.args_count = 4;
	oirq.args[0] = GIC_SPI;
	oirq.args[1] = MBOX2_AP0_GIC_SPI;
	oirq.args[2] = IRQ_TYPE_LEVEL_HIGH;
	oirq.args[3] = 0;
	g_mbox_irq = irq_create_of_mapping(&oirq);
	of_node_put(gic_np);
	if (!g_mbox_irq)
		goto done_clean;
	ret = request_irq(g_mbox_irq, npu_cm0_mbox_isr, 0, "npu_cm0_mbox2", &g_mbox_done);
	if (ret)
		goto done_clean;
	g_irq_registered = true;

	/* Allocate non-IOMMU DMA32 physical memory for NPU_M0 code/SHM */
	g_dma_pdev = platform_device_register_full(&pinfo);
	if (IS_ERR(g_dma_pdev)) {
		g_dma_pdev = NULL;
		goto done_clean;
	}
	if (dma_set_mask_and_coherent(&g_dma_pdev->dev, DMA_BIT_MASK(32)))
		goto done_clean;
	g_dma_virt = dma_alloc_coherent(&g_dma_pdev->dev, SZ_128K, &g_dma_phys, GFP_KERNEL);
	if (!g_dma_virt)
		goto done_clean;

	aligned_phys = ALIGN(g_dma_phys, SZ_64K);
	g_align_off = aligned_phys - g_dma_phys;
	aligned_virt = g_dma_virt + g_align_off;
	if (aligned_phys < 0x100000 || aligned_phys + SZ_64K > 0xf0000000)
		goto done_clean;

	memset_io((void __iomem *)aligned_virt, 0, SZ_64K);
	memcpy_toio((void __iomem *)aligned_virt, npu_cm0_fw_bin, sizeof(npu_cm0_fw_bin));
	shm = aligned_virt + SHM_OFFSET;
	WRITE_ONCE(shm->regcmd_iova, (u32)g_npu_iova);
	WRITE_ONCE(shm->regcmd_count, regcmd_cnt);
	dsb(sy);

	/* Program CON0 (code DDR), CON3=CON4=0xF6F0 (executable 64 KB TCM at 0x2000_0000) */
	con0_val = (u32)(aligned_phys >> 16);
	arm_smccc_smc(RK_SIP_MCU_CFG, RK_MCU_NPU_SET_CON, 0, con0_val, 0, 0, 0, 0, &res);
	arm_smccc_smc(RK_SIP_MCU_CFG, RK_MCU_NPU_SET_CON, 3, 0xf6f0, 0, 0, 0, 0, &res);
	arm_smccc_smc(RK_SIP_MCU_CFG, RK_MCU_NPU_SET_CON, 4, 0xf6f0, 0, 0, 0, 0, &res);

	reinit_completion(&g_mbox_done);
	writel(1U, g_mbox2 + MBOX_B2A_INTEN);

	/* Release ONLY core reset bit 3 (leave BIU bit 2 = 0) */
	writel(0x00080008, g_cru + CRU_SOFTRST_CON30);
	udelay(10);
	t0 = ktime_get();
	writel(0x00080000, g_cru + CRU_SOFTRST_CON30);
	g_mcu_running = true;

	rem = wait_for_completion_timeout(&g_mbox_done, msecs_to_jiffies(200));
	t_boot_ns = (u64)ktime_to_ns(ktime_sub(ktime_get(), t0));
	if (!rem) {
		rep_add("ERR: BOOT_READY timeout\n");
		goto dump_shm;
	}
	rep_add("BOOT_READY: cmd=0x%04x cpuid=0x%08x latency=%llu us (GIC_SPI %u -> irq %u)\n",
		g_rx_cmd, g_rx_dat, t_boot_ns / 1000ULL, MBOX2_AP0_GIC_SPI, g_mbox_irq);

	/* 1. MAILBOX2 bidirectional IRQ RTT benchmark */
	for (i = 0; i < ipc_iters; i++) {
		u32 payload = 0x10000000U + (u32)i;
		ret = npu_cm0_send_rpc(CMD_PING, payload, &rcmd, &rdat, &rtt_ns);
		if (ret == 0 && rcmd == (CMD_PING | CMD_REPLY_FLAG) && rdat == payload + 1U) {
			ok_cnt++;
			if (rtt_ns < rtt_min)
				rtt_min = rtt_ns;
			if (rtt_ns > rtt_max)
				rtt_max = rtt_ns;
			rtt_sum += rtt_ns;
		} else {
			break;
		}
	}
	if (ok_cnt > 0) {
		rep_add("MAILBOX2 IPC %d/%d OK | RTT min=%llu.%03llu avg=%llu.%03llu max=%llu.%03llu us\n",
			ok_cnt, ipc_iters,
			rtt_min / 1000ULL, rtt_min % 1000ULL,
			(rtt_sum / ok_cnt) / 1000ULL, (rtt_sum / ok_cnt) % 1000ULL,
			rtt_max / 1000ULL, rtt_max % 1000ULL);
	}

	/* 2. Direct RKNN C0 MMIO version + single FP16 MaxPool 2x2 verification */
	ret = npu_cm0_send_rpc(CMD_READ_RKNN0_VER, 0, &rcmd, &rdat, &rtt_ns);
	dsb(sy);
	rep_add("RKNN0_VER: raw=0x%08x num=0x%08x\n",
		READ_ONCE(shm->rknn_ver), READ_ONCE(shm->rknn_ver_num));

	ret = npu_cm0_send_rpc(CMD_RUN_RKNN0, 0, &rcmd, &rdat, &rtt_ns);
	dsb(sy);
	for (i = 0; i < 8; i++) {
		out_vals[i] = readw((void __iomem *)(g_npu_virt + 0x2000 + i * 2));
		if (out_vals[i] == expect_out[i])
			match_cnt++;
	}
	rep_add("SINGLE RKNN0: raw_sts=0x%08x rtt=%llu.%03llu us | FP16 OUT %d/8: %04x %04x %04x %04x %04x %04x %04x %04x\n",
		rdat, rtt_ns / 1000ULL, rtt_ns % 1000ULL, match_cnt,
		out_vals[0], out_vals[1], out_vals[2], out_vals[3],
		out_vals[4], out_vals[5], out_vals[6], out_vals[7]);

	/* 3. Uncached DDR baseline (CPU + autonomous NPU batch) */
	ret = npu_cm0_send_rpc(CMD_CPU_BENCH_DDR, (u32)cpu_iters, &rcmd, &csum_ddr, &t_cpu_ddr);
	rep_add("UNCACHED DDR CPU (%d): %llu.%03llu us (csum=0x%08x)\n",
		cpu_iters, t_cpu_ddr / 1000ULL, t_cpu_ddr % 1000ULL, csum_ddr);

	ret = npu_cm0_send_rpc(CMD_RUN_RKNN0_BATCH, (u32)batch_count, &rcmd, &rdat, &t_npu_uncached);
	rep_add("UNCACHED DDR NPU (%d): %llu.%03llu us (%llu.%03llu us/task, sts=0x%08x)\n",
		batch_count, t_npu_uncached / 1000ULL, t_npu_uncached % 1000ULL,
		(t_npu_uncached / batch_count) / 1000ULL,
		(t_npu_uncached / batch_count) % 1000ULL, rdat);

	/* 4. 16 KB Unified I/D Cache ON + PMU hit rate */
	ret = npu_cm0_send_rpc(CMD_ENABLE_CACHE, 0, &rcmd, &rdat, &rtt_ns);
	dsb(sy);
	rep_add("CACHE ON: rev=0x%08x ctrl=0x%08x sts=0x%08x init=%llu us\n",
		rdat, READ_ONCE(shm->cache_ctrl), READ_ONCE(shm->cache_status),
		rtt_ns / 1000ULL);

	ret = npu_cm0_send_rpc(CMD_CPU_BENCH_DDR, (u32)cpu_iters, &rcmd, &csum_cache, &t_cpu_cache);
	rep_add("CACHED   DDR CPU (%d): %llu.%03llu us (csum=0x%08x, %llu.%01llux)\n",
		cpu_iters, t_cpu_cache / 1000ULL, t_cpu_cache % 1000ULL, csum_cache,
		t_cpu_cache ? (t_cpu_ddr / t_cpu_cache) : 0,
		t_cpu_cache ? ((t_cpu_ddr * 10 / t_cpu_cache) % 10) : 0);

	ret = npu_cm0_send_rpc(CMD_RUN_RKNN0_BATCH, (u32)batch_count, &rcmd, &rdat, &t_npu_cached);
	rep_add("CACHED   DDR NPU (%d): %llu.%03llu us (%llu.%03llu us/task, sts=0x%08x)\n",
		batch_count, t_npu_cached / 1000ULL, t_npu_cached % 1000ULL,
		(t_npu_cached / batch_count) / 1000ULL,
		(t_npu_cached / batch_count) % 1000ULL, rdat);

	ret = npu_cm0_send_rpc(CMD_READ_CACHE_PMU, 0, &rcmd, &rdat, &rtt_ns);
	dsb(sy);
	{
		u32 rd = READ_ONCE(shm->pmu_rd_num);
		u32 wr = READ_ONCE(shm->pmu_wr_num);
		u32 hit = READ_ONCE(shm->pmu_sram_rd_hit) + READ_ONCE(shm->pmu_hb_rd_hit);
		u64 pct10 = rd ? ((u64)hit * 1000ULL / rd) : 0;
		rep_add("CACHE PMU: rd=%u wr=%u hits=%u (%llu.%llu%% hit rate)\n",
			rd, wr, hit, pct10 / 10, pct10 % 10);
	}

	/* 5. 64 KB zero-wait-state TCM direct execution */
	ret = npu_cm0_send_rpc(CMD_CPU_BENCH_TCM, (u32)cpu_iters, &rcmd, &csum_tcm, &t_cpu_tcm);
	dsb(sy);
	rep_add("TCM PROBE: [0x20000000]=0x%08x [0x46F00000]=0x%08x fn_bytes=%u\n",
		READ_ONCE(shm->tcm_probe_2000), READ_ONCE(shm->tcm_probe_46f0),
		READ_ONCE(shm->tcm_fn_bytes));
	rep_add("64KB TCM     CPU (%d): %llu.%03llu us (csum=0x%08x, %llu.%01llux vs DDR)\n",
		cpu_iters, t_cpu_tcm / 1000ULL, t_cpu_tcm % 1000ULL, csum_tcm,
		t_cpu_tcm ? (t_cpu_ddr / t_cpu_tcm) : 0,
		t_cpu_tcm ? ((t_cpu_ddr * 10 / t_cpu_tcm) % 10) : 0);

	/* 6. Graceful halt -> wait for WFI sleeping=1 before asserting core reset */
	ret = npu_cm0_send_rpc(CMD_SLEEP_HALT, 0, &rcmd, &rdat, &rtt_ns);
	for (i = 0; i < 40; i++) {
		sts = readl(g_npu_grf + NPU_GRF_NPU_STS);
		if (sts & BIT(6))
			break;
		udelay(50);
	}

dump_shm:
	dsb(sy);
	sts = readl(g_npu_grf + NPU_GRF_NPU_STS);
	rep_add("FINAL GRF_STS=0x%08x (sleeping=%d) ap_irqs=%d m0_mbox=%u m0_rknn_irq4=%u csum_ok=%d fault=0x%x\n",
		sts, !!(sts & BIT(6)), atomic_read(&g_ap_irq_count),
		READ_ONCE(shm->mbox_irq_count), READ_ONCE(shm->rknn_irq_count),
		(csum_ddr == csum_cache && csum_ddr == csum_tcm),
		READ_ONCE(shm->fault_magic));

done_clean:
	npu_cm0_cleanup();
	return 0;
}

static void __exit npu_cm0_exit(void)
{
	npu_cm0_cleanup();
	pr_info("npu_cm0: unloaded\n");
}

module_init(npu_cm0_init);
module_exit(npu_cm0_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RK3588 NPU_M0 Cortex-M0 loader, IPC, RKNN C0, Cache & TCM verifier");

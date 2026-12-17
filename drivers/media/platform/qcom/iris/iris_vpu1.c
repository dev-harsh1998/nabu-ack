// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Robert Ijtsma <robertijtsma@gmail.com>
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/sizes.h>

#include "iris_core.h"
#include "iris_instance.h"
#include "iris_vpu_common.h"
#include "iris_vpu_register_defines.h"

#define CPU_BASE_OFFS_VPU1				0x000c0000
#define CPU_CS_BASE_OFFS_VPU1				(CPU_BASE_OFFS_VPU1 + 0x12000)
#define CPU_IC_BASE_OFFS_VPU1				(CPU_BASE_OFFS_VPU1 + 0x1f000)
#define WRAPPER_BASE_OFFS_VPU1				0x000e0000

#define CPU_CS_A2HSOFTINTCLR_VPU1			(CPU_CS_BASE_OFFS_VPU1 + 0x1c)

#define CTRL_INIT_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x48)
#define CTRL_STATUS_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x4c)
#define CTRL_INIT_IDLE_MSG_BMSK				BIT(30)
#define CTRL_ERROR_STATUS__M				0xfe
#define CTRL_STATUS_PC_READY				BIT(8)

#define QTBL_INFO_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x50)
#define QTBL_ENABLE					BIT(0)
#define QTBL_ADDR_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x54)
#define SFR_ADDR_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x5c)
#define UC_REGION_ADDR_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x64)
#define UC_REGION_SIZE_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x68)
#define DSP_QTBL_ADDR_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x34)
#define DSP_UC_REGION_ADDR_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x38)
#define DSP_UC_REGION_SIZE_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x3c)

#define CPU_IC_SOFTINT_VPU1				(CPU_IC_BASE_OFFS_VPU1 + 0x18)
#define CPU_IC_SOFTINT_H2A_BMSK_VPU1			BIT(15)

#define WRAPPER_INTR_STATUS_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x0c)
#define WRAPPER_INTR_MASK_VPU1				(WRAPPER_BASE_OFFS_VPU1 + 0x10)
#define WRAPPER_INTR_CLR_VPU1				(WRAPPER_BASE_OFFS_VPU1 + 0x14)
#define WRAPPER_INTR_MASK_A2HWD_BMSK_VPU1		BIT(4)

#define WRAPPER_CPU_CLOCK_CONFIG_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x2000)
#define WRAPPER_CPU_CGC_DIS_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x2010)
#define WRAPPER_CPU_STATUS_VPU1				(WRAPPER_BASE_OFFS_VPU1 + 0x2014)
#define WRAPPER_CPU_STATUS_WFI				BIT(0)

#define VPU1_AUX_POWER_DOMAIN_INDEX			2

static void iris_vpu1_set_preset_registers(struct iris_core *core)
{
	writel(0x0, core->reg_base + WRAPPER_CPU_CGC_DIS_VPU1);
	writel(0x0, core->reg_base + WRAPPER_CPU_CLOCK_CONFIG_VPU1);
}

static void iris_vpu1_interrupt_init(struct iris_core *core)
{
	u32 mask_val;

	mask_val = readl(core->reg_base + WRAPPER_INTR_MASK_VPU1);
	mask_val |= WRAPPER_INTR_MASK_A2HWD_BMSK_VPU1;
	mask_val &= ~WRAPPER_INTR_MASK_A2HCPU_BMSK;
	writel(mask_val, core->reg_base + WRAPPER_INTR_MASK_VPU1);
}

static void iris_vpu1_setup_ucregion_memory_map(struct iris_core *core)
{
	u32 queue_size, region_size, value;

	/* Iris hardware requires 4K queue alignment */
	queue_size = ALIGN(iris_hfi_queue_table_size(core) +
			   (iris_hfi_queue_size(core) * IFACEQ_NUMQ), SZ_4K);

	value = (u32)core->iface_q_table_daddr;
	writel(value, core->reg_base + UC_REGION_ADDR_VPU1);

	/* Iris hardware requires 1M UC region alignment */
	region_size = ALIGN(SFR_SIZE + queue_size, SZ_1M);
	writel(region_size, core->reg_base + UC_REGION_SIZE_VPU1);

	value = (u32)core->iface_q_table_daddr;
	writel(value, core->reg_base + QTBL_ADDR_VPU1);
	writel(QTBL_ENABLE, core->reg_base + QTBL_INFO_VPU1);

	/*
	 * Iris1 has a second HFI queue view for its DSP. Qualcomm's downstream
	 * SM8150 driver initializes it with the CPU queues by default even when
	 * CVP is unused.
	 */
	writel(value, core->reg_base + DSP_QTBL_ADDR_VPU1);
	writel(value, core->reg_base + DSP_UC_REGION_ADDR_VPU1);
	writel(region_size, core->reg_base + DSP_UC_REGION_SIZE_VPU1);

	if (core->sfr_daddr) {
		value = (u32)core->sfr_daddr + core->iris_firmware_data->core_arch;
		writel(value, core->reg_base + SFR_ADDR_VPU1);
	}
}

static int iris_vpu1_boot_firmware(struct iris_core *core)
{
	u32 ctrl_status = 0, count = 0, max_tries = 1000;

	iris_vpu1_setup_ucregion_memory_map(core);

	writel(BIT(0), core->reg_base + CTRL_INIT_VPU1);

	while (!ctrl_status && count < max_tries) {
		ctrl_status = readl(core->reg_base + CTRL_STATUS_VPU1);
		if ((ctrl_status & CTRL_ERROR_STATUS__M) == 0x4) {
			dev_err(core->dev, "invalid setting for uc_region\n");
			return -EINVAL;
		}

		usleep_range(50, 100);
		count++;
	}

	if (count >= max_tries) {
		dev_err(core->dev, "error booting up iris firmware\n");
		return -ETIME;
	}

	return 0;
}

static void iris_vpu1_raise_interrupt(struct iris_core *core)
{
	writel(CPU_IC_SOFTINT_H2A_BMSK_VPU1, core->reg_base + CPU_IC_SOFTINT_VPU1);
}

static void iris_vpu1_clear_interrupt(struct iris_core *core)
{
	u32 wd_intr_mask = core->iris_platform_data->wd_intr_mask;
	u32 intr_status, mask;

	intr_status = readl(core->reg_base + WRAPPER_INTR_STATUS_VPU1);
	mask = WRAPPER_INTR_STATUS_A2H_BMSK | wd_intr_mask |
	       CTRL_INIT_IDLE_MSG_BMSK;

	if (intr_status & mask)
		core->intr_status |= intr_status;

	writel(CLEAR_XTENSA2HOST_INTR, core->reg_base + CPU_CS_A2HSOFTINTCLR_VPU1);
	writel(intr_status, core->reg_base + WRAPPER_INTR_CLR_VPU1);
}

static void iris_vpu1_mask_watchdog_interrupt(struct iris_core *core)
{
	u32 wd_intr_mask = core->iris_platform_data->wd_intr_mask;
	u32 mask_val;

	mask_val = readl(core->reg_base + WRAPPER_INTR_MASK_VPU1);
	mask_val |= wd_intr_mask;
	writel(mask_val, core->reg_base + WRAPPER_INTR_MASK_VPU1);
}

static bool iris_vpu1_cpu_idle_and_pc_ready(struct iris_core *core)
{
	u32 ctrl_status = readl(core->reg_base + CTRL_STATUS_VPU1);
	u32 cpu_status = readl(core->reg_base + WRAPPER_CPU_STATUS_VPU1);

	return (cpu_status & WRAPPER_CPU_STATUS_WFI) &&
	       (ctrl_status & CTRL_STATUS_PC_READY);
}

static int iris_vpu1_prepare_pc(struct iris_core *core)
{
	u32 ctrl_status, cpu_status;
	bool val;
	int ret;

	ctrl_status = readl(core->reg_base + CTRL_STATUS_VPU1);
	cpu_status = readl(core->reg_base + WRAPPER_CPU_STATUS_VPU1);

	if (ctrl_status & CTRL_STATUS_PC_READY)
		return 0;

	/*
	 * Only collapse when the firmware CPU is in WFI with the video core
	 * idle; otherwise skip. The caller holds core->lock, so polling an
	 * unavailable state here would stall every other path, including the
	 * threaded IRQ the firmware needs to reach idle.
	 */
	if (!(cpu_status & WRAPPER_CPU_STATUS_WFI) ||
	    !(ctrl_status & CTRL_INIT_IDLE_MSG_BMSK))
		return -EBUSY;

	ret = core->hfi_sys_ops->sys_pc_prep(core);
	if (ret)
		return ret;

	ret = readx_poll_timeout(iris_vpu1_cpu_idle_and_pc_ready, core, val,
				 val, 1000, 150000);
	if (ret)
		dev_warn(core->dev, "power collapse: not ready (%d)\n", ret);

	return ret;
}

static struct device *iris_vpu1_aux_pd(struct iris_core *core)
{
	if (core->iris_platform_data->pmdomain_tbl_size >
	    VPU1_AUX_POWER_DOMAIN_INDEX)
		return core->pmdomain_tbl->pd_devs[VPU1_AUX_POWER_DOMAIN_INDEX];

	return NULL;
}

static int iris_vpu1_power_on_controller(struct iris_core *core)
{
	struct device *pd_dev =
		core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN];
	u32 rst_tbl_size = core->iris_platform_data->clk_rst_tbl_size;
	u32 i;
	int ret;

	ret = pm_runtime_resume_and_get(pd_dev);
	if (ret < 0)
		return ret;

	/*
	 * Only assert the controller/bus BCRs on cold core init before
	 * iris_fw_load(). Asserting VIDEO_CC_MVSC_CORE_CLK_BCR during power
	 * collapse resume wipes TZ-configured Venus boot/remap state.
	 */
	if (!core->vpu_suspended) {
		for (i = 0; i < rst_tbl_size; i++) {
			ret = reset_control_assert(core->resets[i].rstc);
			if (ret)
				goto err_put_pd;

			usleep_range(150, 250);

			ret = reset_control_deassert(core->resets[i].rstc);
			if (ret)
				goto err_put_pd;
		}
	}

	ret = iris_prepare_enable_clock(core, IRIS_BUS_CLK);
	if (ret)
		goto err_put_pd;

	ret = iris_prepare_enable_clock(core, IRIS_AXI_CLK);
	if (ret)
		goto err_disable_bus;

	ret = iris_prepare_enable_clock(core, IRIS_CTRL_CLK);
	if (ret)
		goto err_disable_axi;

	return 0;

err_disable_axi:
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
err_disable_bus:
	iris_disable_unprepare_clock(core, IRIS_BUS_CLK);
err_put_pd:
	pm_runtime_put_sync(pd_dev);

	return ret;
}

static int iris_vpu1_power_off_controller(struct iris_core *core)
{
	struct device *pd_dev =
		core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN];

	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
	iris_disable_unprepare_clock(core, IRIS_BUS_CLK);
	pm_runtime_put_sync(pd_dev);

	return 0;
}

static int iris_vpu1_power_on_hw(struct iris_core *core)
{
	struct device *pd_dev =
		core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN];
	struct device *aux_pd_dev = iris_vpu1_aux_pd(core);
	int ret;

	ret = pm_runtime_resume_and_get(pd_dev);
	if (ret)
		return ret;

	if (aux_pd_dev) {
		ret = pm_runtime_resume_and_get(aux_pd_dev);
		if (ret)
			goto err_put_pd;
	}

	ret = iris_prepare_enable_clock(core, IRIS_HW_AXI_CLK);
	if (ret)
		goto err_put_aux;

	if (aux_pd_dev) {
		ret = iris_prepare_enable_clock(core, IRIS_AUX_HW_AXI_CLK);
		if (ret)
			goto err_disable_hw_axi;
	}

	ret = iris_prepare_enable_clock(core, IRIS_HW_CLK);
	if (ret)
		goto err_disable_aux_axi;

	if (aux_pd_dev) {
		ret = iris_prepare_enable_clock(core, IRIS_AUX_HW_CLK);
		if (ret)
			goto err_disable_hw_clk;
	}

	return 0;

err_disable_hw_clk:
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
err_disable_aux_axi:
	if (aux_pd_dev)
		iris_disable_unprepare_clock(core, IRIS_AUX_HW_AXI_CLK);
err_disable_hw_axi:
	iris_disable_unprepare_clock(core, IRIS_HW_AXI_CLK);
err_put_aux:
	if (aux_pd_dev)
		pm_runtime_put_sync(aux_pd_dev);
err_put_pd:
	pm_runtime_put_sync(pd_dev);

	return ret;
}

static void iris_vpu1_power_off_hw(struct iris_core *core)
{
	struct device *pd_dev =
		core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN];
	struct device *aux_pd_dev = iris_vpu1_aux_pd(core);

	if (aux_pd_dev)
		iris_disable_unprepare_clock(core, IRIS_AUX_HW_CLK);
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
	if (aux_pd_dev)
		iris_disable_unprepare_clock(core, IRIS_AUX_HW_AXI_CLK);
	iris_disable_unprepare_clock(core, IRIS_HW_AXI_CLK);

	if (aux_pd_dev)
		pm_runtime_put_sync(aux_pd_dev);
	pm_runtime_put_sync(pd_dev);
}

const struct vpu_ops iris_vpu1_ops = {
	.power_off_hw = iris_vpu1_power_off_hw,
	.power_on_hw = iris_vpu1_power_on_hw,
	.power_off_controller = iris_vpu1_power_off_controller,
	.power_on_controller = iris_vpu1_power_on_controller,
	.calc_freq = iris_vpu2_calculate_frequency,
	.set_preset_registers = iris_vpu1_set_preset_registers,
	.interrupt_init = iris_vpu1_interrupt_init,
	.mask_watchdog_interrupt = iris_vpu1_mask_watchdog_interrupt,
	.boot_firmware = iris_vpu1_boot_firmware,
	.raise_interrupt = iris_vpu1_raise_interrupt,
	.clear_interrupt = iris_vpu1_clear_interrupt,
	.prepare_pc = iris_vpu1_prepare_pc,
};

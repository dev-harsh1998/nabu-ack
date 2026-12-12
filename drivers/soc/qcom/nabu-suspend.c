// SPDX-License-Identifier: GPL-2.0-only
/*
 * nabu: platform "mem" suspend for the Xiaomi Pad 5 (SM8150).
 *
 * The vendor kernel does not use s2idle on this SoC: its LPM framework
 * offlines the secondary CPUs (done by the PM core for any platform suspend
 * state), lets the last CPU flush the RPMh sleep votes and program the PDC
 * wakeup timer, and then enters the PSCI AOSS sleep state
 * (0x4100c244 = reset flag, affinity 1, cluster mode 0xC24 "LLCC off / AOSS
 * sleep", CPU mode 0x4 "rail power collapse").
 *
 * Mainline only registers s2idle for this SoC, and s2idle cannot be woken
 * from the AOSS state on this platform.  Do what the vendor does and enter
 * the same PSCI state from a platform suspend op.
 *
 * The key interrupt and the PDC pin that carries the SPMI arbiter summary are
 * armed by pm8941_pwrkey_suspend(), which runs during the device suspend
 * phase with a healthy SPMI bus.  This function must not touch the PMIC at
 * all: the SPMI arbiter and the PMIC are already partially gated when the
 * platform entry runs, and a stalled SPMI transaction hangs the machine with
 * interrupts disabled (measured - the hang moves to wherever a PMIC register
 * is touched from here).
 *
 * Details and measurements: nabu-linux-overlay/docs/port-6.18.md
 */
#include <linux/cpu_pm.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/nabu-pdc.h>
#include <linux/nabu-pwrkey.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/psci.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <clocksource/arm_arch_timer.h>

#include "rpmh-internal.h"

#define NABU_PSCI_SUSPEND_STATE	0x4100c244

#define NABU_FASTRPC_QUIESCE_MS	2000	/* FastRPC/glink settle window */

/* PDC pin the SPMI arbiter summary (and so every PMIC interrupt) arrives on */
#define NABU_PDC_SPMI_PIN	1

static u64 nabu_last_aoss_ms;
static int nabu_last_psci_ret;
static struct platform_device *nabu_rsc_pdev;

static int nabu_find_rpmh_rsc(void)
{
	struct device_node *np;

	if (nabu_rsc_pdev)
		return 0;

	np = of_find_node_by_path("/soc@0/rsc@18200000");
	if (!np)
		np = of_find_compatible_node(NULL, NULL, "qcom,rpmh-rsc");
	if (!np)
		return -ENODEV;

	nabu_rsc_pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!nabu_rsc_pdev) {
		pr_warn("nabu: RPMh apps_rsc device not found\n");
		return -ENODEV;
	}

	return 0;
}

static int nabu_suspend_enter(suspend_state_t state)
{
	u64 t;
	int ret;

	if (!psci_ops.cpu_suspend)
		return -EOPNOTSUPP;

	if (pm_wakeup_pending())
		return -EBUSY;

	ret = cpu_pm_enter();
	if (ret)
		return ret;

	ret = cpu_cluster_pm_enter();
	if (ret) {
		cpu_pm_exit();
		return ret;
	}

	/*
	 * apps_rsc is attached to cluster_pd, but CPU0 keeps its child CPU_PD0
	 * active and dpm_suspend_noirq() already suspended apps_rsc.  The
	 * genpd path can neither power cluster_pd off nor run its PRE_OFF
	 * notifier here, so flush the sleep/wake TCS directly.
	 */
	ret = rpmh_rsc_suspend_flush(&nabu_rsc_pdev->dev);
	if (ret) {
		pr_warn_ratelimited("nabu: RPMh flush failed (%d), aborting AOSS\n",
				    ret);
		cpu_cluster_pm_exit();
		cpu_pm_exit();
		return ret;
	}

	t = arch_timer_read_counter();
	ret = psci_cpu_suspend_enter(NABU_PSCI_SUSPEND_STATE);
	nabu_last_aoss_ms = (arch_timer_read_counter() - t) * 1000 /
			    arch_timer_get_rate();
	nabu_last_psci_ret = ret;

	cpu_cluster_pm_exit();
	cpu_pm_exit();

	/*
	 * Never enable local IRQs or retry here: if a PMIC/SPMI wakeup IRQ was
	 * already pending at the GIC, PSCI returns immediately.  The PM core
	 * runs syscore_resume() -> arch_suspend_enable_irqs() ->
	 * resume_device_irqs() so the IRQ is handled and re-armed cleanly.
	 */
	return ret;
}

/*
 * The SPMI arbiter summary is a chained PDC pin: the IRQ core neither
 * enables it as a wake source nor (un)masks it around suspend, and
 * pdc_setup_pin_mapping() left it disabled at probe.  Without the PDC enable
 * a PMIC interrupt cannot take the SoC out of AOSS, which is exactly the
 * "stays asleep until the 15 s reset" failure.  Force it on for the entry
 * and put it back once the resume is complete.
 */
static int nabu_suspend_prepare_late(void)
{
	int ret;

	ret = nabu_find_rpmh_rsc();
	if (ret)
		return ret;

	nabu_last_aoss_ms = 0;
	nabu_last_psci_ret = 0;
	nabu_pdc_enable_pin(NABU_PDC_SPMI_PIN);
	return 0;
}

static void nabu_suspend_finish(void)
{
	nabu_pdc_disable_pin(NABU_PDC_SPMI_PIN);
	pr_info("nabu: AOSS residency %llu ms (psci ret=%d)\n",
		nabu_last_aoss_ms, nabu_last_psci_ret);
}

static const struct platform_suspend_ops nabu_suspend_ops = {
	.valid = suspend_valid_only_mem,
	.prepare_late = nabu_suspend_prepare_late,
	.enter = nabu_suspend_enter,
	.finish = nabu_suspend_finish,
};

/*
 * The press that ends the platform suspend must reach userspace, otherwise
 * the SoC resumes but the display stays off and the tablet looks dead.  The
 * pending key interrupt is handled right after arch_suspend_enable_irqs(),
 * i.e. before the pwrkey device resumes, so clear its "suspended" flag from
 * the syscore phase.  This only touches driver state, no PMIC access.
 */
static void nabu_syscore_resume(void)
{
	nabu_pwrkey_allow_wake();
}

static struct syscore_ops nabu_syscore_ops = {
	.resume = nabu_syscore_resume,
};

/*
 * The FastRPC servers keep /dev/fastrpc-* open while the AP is awake.  The
 * SLPI sensor process and the ADSP root PD crash inside their FastRPC path
 * if that session is still live when the AP enters AOSS.  The kernel cannot
 * tear those userspace sessions down itself; signal hexagonrpcd, whose
 * handler closes the fd before the device suspend phase and reattaches after
 * resume.  The DSPs themselves stay running.
 */
static void nabu_signal_hexagonrpcd(int sig)
{
	struct task_struct *p;
	unsigned int n = 0;

	rcu_read_lock();
	for_each_process(p) {
		if (strcmp(p->comm, "hexagonrpcd") &&
		    strcmp(p->comm, "nabuhexagonrpcd"))
			continue;
		if (!send_sig(sig, p, 1))
			n++;
	}
	rcu_read_unlock();

	pr_info("nabu: sent signal %d to %u hexagonrpcd task(s)\n", sig, n);
}

static bool nabu_fastrpc_signaled;

/* phase marker, written from the PM notifier (healthy SPMI bus) */
static int nabu_pm_notify(struct notifier_block *nb, unsigned long action,
			  void *data)
{
	if (action == PM_SUSPEND_PREPARE) {
		unsigned int i;

		nabu_suspend_mark(0x08);

		/*
		 * A userspace wakelock acquired before the notifier runs has
		 * already aborted this suspend.  Do not signal the daemon or
		 * let the freezer race it; tell the PM core to abort now and
		 * let system_suspend's normal retry path deal with it.
		 */
		if (pm_wakeup_pending()) {
			pr_info_ratelimited("nabu: suspend abort: pending wakeup\n");
			return NOTIFY_BAD;
		}

		nabu_signal_hexagonrpcd(SIGUSR1);
		nabu_fastrpc_signaled = true;

		/*
		 * The daemon closes its FastRPC fd from the signal handler.
		 * Give the SLPI/ADSP glink teardown time to settle, but do
		 * not let the sleep turn into a freezer abort: a userspace
		 * wakelock can appear in this window, and the kernel would
		 * then abort at the freeze step after the daemon has already
		 * been quiesced.  Check every 10 ms and abort cleanly.
		 */
		for (i = 0; i < NABU_FASTRPC_QUIESCE_MS / 10; i++) {
			usleep_range(10000, 11000);
			if (pm_wakeup_pending()) {
				pr_info_ratelimited("nabu: suspend abort: FastRPC quiesce wakeup\n");
				nabu_signal_hexagonrpcd(SIGUSR2);
				nabu_fastrpc_signaled = false;
				return NOTIFY_BAD;
			}
		}
	} else if (action == PM_POST_SUSPEND) {
		if (nabu_fastrpc_signaled) {
			nabu_signal_hexagonrpcd(SIGUSR2);
			nabu_fastrpc_signaled = false;
		}
	}

	return NOTIFY_DONE;
}

static struct notifier_block nabu_pm_nb = {
	.notifier_call = nabu_pm_notify,
};

static int __init nabu_suspend_init(void)
{
	if (!psci_ops.cpu_suspend)
		return -ENODEV;

	register_syscore_ops(&nabu_syscore_ops);
	register_pm_notifier(&nabu_pm_nb);
	suspend_set_ops(&nabu_suspend_ops);
	pr_info("nabu: platform mem suspend registered (PSCI %#x)\n",
		NABU_PSCI_SUSPEND_STATE);
	return 0;
}
device_initcall(nabu_suspend_init);

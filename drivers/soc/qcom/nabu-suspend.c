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
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/nabu-pdc.h>
#include <linux/nabu-pwrkey.h>
#include <linux/psci.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <clocksource/arm_arch_timer.h>

#define NABU_PSCI_SUSPEND_STATE	0x4100c244

#define NABU_SETTLE_MS	2000	/* longer than this: a real wakeup */
#define NABU_WINDOW_MS	1500	/* only retry inside this window */
#define NABU_FASTRPC_QUIESCE_MS	2000	/* FastRPC/glink settle window */

/* PDC pin the SPMI arbiter summary (and so every PMIC interrupt) arrives on */
#define NABU_PDC_SPMI_PIN	1

static int nabu_suspend_enter(suspend_state_t state)
{
	u64 settle, window, start;
	int i;

	if (!psci_ops.cpu_suspend)
		return -EOPNOTSUPP;

	/* phase marker: about to hand the SoC to PSCI (SDAM black box) */
	nabu_suspend_mark(0xe1);

	/*
	 * PSCI returns immediately while any interrupt is pending at the GIC,
	 * and the SPMI arbiter summary is a chained interrupt, so
	 * suspend_device_irqs() never masks or synchronises it: a single
	 * latched PMIC event (a power on key event from boot, an RTC alarm,
	 * the key release of the press that requested the suspend) keeps the
	 * line asserted and the AOSS state is never entered.
	 *
	 * Let the interrupt path run once before each attempt so the PMIC
	 * latch and the arbiter status are acknowledged the normal way (the
	 * generic chained flow, not a hand made EOI), and retry until the
	 * state really sticks.  No PMIC/SDAM access is made here: the bus is
	 * partly gated at this point and a transaction can stall.
	 */
	settle = (u64)arch_timer_get_rate() * NABU_SETTLE_MS / 1000;

	/*
	 * Acknowledge the pending event before every attempt - but only inside
	 * the settle window.  The entry transient (the release of the key that
	 * requested the suspend) latches a PMIC event that keeps the SPMI
	 * summary asserted, and PSCI refuses to sleep while an interrupt is
	 * pending.  Outside that window the interrupts are left alone, because
	 * the pwrkey handler swallows events while suspended and a real wake
	 * press would be lost (the tablet would sleep again with nothing left
	 * to wake it).
	 */
	window = (u64)arch_timer_get_rate() * NABU_WINDOW_MS / 1000;
	start = arch_timer_read_counter();

	for (i = 0; i < 40; i++) {
		u64 t;

		local_irq_enable();
		cpu_relax();
		local_irq_disable();

		t = arch_timer_read_counter();
		psci_cpu_suspend_enter(NABU_PSCI_SUSPEND_STATE);

		if (arch_timer_read_counter() - t > settle)
			break;			/* real wakeup */
		if (arch_timer_read_counter() - start > window)
			break;			/* transient never settles */
		mdelay(10);
	}

	return 0;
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
	/* phase marker: platform entry prepared, CPUs about to go down */
	nabu_suspend_mark(0xe0);
	nabu_pdc_enable_pin(NABU_PDC_SPMI_PIN);
	return 0;
}

static void nabu_suspend_finish(void)
{
	nabu_pdc_disable_pin(NABU_PDC_SPMI_PIN);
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
	/* phase marker: .enter() returned, the SoC really woke up */
	nabu_suspend_mark(0xe2);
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

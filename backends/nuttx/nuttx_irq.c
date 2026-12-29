/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * NuttX backend for ove/irq.h.
 *
 * Context detection is always available; critical sections require ASYNC.
 */

#include "ove/irq.h"
#include "ove/types.h"
#include "ove_config.h"

#include <nuttx/irq.h>
#include <stdbool.h>
#include <stdint.h>
#include "ove_sync_context.h"

#if (defined(CONFIG_OVE_SYNC) || defined(CONFIG_OVE_QUEUE) || defined(CONFIG_OVE_EVENTGROUP) ||  \
     defined(CONFIG_OVE_TIMER) || defined(CONFIG_OVE_WORKQUEUE) || defined(CONFIG_OVE_ASYNC)) && \
	defined(CONFIG_BUILD_FLAT) && !defined(CONFIG_SMP) &&                                    \
	(defined(OVE_SYNC_CORTEX_M) || defined(CONFIG_ARCH_SIM))
#include <nuttx/init.h>
#include <nuttx/sched.h>
#endif

#if defined(CONFIG_OVE_SYNC) || defined(CONFIG_OVE_QUEUE) || defined(CONFIG_OVE_EVENTGROUP) || \
	defined(CONFIG_OVE_TIMER) || defined(CONFIG_OVE_WORKQUEUE)
uint32_t ove_sync_context(void)
{
#if defined(CONFIG_BUILD_FLAT) && !defined(CONFIG_SMP) && \
	(defined(OVE_SYNC_CORTEX_M) || defined(CONFIG_ARCH_SIM))
#ifdef OVE_SYNC_CORTEX_M
	if (!ove_sync_privileged())
		return 0;
	bool blocking = ove_sync_irqs_enabled();
#else
	bool blocking = up_irq_flags() == 0;
#endif
	if ((g_nx_initstate != OSINIT_OSREADY && g_nx_initstate != OSINIT_IDLELOOP) ||
	    up_interrupt_context())
		return 0;
	struct tcb_s *current = nxsched_self();
	if (current == NULL || current->pid == IDLE_PROCESS_ID)
		return 0;
	return OVE_SYNC_CONTEXT_PRODUCER |
	       (blocking ? OVE_SYNC_CONTEXT_RESOURCE | OVE_SYNC_CONTEXT_BLOCKING : 0u);
#else
	return 0;
#endif
}
#endif

#ifdef CONFIG_OVE_ASYNC

#include <sched.h>

#if !defined(CONFIG_BUILD_FLAT) || defined(CONFIG_SMP) || \
	(!defined(OVE_SYNC_CORTEX_M) && !defined(CONFIG_ARCH_SIM))
#error "NuttX ASYNC requires flat single-core Cortex-M3/M4/M7 or sim"
#endif

static void lock_task(void)
{
#ifdef OVE_SYNC_CORTEX_M
	/* The final sched_unlock can switch via SVCall. */
	uint8_t basepri = getbasepri();
	if (!ove_sync_privileged() || getprimask() || getfaultmask() ||
	    (basepri && basepri <= NVIC_SYSH_SVCALL_PRIORITY))
		__builtin_trap();
#endif
	if (g_nx_initstate != OSINIT_OSREADY && g_nx_initstate != OSINIT_IDLELOOP)
		__builtin_trap();
	struct tcb_s *current = nxsched_self();
	if (!current || current->pid == IDLE_PROCESS_ID || current->lockcount < 0 ||
	    current->lockcount >= MAX_LOCK_COUNT)
		__builtin_trap();
#ifdef CONFIG_IRQCOUNT
	if (current->irqcount < 0 || current->irqcount >= INT16_MAX)
		__builtin_trap();
#endif
	sched_lock();
}

ove_irq_key_t ove_irq_lock(void)
{
	/* A task post can switch inside a native IRQ section. Defer that
	 * switch through IRQ restoration, including for nested keys.
	 */
	if (!up_interrupt_context())
		lock_task();
	return (ove_irq_key_t)enter_critical_section();
}

void ove_irq_unlock(ove_irq_key_t key)
{
	leave_critical_section((irqstate_t)key);
	if (!up_interrupt_context())
		sched_unlock();
}

#endif /* CONFIG_OVE_ASYNC */

bool ove_is_in_isr(void)
{
	return up_interrupt_context();
}

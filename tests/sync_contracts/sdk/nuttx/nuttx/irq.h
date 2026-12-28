/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdbool.h>
#ifdef CONFIG_ARCH_SIM
#include <stdint.h>
typedef uint64_t irqstate_t;
irqstate_t up_irq_flags(void);
#else
typedef unsigned irqstate_t;
#endif
irqstate_t enter_critical_section(void);
void leave_critical_section(irqstate_t);
bool up_interrupt_context(void);

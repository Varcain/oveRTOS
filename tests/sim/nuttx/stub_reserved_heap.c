/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/* The shared suite expects the default weak hooks to deny allocations
 * after heap lock, so it has no reserve to prepare. */
void ove_zh_reserved_heap_prepare_(void);

void ove_zh_reserved_heap_prepare_(void)
{
}

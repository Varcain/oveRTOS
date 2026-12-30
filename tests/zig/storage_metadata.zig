// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

// Force @cImport without requiring a complete type or calling native code.
comptime {
    _ = @import("ove").ffi.ove_thread_storage_t;
}

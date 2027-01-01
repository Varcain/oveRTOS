// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Non-volatile key-value storage over the selected RAM or file provider.
//!
//! Keys are case-sensitive. Serialize calls and mount changes. File storage
//! requires a successful mount and uses /nvs.v2 by default. Import legacy
//! /nvs files explicitly. RAM storage is volatile and selected at build time.
//! Wraps `ove/nvs.h`. Keys are null-terminated C strings; values are arbitrary
//! byte blobs sized at write time. Available when `CONFIG_OVE_NVS` is enabled.
//!
//! Keys use nonempty ASCII [A-Za-z0-9_.-] without a leading dot. Invalid or
//! overlong keys return InvalidParam. Native ove_nvs_key_max_len() reflects
//! 63 bytes for RAM or the file backend's configured directory prefix; values are binary.

const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

/// Optional no-op for enabled providers. The application manages the mount.
pub fn init() Error!void {
    try err.fromCode(c.ove_nvs_init());
}

/// Optional no-op. Leaves values and the mount unchanged.
pub fn deinit() void {
    c.ove_nvs_deinit();
}

/// Read the value associated with `key` into `buf`.
///
/// Returns the stored length of the value on success; when it exceeds
/// `buf.len` the value was truncated to fit and only `buf.len` bytes were
/// copied. Returns `Error.NotFound` if the key does not exist, or another
/// `Error` variant for I/O failures.
pub fn read(key: [*:0]const u8, buf: []u8) Error!usize {
    var out_len: usize = 0;
    try err.fromCode(c.ove_nvs_read(key, buf.ptr, buf.len, &out_len));
    return out_len;
}

/// Write `data` under the given `key`, overwriting any existing value.
///
/// Returns `Error` if the key is invalid, storage is full, or an I/O error occurs.
pub fn write(key: [*:0]const u8, data: []const u8) Error!void {
    try err.fromCode(c.ove_nvs_write(key, data.ptr, data.len));
}

/// Delete the value stored under `key`. Erasing a key that is not stored
/// succeeds.
///
/// Returns an `Error` variant for I/O failures.
pub fn erase(key: [*:0]const u8) Error!void {
    try err.fromCode(c.ove_nvs_erase(key));
}

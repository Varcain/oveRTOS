// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Allocator namespace for oveRTOS apps.
//!
//! `std.mem.Allocator` is an interface; the implementation behind it
//! determines whether memory comes from libc malloc (`c_allocator`),
//! the page allocator, or a static byte buffer (`FixedBufferAllocator`).
//! After `ove.run()` locks the heap, wrapped libc allocations return null
//! on FreeRTOS and use a fixed reserve on NuttX, where allocation failure
//! asserts with `CONFIG_DEBUG_ASSERTIONS` outside test mode. Zephyr has no
//! kernel heap in zero-heap builds and leaves libc allocators unwrapped.
//!
//! This namespace re-exports the safe (static-backed) allocators
//! verbatim, and provides `@compileError` shims for the dangerous ones
//! when `CONFIG_OVE_ZERO_HEAP=y`.  Users importing through
//! `ove.allocators.*` get a compile-time error with a clear remediation
//! message. Direct imports from `std.heap` bypass this check.

const std = @import("std");
const pin = @import("pin.zig");

/// `FixedBufferAllocator` — backed by a caller-provided byte slice.
/// The canonical zero-heap-compatible allocator.
pub const FixedBufferAllocator = std.heap.FixedBufferAllocator;

/// `ArenaAllocator` — bump-pointer over a backing allocator.  Safe in
/// zero-heap mode if the backing is static-backed (e.g. an FBA).
pub const ArenaAllocator = std.heap.ArenaAllocator;

/// `MemoryPool(T)` — fixed-size-block pool over a backing allocator.
/// Safe in zero-heap mode under the same condition as `ArenaAllocator`.
pub fn MemoryPool(comptime T: type) type {
    return std.heap.MemoryPool(T);
}

/// `StackFallbackAllocator(N)` tries an N-byte stack buffer first.
/// In zero-heap mode, supply a static-backed fallback allocator.
pub const StackFallbackAllocator = std.heap.StackFallbackAllocator;

// ---------------------------------------------------------------------------
// Banned in zero-heap mode (Layer 1 compile-time refusal).
//
// These allocators use libc malloc or OS allocation APIs such as mmap.
// ---------------------------------------------------------------------------

/// libc malloc.  Banned in zero-heap mode.
///
/// Returns a `std.mem.Allocator` that calls `extern "C" malloc / free /
/// realloc` directly.  Unlike `std.heap.c_allocator`, we don't require
/// `builtin.link_libc` to be true — Zig sees a binding library as
/// `freestanding` since libc is linked at the C-level (picolibc / glibc),
/// not via `zig build`.  Under heap-mode FreeRTOS those `malloc` /
/// `free` / `realloc` symbols are wrapped by
/// `backends/freertos/freertos_libc_malloc.c` so every libc malloc
/// transparently routes through `pvPortMalloc` (single heap policy).
///
/// Over-aligned requests fail before calling malloc if adding the
/// alignment padding or pointer header would overflow `usize`.
pub const c_allocator: std.mem.Allocator = if (pin.zero_heap)
    @compileError(
        \\ove.allocators.c_allocator is unavailable in zero-heap builds.
        \\
        \\Use a static-backed allocator such as std.heap.FixedBufferAllocator.
        \\
        \\    var arena_bytes: [4096]u8 = undefined;
        \\    var fba = std.heap.FixedBufferAllocator.init(&arena_bytes);
        \\    const allocator = fba.allocator();
        \\
        \\Use the same allocator for a typed pool:
        \\
        \\    var pool: ove.allocators.MemoryPool(u32) = .empty;
        \\    defer pool.deinit(allocator);
        \\    const item = try pool.create(allocator);
        \\    defer pool.destroy(item);
    )
else
    libc_allocator_impl.allocator();

const libc_allocator_impl = struct {
    extern fn malloc(usize) ?*anyopaque;
    extern fn free(?*anyopaque) void;
    extern fn realloc(?*anyopaque, usize) ?*anyopaque;

    const vtable: std.mem.Allocator.VTable = .{
        .alloc = allocFn,
        .resize = resizeFn,
        .remap = remapFn,
        .free = freeFn,
    };

    fn allocator() std.mem.Allocator {
        return .{ .ptr = undefined, .vtable = &vtable };
    }

    // For stricter alignment, reserve padding and store the original
    // malloc pointer just before the aligned block for freeFn.
    const max_simple_align = @sizeOf(usize) * 2;

    fn allocFn(
        _: *anyopaque,
        len: usize,
        alignment: std.mem.Alignment,
        _: usize,
    ) ?[*]u8 {
        const align_bytes = alignment.toByteUnits();
        if (align_bytes <= max_simple_align) {
            const p = malloc(len) orelse return null;
            return @ptrCast(@alignCast(p));
        }
        const padded = std.math.add(usize, len, align_bytes) catch return null;
        const total = std.math.add(usize, padded, @sizeOf(usize)) catch return null;
        const raw = malloc(total) orelse return null;
        const raw_addr = @intFromPtr(raw);
        const aligned_addr = std.mem.alignForward(
            usize,
            raw_addr + @sizeOf(usize),
            align_bytes,
        );
        @as(*usize, @ptrFromInt(aligned_addr - @sizeOf(usize))).* = raw_addr;
        return @ptrFromInt(aligned_addr);
    }

    fn resizeFn(
        _: *anyopaque,
        _: []u8,
        _: std.mem.Alignment,
        _: usize,
        _: usize,
    ) bool {
        // No in-place resize support — caller must alloc+memcpy+free.
        return false;
    }

    fn remapFn(
        _: *anyopaque,
        buf: []u8,
        alignment: std.mem.Alignment,
        new_len: usize,
        _: usize,
    ) ?[*]u8 {
        // realloc preserves only natural libc alignment.  For
        // over-aligned allocations the caller falls back to alloc +
        // memcpy + free, which goes through allocFn's manual-align
        // path correctly.
        if (alignment.toByteUnits() > max_simple_align) return null;
        const p = realloc(buf.ptr, new_len) orelse return null;
        return @ptrCast(@alignCast(p));
    }

    fn freeFn(
        _: *anyopaque,
        buf: []u8,
        alignment: std.mem.Alignment,
        _: usize,
    ) void {
        if (alignment.toByteUnits() <= max_simple_align) {
            free(buf.ptr);
            return;
        }
        const aligned_addr = @intFromPtr(buf.ptr);
        const raw_addr = @as(*usize, @ptrFromInt(aligned_addr - @sizeOf(usize))).*;
        free(@ptrFromInt(raw_addr));
    }
};

/// mmap / VirtualAlloc.  Banned in zero-heap mode.
pub const page_allocator = if (pin.zero_heap)
    @compileError(
        \\ove.allocators.page_allocator is unavailable in zero-heap builds.
        \\
        \\Zero-heap mode forbids page-level allocations (mmap on POSIX,
        \\VirtualAlloc on Windows).  Use a FixedBufferAllocator over a
        \\static byte buffer instead.
    )
else
    std.heap.page_allocator;

/// Compatibility name for `std.heap.DebugAllocator`. The default backing
/// allocator needs OS page allocation. Use `c_allocator` on heap-mode
/// firmware without that support. Banned in zero-heap mode.
pub fn GeneralPurposeAllocator(comptime config: anytype) type {
    if (pin.zero_heap) {
        @compileError(
            \\ove.allocators.GeneralPurposeAllocator is unavailable in zero-heap builds.
            \\
            \\The default backing allocator requires OS pages. Use a
            \\FixedBufferAllocator over a static byte buffer instead.
        );
    }
    return std.heap.DebugAllocator(std.mem.zeroInit(std.heap.DebugAllocatorConfig, config));
}

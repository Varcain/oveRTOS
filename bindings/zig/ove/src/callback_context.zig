// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

// The C slot reserves address zero for null. C and allowzero pointers
// cannot reliably distinguish that sentinel from a pointer value.
fn checkPointer(comptime T: type) void {
    const P = switch (@typeInfo(T)) {
        .optional => |o| o.child,
        else => T,
    };
    const info = @typeInfo(P);
    if (info != .pointer or info.pointer.is_allowzero or
        (info.pointer.size != .one and info.pointer.size != .many))
        @compileError("callback context requires a single or many-item Zig pointer " ++
            "(optionally nullable, without allowzero), got " ++ @typeName(T));
}

pub fn parameter(comptime declared: ?type, comptime Arg: type) type {
    const Param = declared orelse @compileError("callback context parameter must have a concrete pointer type");
    checkPointer(Param);
    if (Arg != @TypeOf(null)) checkPointer(Arg);
    return Param;
}

pub fn erase(comptime Param: type, arg: anytype) ?*anyopaque {
    const typed: Param = arg;
    // C passes the pointer back unchanged. The trampoline restores Param.
    const ptr: ?*const anyopaque = @ptrCast(typed);
    return @constCast(ptr);
}

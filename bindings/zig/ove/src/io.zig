// Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const Io = @import("std").Io;

// Stage reads here so Reader.stream advances only by what the sink accepts.
// A full buffer during a delimiter probe cannot accept another byte.
pub fn refill(r: *Io.Reader, limit: Io.Limit) Io.Reader.StreamError![]u8 {
    if (r.bufferedLen() == r.buffer.len) return error.WriteFailed;
    try r.rebase(r.bufferedLen() + 1);
    return limit.slice(r.buffer[r.end..]);
}

// Drain one span at a time. Writer.consume accounts for a short buffered
// prefix and the caller handles the remaining vectors and repetitions.
pub fn firstSpan(w: *Io.Writer, data: []const []const u8, splat: usize) ?[]const u8 {
    if (w.end != 0) return w.buffered();
    for (data[0 .. data.len - @intFromBool(splat == 0)]) |bytes| {
        if (bytes.len != 0) return bytes;
    }
    return null;
}

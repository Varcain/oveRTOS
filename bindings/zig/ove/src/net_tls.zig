// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Verified TLS over a connected TCP stream. Wraps `ove/net_tls.h`
//! when `CONFIG_OVE_NET_TLS` is enabled.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;
const net = @import("net.zig");

/// Supply certificates and keys as DER or PEM. Include the terminating
/// NUL in each PEM slice's length. For mutual TLS, supply both a client
/// certificate (PEM chain leaf first, or one DER certificate) and its
/// matching unencrypted private key.
pub const Config = struct {
    ca_cert: []const u8,
    hostname: [:0]const u8,
    client_cert: ?[]const u8 = null,
    client_key: ?[]const u8 = null,

    fn toNative(self: Config) Error!c.ove_tls_config_t {
        if (self.ca_cert.len == 0 or self.hostname.len == 0) return error.InvalidParam;
        for (self.hostname) |byte| {
            if (byte == 0) return error.InvalidParam;
        }

        var cfg = std.mem.zeroes(c.ove_tls_config_t);
        cfg.ca_cert = self.ca_cert.ptr;
        cfg.ca_cert_len = self.ca_cert.len;
        cfg.hostname = self.hostname.ptr;
        if (self.client_cert) |cert| {
            const key = self.client_key orelse return error.InvalidParam;
            if (cert.len == 0 or key.len == 0) return error.InvalidParam;
            cfg.client_cert = cert.ptr;
            cfg.client_cert_len = cert.len;
            cfg.client_key = key.ptr;
            cfg.client_key_len = key.len;
        } else if (self.client_key != null) return error.InvalidParam;
        return cfg;
    }
};

/// Movable TLS owner. After moving, use only the new owner. Serialize all
/// operations and keep the allocator alive through cleanup. After a fatal
/// TLS error or peer shutdown, I/O returns error.NetClosed and close()
/// releases resources silently.
///
/// ```zig
/// var tls = try ove.TlsSession.connect(allocator, &stream, config);
/// defer tls.deinit();
/// ```
pub const Session = struct {
    allocator: std.mem.Allocator,
    storage: *c.ove_tls_storage_t,
    handle: c.ove_tls_t,

    /// Handshake and verify the peer. Keep the connected stream alive,
    /// open, unmoved and exclusively available to TLS during this call
    /// and on success until close or deinit completes.
    ///
    /// The allocator backs the session in both modes. mbedTLS also uses
    /// its internal heap or configured pool.
    pub fn connect(allocator: std.mem.Allocator, stream: *net.TcpStream, config: Config) Error!Session {
        if (stream.handle == null) return error.NetClosed;
        const cfg = try config.toNative();

        const storage = try allocator.create(c.ove_tls_storage_t);
        errdefer allocator.destroy(storage);
        var handle: c.ove_tls_t = null;
        try err.fromCode(c.ove_tls_init(&handle, storage));
        if (handle == null) return error.BadHandle;
        errdefer c.ove_tls_deinit(handle);

        try err.fromCode(c.ove_tls_handshake(handle, stream.handle, &cfg));
        return .{ .allocator = allocator, .storage = storage, .handle = handle };
    }

    /// Send at most one TLS record. The payload can be smaller than
    /// CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN (4096 bytes by default).
    /// Use the returned count to send any remaining bytes.
    /// Returns error.OutOfMemory if mbedTLS reports an allocation failure.
    pub fn send(self: *Session, data: []const u8) Error!usize {
        if (self.handle == null) return error.NetClosed;
        var sent: usize = 0;
        try err.fromCode(c.ove_tls_send(self.handle, data.ptr, data.len, &sent));
        return sent;
    }

    /// Receive decrypted bytes. Peer shutdown returns error.NetClosed.
    /// Returns error.OutOfMemory if mbedTLS reports an allocation failure.
    pub fn recv(self: *Session, buf: []u8) Error!usize {
        if (self.handle == null) return error.NetClosed;
        var received: usize = 0;
        try err.fromCode(c.ove_tls_recv(self.handle, buf.ptr, buf.len, &received));
        return received;
    }

    /// Attempt close_notify and release TLS resources. Leave TCP open.
    pub fn close(self: *Session) void {
        if (self.handle == null) return;
        c.ove_tls_close(self.handle);
        self.deinit();
    }

    /// Silently release TLS resources. Safe to repeat after close or deinit.
    pub fn deinit(self: *Session) void {
        if (self.handle == null) return;
        c.ove_tls_deinit(self.handle);
        self.handle = null;
        self.allocator.destroy(self.storage);
    }
};

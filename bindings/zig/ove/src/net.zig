// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Networking primitives for oveRTOS.
//!
//! Provides typed wrappers for BSD-like sockets (TCP and UDP), network
//! interface management, DNS resolution, and socket addresses. TCP streams
//! use an allocator or caller-owned storage in either mode. NetIf and
//! UdpSocket embed storage and require in-place init in zero-heap mode.
//! Call deinit on the owning variable after use.
//!
//! On FreeRTOS, resolve names from an application task outside the lwIP
//! core lock. Before TCP/IP startup completes, only IPv4 literals and
//! localhost (with loopback enabled) resolve. Other names fail with a
//! DNS error. Calls serialize after startup. The timeout covers only
//! the completion wait and excludes mutex waits. Finite waits round up
//! to ticks and saturate at portMAX_DELAY - 1. Zero selects ten seconds.
//! Encoded FOREVER requires native INCLUDE_vTaskSuspend=1 for indefinite
//! waiting. Other engines use their own DNS timeout policies.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;
const pin = @import("pin.zig");

// ---------------------------------------------------------------------------
// Address  (value type, no kernel resource)
// ---------------------------------------------------------------------------

/// Socket address.  Value type — copyable, small.  The underlying
/// `ove_sockaddr_t` carries a 16-byte address buffer (IPv4 + IPv6
/// capable on the C side), but the Zig-side constructors and
/// accessors here are IPv4-only — `ipv4(...)` builds an address,
/// `octets()` returns the first 4 bytes.
pub const Address = struct {
    inner: c.ove_sockaddr_t,

    pub fn ipv4(a: u8, b: u8, addr_c: u8, d: u8, p: u16) Address {
        var addr: c.ove_sockaddr_t = std.mem.zeroes(c.ove_sockaddr_t);
        c.ove_sockaddr_ipv4(&addr, a, b, addr_c, d, p);
        return .{ .inner = addr };
    }

    pub fn any(p: u16) Address {
        return ipv4(0, 0, 0, 0, p);
    }

    pub fn port(self: Address) u16 {
        return self.inner.port;
    }

    pub fn withPort(self: Address, p: u16) Address {
        var copy = self;
        copy.inner.port = p;
        return copy;
    }

    pub fn octets(self: Address) [4]u8 {
        return .{ self.inner.addr[0], self.inner.addr[1], self.inner.addr[2], self.inner.addr[3] };
    }
};

// ---------------------------------------------------------------------------
// NetIfConfig  (value type)
// ---------------------------------------------------------------------------

/// Network interface configuration with immutable builder pattern.
pub const NetIfConfig = struct {
    inner: c.ove_netif_config_t,

    pub fn init() NetIfConfig {
        return .{ .inner = std.mem.zeroes(c.ove_netif_config_t) };
    }

    pub fn dhcp(self: NetIfConfig) NetIfConfig {
        var copy = self;
        copy.inner.use_dhcp = 1;
        return copy;
    }

    pub fn staticIp(self: NetIfConfig, ip: Address, mask: Address, gw: Address) NetIfConfig {
        var copy = self;
        copy.inner.use_dhcp = 0;
        copy.inner.static_ip = ip.inner;
        copy.inner.netmask = mask.inner;
        copy.inner.gateway = gw.inner;
        return copy;
    }

    pub fn dns(self: NetIfConfig, addr: Address) NetIfConfig {
        var copy = self;
        copy.inner.dns = addr.inner;
        return copy;
    }
};

// ---------------------------------------------------------------------------
// NetIf
// ---------------------------------------------------------------------------

/// Network interface handle.
///
/// Serialize calls on each handle. On FreeRTOS, competing or repeated `up`
/// calls return `error.Busy` until `down` or `deinit` releases ownership.
/// `deinit` preserves connectivity.
/// On Zephyr, `up` returns `error.Busy` during another setup, an address
/// change or an oveRTOS DNS lookup. `error.NetDnsFail` can leave IP changes
/// in place and the previous DNS server unavailable.
///
/// Heap mode (value-returning):
///
/// ```zig
/// var nif = try ove.NetIf.create();
/// defer nif.deinit();
/// try nif.up(ove.NetIfConfig.init().dhcp());
/// ```
///
/// Zero-heap mode (two-phase init):
///
/// ```zig
/// var nif: ove.NetIf = undefined;
/// try nif.init();
/// defer nif.deinit();
/// ```
pub const NetIf = if (pin.zero_heap) ZeroHeapNetIf else HeapNetIf;

const HeapNetIf = struct {
    handle: c.ove_netif_t,

    pub fn create() Error!NetIf {
        var h: c.ove_netif_t = null;
        try err.fromCode(c.ove_netif_create(&h));
        return .{ .handle = h };
    }

    /// Idempotent — clears `handle` after destroy so `defer deinit()`
    /// after an explicit `deinit()` is safe (the second call sees a
    /// null handle and short-circuits, avoiding a double free that
    /// would corrupt the kmm freelist).
    pub fn deinit(self: *NetIf) void {
        if (self.handle == null) return;
        c.ove_netif_destroy(self.handle);
        self.handle = null;
    }

    /// If FreeRTOS cannot reserve two lwIP mutexes and a mailbox or create
    /// the TCP/IP task, `up` releases the claim and returns `error.OutOfMemory`.
    /// Retry `up` when resources are available.
    /// Zephyr static IPv4 setup needs an unambiguous non-link-local address.
    /// Before replacing it, stop all users of the old address, including
    /// incoming and outgoing connection attempts, and close sockets bound
    /// to it. Replacement returns `error.Busy` for a tentative address or
    /// extra native address references. This check can miss users.
    /// With address conflict detection enabled, otherwise eligible
    /// replacements return `error.NotSupported`.
    /// Native replacement failure can leave the interface without an address.
    pub fn up(self: *NetIf, cfg: NetIfConfig) Error!void {
        try err.fromCode(c.ove_netif_up(self.handle, &cfg.inner));
    }

    pub fn down(self: *NetIf) void {
        c.ove_netif_down(self.handle);
    }

    pub const AddrInfo = struct { ip: Address, gateway: Address, netmask: Address };

    pub fn getAddr(self: *NetIf) Error!AddrInfo {
        var ip = std.mem.zeroes(c.ove_sockaddr_t);
        var gw = std.mem.zeroes(c.ove_sockaddr_t);
        var nm = std.mem.zeroes(c.ove_sockaddr_t);
        try err.fromCode(c.ove_netif_get_addr(self.handle, &ip, &gw, &nm));
        return .{ .ip = .{ .inner = ip }, .gateway = .{ .inner = gw }, .netmask = .{ .inner = nm } };
    }
};

const ZeroHeapNetIf = struct {
    storage: c.ove_netif_storage_t,
    handle: c.ove_netif_t,
    tracker: pin.Tracker,

    pub fn init(self: *NetIf) Error!void {
        self.storage = std.mem.zeroes(c.ove_netif_storage_t);
        self.handle = null;
        self.tracker = .{};
        try err.fromCode(c.ove_netif_init(&self.handle, &self.storage));
        self.tracker.record(self);
    }

    pub fn deinit(self: *NetIf) void {
        self.tracker.assertSame(self, "ove.NetIf");
        if (self.handle == null) return;
        c.ove_netif_deinit(self.handle);
        self.handle = null;
        self.tracker.clear();
    }

    /// If FreeRTOS cannot reserve two lwIP mutexes and a mailbox or create
    /// the TCP/IP task, `up` releases the claim and returns `error.OutOfMemory`.
    /// Retry `up` when resources are available.
    /// Zephyr static IPv4 setup needs an unambiguous non-link-local address.
    /// Before replacing it, stop all users of the old address, including
    /// incoming and outgoing connection attempts, and close sockets bound
    /// to it. Replacement returns `error.Busy` for a tentative address or
    /// extra native address references. This check can miss users.
    /// With address conflict detection enabled, otherwise eligible
    /// replacements return `error.NotSupported`.
    /// Native replacement failure can leave the interface without an address.
    pub fn up(self: *NetIf, cfg: NetIfConfig) Error!void {
        self.tracker.assertSame(self, "ove.NetIf");
        try err.fromCode(c.ove_netif_up(self.handle, &cfg.inner));
    }

    pub fn down(self: *NetIf) void {
        self.tracker.assertSame(self, "ove.NetIf");
        c.ove_netif_down(self.handle);
    }

    pub const AddrInfo = struct { ip: Address, gateway: Address, netmask: Address };

    pub fn getAddr(self: *NetIf) Error!AddrInfo {
        self.tracker.assertSame(self, "ove.NetIf");
        var ip = std.mem.zeroes(c.ove_sockaddr_t);
        var gw = std.mem.zeroes(c.ove_sockaddr_t);
        var nm = std.mem.zeroes(c.ove_sockaddr_t);
        try err.fromCode(c.ove_netif_get_addr(self.handle, &ip, &gw, &nm));
        return .{ .ip = .{ .inner = ip }, .gateway = .{ .inner = gw }, .netmask = .{ .inner = nm } };
    }
};

// ---------------------------------------------------------------------------
// TcpStream
// ---------------------------------------------------------------------------

/// Movable single owner. Retire the source after a move and stop all
/// users before moving or closing. Keep backing alive until deinit returns.
pub const TcpStream = struct {
    allocator: ?std.mem.Allocator,
    slot: ?*Storage,
    handle: c.ove_socket_t,

    const enabled = @hasDecl(c, "CONFIG_OVE_NET");
    const Incoming = struct { listener: c.ove_socket_t, timeout_ns: u64 };

    /// Initialize with .{} and keep stationary until deinit returns.
    pub const Storage = if (enabled) struct {
        claimed: std.atomic.Value(bool) = .init(false),
        native: c.ove_socket_storage_t = undefined,
    } else struct {};

    pub fn init(allocator: std.mem.Allocator) Error!TcpStream {
        return allocate(allocator, null);
    }

    pub fn initIn(slot: *Storage) Error!TcpStream {
        return start(slot, null);
    }

    /// Reserve client storage before waiting for a connection.
    pub fn accept(self: *TcpStream, allocator: std.mem.Allocator, timeout_ns: u64) Error!TcpStream {
        return allocate(allocator, .{ .listener = self.handle, .timeout_ns = timeout_ns });
    }

    /// A busy slot leaves pending connections queued.
    pub fn acceptIn(self: *TcpStream, slot: *Storage, timeout_ns: u64) Error!TcpStream {
        return start(slot, .{ .listener = self.handle, .timeout_ns = timeout_ns });
    }

    fn allocate(allocator: std.mem.Allocator, incoming: ?Incoming) Error!TcpStream {
        if (!enabled) return error.NotSupported;
        const slot = try allocator.create(Storage);
        errdefer allocator.destroy(slot);
        slot.* = .{};
        var stream = try start(slot, incoming);
        stream.allocator = allocator;
        return stream;
    }

    fn start(slot: *Storage, incoming: ?Incoming) Error!TcpStream {
        if (!enabled) return error.NotSupported;
        if (slot.claimed.cmpxchgStrong(false, true, .acquire, .monotonic) != null) return error.Busy;
        errdefer slot.claimed.store(false, .release);

        slot.native = std.mem.zeroes(c.ove_socket_storage_t);
        var handle: c.ove_socket_t = null;
        if (incoming) |request| {
            try err.fromCode(c.ove_socket_accept(request.listener, &handle, &slot.native, request.timeout_ns));
        } else {
            try err.fromCode(c.ove_socket_open(&handle, &slot.native, c.OVE_AF_INET, c.OVE_SOCK_STREAM));
        }
        return .{ .allocator = null, .slot = slot, .handle = handle };
    }

    pub fn deinit(self: *TcpStream) void {
        if (!enabled) return;
        const slot = self.slot orelse return;
        c.ove_socket_close(self.handle);
        self.handle = null;
        self.slot = null;
        if (self.allocator) |allocator| allocator.destroy(slot) else slot.claimed.store(false, .release);
    }

    pub fn connect(self: *TcpStream, addr: Address, timeout_ns: u64) Error!void {
        try err.fromCode(c.ove_socket_connect(self.handle, &addr.inner, timeout_ns));
    }

    pub fn send(self: *TcpStream, data: []const u8) Error!usize {
        var sent: usize = 0;
        try err.fromCode(c.ove_socket_send(self.handle, data.ptr, data.len, &sent));
        return sent;
    }

    /// Send the entire buffer, looping over `send` until every byte is
    /// written. A send that makes no progress returns error.NetClosed.
    pub fn sendAll(self: *TcpStream, data: []const u8) Error!void {
        var total: usize = 0;
        while (total < data.len) {
            const sent = try self.send(data[total..]);
            if (sent == 0) return error.NetClosed;
            total += sent;
        }
    }

    pub fn recv(self: *TcpStream, buf: []u8, timeout_ns: u64) Error!usize {
        var received: usize = 0;
        try err.fromCode(c.ove_socket_recv(self.handle, buf.ptr, buf.len, &received, timeout_ns));
        return received;
    }

    pub fn bind(self: *TcpStream, addr: Address) Error!void {
        try err.fromCode(c.ove_socket_bind(self.handle, &addr.inner));
    }

    pub fn listen(self: *TcpStream, backlog: i32) Error!void {
        try err.fromCode(c.ove_socket_listen(self.handle, backlog));
    }
};

// ---------------------------------------------------------------------------
// UdpSocket
// ---------------------------------------------------------------------------

/// UDP datagram socket.
pub const UdpSocket = if (pin.zero_heap) ZeroHeapUdpSocket else HeapUdpSocket;

const HeapUdpSocket = struct {
    handle: c.ove_socket_t,

    pub fn create() Error!UdpSocket {
        var h: c.ove_socket_t = null;
        try err.fromCode(c.ove_socket_create(&h, c.OVE_AF_INET, c.OVE_SOCK_DGRAM));
        return .{ .handle = h };
    }

    /// Idempotent — see HeapNetIf.deinit.
    pub fn deinit(self: *UdpSocket) void {
        if (self.handle == null) return;
        c.ove_socket_destroy(self.handle);
        self.handle = null;
    }

    pub fn bind(self: *UdpSocket, addr: Address) Error!void {
        try err.fromCode(c.ove_socket_bind(self.handle, &addr.inner));
    }

    pub fn sendTo(self: *UdpSocket, data: []const u8, dest: Address) Error!usize {
        var sent: usize = 0;
        try err.fromCode(c.ove_socket_sendto(self.handle, data.ptr, data.len, &sent, &dest.inner));
        return sent;
    }

    /// An empty datagram returns zero bytes and the sender's address.
    /// An empty buffer returns error.InvalidParam without consuming a datagram.
    pub fn recvFrom(self: *UdpSocket, buf: []u8, timeout_ns: u64) Error!struct { len: usize, src: Address } {
        var received: usize = 0;
        var src: c.ove_sockaddr_t = std.mem.zeroes(c.ove_sockaddr_t);
        try err.fromCode(c.ove_socket_recvfrom(self.handle, buf.ptr, buf.len, &received, &src, timeout_ns));
        return .{ .len = received, .src = .{ .inner = src } };
    }
};

const ZeroHeapUdpSocket = struct {
    storage: c.ove_socket_storage_t,
    handle: c.ove_socket_t,
    tracker: pin.Tracker,

    pub fn init(self: *UdpSocket) Error!void {
        self.storage = std.mem.zeroes(c.ove_socket_storage_t);
        self.handle = null;
        self.tracker = .{};
        try err.fromCode(c.ove_socket_open(&self.handle, &self.storage, c.OVE_AF_INET, c.OVE_SOCK_DGRAM));
        self.tracker.record(self);
    }

    pub fn deinit(self: *UdpSocket) void {
        self.tracker.assertSame(self, "ove.UdpSocket");
        if (self.handle == null) return;
        c.ove_socket_close(self.handle);
        self.handle = null;
        self.tracker.clear();
    }

    pub fn bind(self: *UdpSocket, addr: Address) Error!void {
        self.tracker.assertSame(self, "ove.UdpSocket");
        try err.fromCode(c.ove_socket_bind(self.handle, &addr.inner));
    }

    pub fn sendTo(self: *UdpSocket, data: []const u8, dest: Address) Error!usize {
        self.tracker.assertSame(self, "ove.UdpSocket");
        var sent: usize = 0;
        try err.fromCode(c.ove_socket_sendto(self.handle, data.ptr, data.len, &sent, &dest.inner));
        return sent;
    }

    /// An empty datagram returns zero bytes and the sender's address.
    /// An empty buffer returns error.InvalidParam without consuming a datagram.
    pub fn recvFrom(self: *UdpSocket, buf: []u8, timeout_ns: u64) Error!struct { len: usize, src: Address } {
        self.tracker.assertSame(self, "ove.UdpSocket");
        var received: usize = 0;
        var src: c.ove_sockaddr_t = std.mem.zeroes(c.ove_sockaddr_t);
        try err.fromCode(c.ove_socket_recvfrom(self.handle, buf.ptr, buf.len, &received, &src, timeout_ns));
        return .{ .len = received, .src = .{ .inner = src } };
    }
};

// ---------------------------------------------------------------------------
// DNS
// ---------------------------------------------------------------------------

pub const dns = struct {
    pub fn resolve(hostname: [:0]const u8, timeout_ns: u64) Error!Address {
        var addr: c.ove_sockaddr_t = std.mem.zeroes(c.ove_sockaddr_t);
        try err.fromCode(c.ove_dns_resolve(hostname.ptr, &addr, timeout_ns));
        return .{ .inner = addr };
    }
};

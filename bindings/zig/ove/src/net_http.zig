// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! HTTP/1.1 client with explicit cleanup.
//!
//! Serialize requests on each client and finish them before `deinit()`.
//! Keep a zero-heap client at its original address from `init()` to `deinit()`.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;
const pin = @import("pin.zig");

// ---------------------------------------------------------------------------
// Method
// ---------------------------------------------------------------------------

/// HTTP request method.
pub const Method = enum(c_int) {
    get = c.OVE_HTTP_GET,
    post = c.OVE_HTTP_POST,
    put = c.OVE_HTTP_PUT,
    delete = c.OVE_HTTP_DELETE,
    patch = c.OVE_HTTP_PATCH,
};

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------

/// HTTP request header (name-value pair).
///
/// Both `name` and `value` must be sentinel-terminated strings.
pub const Header = struct {
    name: [*:0]const u8,
    value: [*:0]const u8,
};

// ---------------------------------------------------------------------------
// Response
// ---------------------------------------------------------------------------

/// Use `defer resp.destroy()` for each successful request. Heap responses
/// own their body and headers and can outlive the client. In zero-heap
/// builds both slices borrow the client's buffer. Read or copy the bytes
/// before the next request on that client (even one that fails) or `deinit()`.
pub const Response = struct {
    raw: c.ove_http_response_t,

    /// HTTP status code (e.g. 200, 404).
    pub fn status(self: Response) i32 {
        return self.raw.status;
    }

    /// Response body as a byte slice (empty if no body).
    pub fn body(self: Response) []const u8 {
        if (self.raw.body == null or self.raw.body_len == 0) return &.{};
        const ptr: [*]const u8 = @ptrCast(self.raw.body);
        return ptr[0..self.raw.body_len];
    }

    /// Raw response headers as a byte slice.
    pub fn headers(self: Response) []const u8 {
        if (self.raw.headers == null or self.raw.headers_len == 0) return &.{};
        const ptr: [*]const u8 = @ptrCast(self.raw.headers);
        return ptr[0..self.raw.headers_len];
    }

    /// Clear the response and free any heap-owned buffers. Safe to repeat
    /// on the same variable. Never destroy a second copy of an owning response.
    pub fn destroy(self: *Response) void {
        c.ove_http_response_free(&self.raw);
    }
};

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

/// HTTP/1.1 client.
///
/// Heap mode (value-returning):
///
/// ```zig
/// var http = try ove.net_http.Client.create();
/// defer http.deinit();
/// var resp = try http.get("http://example.com/");
/// defer resp.destroy();
/// ```
///
/// A zero-heap client embeds the response buffer and, with
/// `CONFIG_OVE_NET_TLS`, the TLS session. On small stacks declare
/// `http` at file scope and initialise it in the worker.
///
/// ```zig
/// var http: ove.net_http.Client = undefined;
/// try http.init();
/// defer http.deinit();
/// ```
pub const Client = if (pin.zero_heap) ZeroHeapClient else HeapClient;

/// Configure the process-wide HTTPS TLS policy (see `ove_http_set_tls`).
///
/// HTTPS requests fail closed with an empty `ca_cert` unless `allow_insecure`
/// is true. Call from thread context only. Each request snapshots the policy
/// once before the handshake and can see the state between separate calls to
/// `setTls` and `setClientCert`. Keep the borrowed CA alive and unchanged
/// until replaced or cleared and all requests using it have finished.
pub fn setTls(ca_cert: []const u8, allow_insecure: bool) void {
    c.ove_http_set_tls(
        if (ca_cert.len == 0) null else ca_cert.ptr,
        ca_cert.len,
        @intFromBool(allow_insecure),
    );
}

/// Set the process-wide HTTPS client certificate for mutual TLS (see
/// `ove_http_set_client_cert`); empty slices for both stop presenting one.
///
/// A certificate (PEM may hold a chain, leaf first; DER holds one) and its
/// unencrypted RSA or EC key.  A PEM slice must include its terminating NUL,
/// as mbedTLS requires — for `@embedFile` data use `pem[0 .. pem.len + 1]`.
/// The certificate or chain goes out in one TLS record, so it must fit
/// `CONFIG_OVE_NET_TLS_OUT_CONTENT_LEN` (4 KB by default).
///
/// Call from thread context only. The pair updates together, independently
/// of `setTls`. Keep both borrowed buffers alive and unchanged until replaced
/// or cleared and all requests using them have finished.
///
/// Only one of the two given is `error.InvalidParam`, as is, at request time,
/// a key that does not match; without TLS support (`CONFIG_OVE_NET_TLS`) it
/// is `error.NotSupported`.
pub fn setClientCert(cert: []const u8, key: []const u8) Error!void {
    try err.fromCode(c.ove_http_set_client_cert(
        if (cert.len == 0) null else cert.ptr,
        cert.len,
        if (key.len == 0) null else key.ptr,
        key.len,
    ));
}

const HeapClient = struct {
    handle: c.ove_http_client_t,

    pub fn create() Error!Client {
        var h: c.ove_http_client_t = null;
        try err.fromCode(c.ove_http_client_create(&h));
        return .{ .handle = h };
    }

    /// Idempotent — clears `handle` after destroy so a redundant
    /// `defer client.deinit()` after an explicit `deinit()` is safe.
    pub fn deinit(self: *Client) void {
        if (self.handle == null) return;
        c.ove_http_client_destroy(self.handle);
        self.handle = null;
    }

    /// Perform an HTTP GET request.
    pub fn get(self: *Client, url: [:0]const u8) Error!Response {
        var raw: c.ove_http_response_t = std.mem.zeroes(c.ove_http_response_t);
        try err.fromCode(c.ove_http_get(self.handle, url.ptr, &raw));
        return .{ .raw = raw };
    }

    /// Perform an HTTP POST request.
    pub fn post(self: *Client, url: [:0]const u8, content_type: [:0]const u8, body_data: []const u8) Error!Response {
        var raw: c.ove_http_response_t = std.mem.zeroes(c.ove_http_response_t);
        try err.fromCode(c.ove_http_post(self.handle, url.ptr, content_type.ptr, body_data.ptr, body_data.len, &raw));
        return .{ .raw = raw };
    }

    /// Perform an HTTP request with explicit method, optional body, and
    /// optional extra headers.
    pub fn requestEx(
        self: *Client,
        method: Method,
        url: [:0]const u8,
        content_type: ?[:0]const u8,
        body_data: ?[]const u8,
        hdrs: ?[]const Header,
    ) Error!Response {
        return requestExImpl(self.handle, method, url, content_type, body_data, hdrs);
    }
};

const ZeroHeapClient = struct {
    storage: c.ove_http_client_storage_t,
    handle: c.ove_http_client_t,
    tracker: pin.Tracker,

    pub fn init(self: *Client) Error!void {
        // The native initializer clears the entire storage in place.
        self.handle = null;
        self.tracker = .{};
        try err.fromCode(c.ove_http_client_init(&self.handle, &self.storage));
        self.tracker.record(self);
    }

    pub fn deinit(self: *Client) void {
        self.tracker.assertSame(self, "ove.HttpClient");
        if (self.handle == null) return;
        c.ove_http_client_deinit(self.handle);
        self.handle = null;
        self.tracker.clear();
    }

    /// Perform an HTTP GET request.
    pub fn get(self: *Client, url: [:0]const u8) Error!Response {
        self.tracker.assertSame(self, "ove.HttpClient");
        var raw: c.ove_http_response_t = std.mem.zeroes(c.ove_http_response_t);
        try err.fromCode(c.ove_http_get(self.handle, url.ptr, &raw));
        return .{ .raw = raw };
    }

    /// Perform an HTTP POST request.
    pub fn post(self: *Client, url: [:0]const u8, content_type: [:0]const u8, body_data: []const u8) Error!Response {
        self.tracker.assertSame(self, "ove.HttpClient");
        var raw: c.ove_http_response_t = std.mem.zeroes(c.ove_http_response_t);
        try err.fromCode(c.ove_http_post(self.handle, url.ptr, content_type.ptr, body_data.ptr, body_data.len, &raw));
        return .{ .raw = raw };
    }

    pub fn requestEx(
        self: *Client,
        method: Method,
        url: [:0]const u8,
        content_type: ?[:0]const u8,
        body_data: ?[]const u8,
        hdrs: ?[]const Header,
    ) Error!Response {
        self.tracker.assertSame(self, "ove.HttpClient");
        return requestExImpl(self.handle, method, url, content_type, body_data, hdrs);
    }
};

fn requestExImpl(
    handle: c.ove_http_client_t,
    method: Method,
    url: [:0]const u8,
    content_type: ?[:0]const u8,
    body_data: ?[]const u8,
    hdrs: ?[]const Header,
) Error!Response {
    const ct_ptr: ?[*]const u8 = if (content_type) |ct| ct.ptr else null;
    const body_ptr: ?[*]const u8 = if (body_data) |b| b.ptr else null;
    const body_len: usize = if (body_data) |b| b.len else 0;

    const max_headers = 16;
    var c_headers: [max_headers]c.ove_http_header_t = std.mem.zeroes([max_headers]c.ove_http_header_t);
    var header_count: usize = 0;
    if (hdrs) |h| {
        header_count = @min(h.len, max_headers);
        for (0..header_count) |i| {
            c_headers[i].name = h[i].name;
            c_headers[i].value = h[i].value;
        }
    }

    var raw: c.ove_http_response_t = std.mem.zeroes(c.ove_http_response_t);
    try err.fromCode(c.ove_http_request_ex(
        handle,
        @intCast(@intFromEnum(method)),
        url.ptr,
        ct_ptr,
        body_ptr,
        body_len,
        &c_headers,
        header_count,
        &raw,
    ));
    return .{ .raw = raw };
}

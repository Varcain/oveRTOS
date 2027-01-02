// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Embedded HTTP server (singleton).
//!
//! Routes are registered with typed Zig handler functions via a comptime
//! trampoline — no raw C function pointers in application code.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

// ---------------------------------------------------------------------------
// Request / ResponseWriter
// ---------------------------------------------------------------------------

/// HTTP request (opaque, borrowed for handler duration).
pub const Request = struct {
    raw: *c.ove_httpd_req_t,

    /// HTTP method string ("GET", "POST", ...).
    pub fn method(self: Request) [*:0]const u8 {
        return @ptrCast(c.ove_httpd_req_method(self.raw));
    }

    /// Full request path.
    pub fn path(self: Request) [*:0]const u8 {
        return @ptrCast(c.ove_httpd_req_path(self.raw));
    }

    /// Query string or null.
    pub fn query(self: Request) ?[*:0]const u8 {
        const p = c.ove_httpd_req_query(self.raw);
        if (p == null) return null;
        return @ptrCast(p);
    }

    /// POST body as a byte slice (empty if none).
    pub fn body(self: Request) []const u8 {
        const p = c.ove_httpd_req_body(self.raw);
        const len = c.ove_httpd_req_body_len(self.raw);
        if (p == null or len == 0) return &.{};
        const ptr: [*]const u8 = @ptrCast(p);
        return ptr[0..len];
    }

    /// Path segment by index (e.g. "/api/leds/0" → segment(2) = "0").
    pub fn segment(self: Request, idx: i32) ?[*:0]const u8 {
        const p = c.ove_httpd_req_segment(self.raw, idx);
        if (p == null) return null;
        return @ptrCast(p);
    }
};

/// HTTP response writer (opaque, borrowed for handler duration).
pub const ResponseWriter = struct {
    raw: *c.ove_httpd_resp_t,

    /// Send a JSON response.
    pub fn json(self: ResponseWriter, status_code: i32, json_str: [:0]const u8) Error!void {
        try err.fromCode(c.ove_httpd_resp_json(self.raw, status_code, json_str.ptr));
    }

    /// Send an HTML response.
    pub fn html(self: ResponseWriter, status_code: i32, html_str: []const u8) Error!void {
        try err.fromCode(c.ove_httpd_resp_html(self.raw, status_code, html_str.ptr, html_str.len));
    }

    /// Send a response with explicit content type. Full-header overflow is
    /// OutOfMemory before I/O, permitting retry/fallback. Any socket attempt
    /// keeps the response sent, even after a partial write or failure.
    pub fn send(self: ResponseWriter, status_code: i32, content_type: [:0]const u8, body_data: []const u8) Error!void {
        try err.fromCode(c.ove_httpd_resp_send(self.raw, status_code, content_type.ptr, body_data.ptr, body_data.len));
    }

    /// Send a pre-gzipped response (adds Content-Encoding: gzip).
    pub fn sendGz(self: ResponseWriter, status_code: i32, content_type: [:0]const u8, body_data: []const u8) Error!void {
        try err.fromCode(c.ove_httpd_resp_send_gz(self.raw, status_code, content_type.ptr, body_data.ptr, body_data.len));
    }

    /// Send an error response; escaped output over 191 bytes is NoSpace
    /// before I/O, without clipping or suppressing fallback.
    pub fn errResponse(self: ResponseWriter, status_code: i32, message: [:0]const u8) Error!void {
        try err.fromCode(c.ove_httpd_resp_error(self.raw, status_code, message.ptr));
    }
};

// ---------------------------------------------------------------------------
// Server functions
// ---------------------------------------------------------------------------

/// Server configuration.
pub const ServerConfig = struct {
    port: u16 = 80,
    max_body_size: i32 = 1024,
};

/// Start the HTTP server.
///
/// Routes may be registered before or after starting, from any thread.
/// Handlers run one at a time on its single `httpd` thread, so a slow
/// handler delays every client.
pub fn start(cfg: ServerConfig) Error!void {
    var cc: c.ove_httpd_config_t = std.mem.zeroes(c.ove_httpd_config_t);
    cc.port = cfg.port;
    cc.max_body_size = cfg.max_body_size;
    try err.fromCode(c.ove_httpd_start(&cc));
}

/// Stop the HTTP server.
///
/// Waits for the server thread, so never call it from a handler.  Open
/// WebSocket connections get a close frame (1001) and their close callback.
pub fn stop() void {
    c.ove_httpd_stop();
}

/// Register a route with a typed Zig handler.
///
/// The handler is wrapped in a comptime trampoline that converts the
/// raw C pointers into `Request` and `ResponseWriter` values. Method over
/// 7 bytes or path over 63 bytes is NameTooLong before slot reservation.
pub fn route(
    method_str: [:0]const u8,
    path_str: [:0]const u8,
    comptime handler: fn (Request, ResponseWriter) Error!void,
) Error!void {
    const Trampoline = struct {
        fn invoke(req: ?*c.ove_httpd_req_t, resp: ?*c.ove_httpd_resp_t) callconv(.c) c_int {
            const zig_req = Request{ .raw = req orelse return c.OVE_ERR_INVALID_PARAM };
            const zig_resp = ResponseWriter{ .raw = resp orelse return c.OVE_ERR_INVALID_PARAM };
            handler(zig_req, zig_resp) catch |e| {
                return switch (e) {
                    error.InvalidParam => c.OVE_ERR_INVALID_PARAM,
                    error.OutOfMemory => c.OVE_ERR_NO_MEMORY,
                    error.NotSupported => c.OVE_ERR_NOT_SUPPORTED,
                    else => -1,
                };
            };
            return 0;
        }
    };
    try err.fromCode(c.ove_httpd_route(method_str.ptr, path_str.ptr, &Trampoline.invoke));
}

/// Register the built-in Tasmota-style dashboard routes.
pub fn registerBuiltinRoutes() void {
    c.ove_httpd_register_builtin_routes();
}

/// Override the backend default queried on each /api/info and /api/network
/// request. Unavailable addresses appear as 0.0.0.0. The listener is unchanged.
/// Set only while stopped and serialize with start and stop. Stop retains
/// the handle. Keep it valid at a stable address and reserve it for the
/// server until you restore the default with null.
pub fn setNetif(handle: c.ove_netif_t) void {
    c.ove_httpd_set_netif(handle);
}

/// Append a log line: the ring keeps 127 bytes and WS receives the full line.
/// This void adapter cannot report validation or delivery failures.
pub fn logAppend(line: [:0]const u8) void {
    c.ove_httpd_log_append(line.ptr);
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

/// WebSocket support (available when CONFIG_OVE_NET_HTTPD_WS is enabled).
pub const ws = if (@hasDecl(c, "ove_httpd_ws_route")) struct {
    /// Register a WebSocket route.
    ///
    /// `on_message` and `on_close` may be null. Path over 63 bytes returns
    /// NameTooLong before consuming a route slot.
    pub fn route(
        path_str: [:0]const u8,
        on_message: c.ove_httpd_ws_handler_t,
        on_close: c.ove_httpd_ws_close_handler_t,
    ) Error!void {
        try err.fromCode(c.ove_httpd_ws_route(path_str.ptr, on_message, on_close));
    }

    /// Send a message to a WebSocket connection, from any thread. If the
    /// send fails the connection is closing: later sends fail, and its close
    /// callback runs on the httpd thread shortly after, which is when `conn`
    /// stops being valid. A frame the client does not take within a second
    /// fails the send, and every other sender waits for it meanwhile.
    pub fn send(conn: *c.ove_httpd_ws_conn_t, data: []const u8) Error!void {
        try err.fromCode(c.ove_httpd_ws_send(conn, data.ptr, data.len));
    }

    /// Broadcast a message to all WebSocket connections on a path, from any
    /// thread; a connection whose send fails is closing, as for `send`.
    ///
    /// Returns a nonnegative sent count or negative native validation error.
    /// Path is at most 63 bytes; an empty path filters only empty paths.
    pub fn broadcast(path_str: [:0]const u8, data: []const u8) c_int {
        return c.ove_httpd_ws_broadcast(path_str.ptr, data.ptr, data.len);
    }

    /// Return the number of active WebSocket connections.
    pub fn activeCount() c_int {
        return c.ove_httpd_ws_active_count();
    }
} else struct {};

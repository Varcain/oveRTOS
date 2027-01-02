// Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const ove = @import("ove");
const c = ove.ffi;
const httpd = ove.net_httpd;
const expect = std.testing.expect;

var registered: c.ove_httpd_handler_t = null;
var registration_result: c_int = c.OVE_OK;

export fn ove_httpd_route(method: [*:0]const u8, path: [*:0]const u8, callback: c.ove_httpd_handler_t) c_int {
    if (!std.mem.eql(u8, std.mem.span(method), "POST") or
        !std.mem.eql(u8, std.mem.span(path), "/test")) return c.OVE_ERR_INVALID_PARAM;
    if (registration_result == c.OVE_OK) registered = callback;
    return registration_result;
}

var calls: usize = 0;
var received_req: ?*c.ove_httpd_req_t = null;
var received_resp: ?*c.ove_httpd_resp_t = null;
var failure: ?ove.Error = null;

fn handler(req: httpd.Request, resp: httpd.ResponseWriter) ove.Error!void {
    calls += 1;
    received_req = req.raw;
    received_resp = resp.raw;
    if (failure) |err| return err;
}

test "typed HTTP route forwards borrowed arguments and translates errors in both directions" {
    try httpd.route("POST", "/test", handler);
    try expect(registered != null);
    const invoke = registered.?;
    var request: u8 = 0;
    var response: u8 = 0;
    const req: *c.ove_httpd_req_t = @ptrCast(&request);
    const resp: *c.ove_httpd_resp_t = @ptrCast(&response);

    try expect(invoke(null, resp) == c.OVE_ERR_INVALID_PARAM);
    try expect(invoke(req, null) == c.OVE_ERR_INVALID_PARAM);
    try expect(calls == 0);
    try expect(invoke(req, resp) == c.OVE_OK);
    try expect(received_req == req and received_resp == resp);
    failure = error.OutOfMemory;
    try expect(invoke(req, resp) == c.OVE_ERR_NO_MEMORY);
    failure = error.InvalidParam;
    try expect(invoke(req, resp) == c.OVE_ERR_INVALID_PARAM);
    failure = error.NotSupported;
    try expect(invoke(req, resp) == c.OVE_ERR_NOT_SUPPORTED);
    failure = error.Timeout;
    try expect(invoke(req, resp) < 0);
    try expect(calls == 5);

    registration_result = c.OVE_ERR_NO_MEMORY;
    try std.testing.expectError(error.OutOfMemory, httpd.route("POST", "/test", handler));
}

// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

const std = @import("std");
const builtin = @import("builtin");
const ove = @import("ove");
const Thread = ove.Thread;
const w = &ove.log.writer;

/// Leak-counting allocator wrapper.  Forwards every call to a backing
/// allocator (`page_allocator`) and tracks the number of live allocations so
/// main() can assert it returned to zero — a wrapper created-but-not-deinit'd
/// shows up as a non-zero count at exit.
///
/// Why not `std.heap.DebugAllocator`?  It *hangs immediately* at run start
/// against this threaded substrate — its mmap/guard-page-per-alloc + internal
/// locking scheme is incompatible with how the substrate manages memory across
/// the pthreads the suite spawns (disabling stack_trace_frames did not help).
/// This thin wrapper behaves like `page_allocator` (which the suite already
/// uses without hanging) plus one atomic counter, so it is hang-free.  The
/// count is atomic because worker threads may alloc/free through it.
const CountingAllocator = struct {
    backing: std.mem.Allocator,
    live: std.atomic.Value(usize) = std.atomic.Value(usize).init(0),

    const vtable = std.mem.Allocator.VTable{
        .alloc = allocFn,
        .resize = resizeFn,
        .remap = remapFn,
        .free = freeFn,
    };

    fn allocator(self: *CountingAllocator) std.mem.Allocator {
        return .{ .ptr = self, .vtable = &vtable };
    }

    fn allocFn(ctx: *anyopaque, len: usize, a: std.mem.Alignment, ra: usize) ?[*]u8 {
        const self: *CountingAllocator = @ptrCast(@alignCast(ctx));
        const p = self.backing.rawAlloc(len, a, ra);
        if (p != null) _ = self.live.fetchAdd(1, .monotonic);
        return p;
    }
    fn resizeFn(ctx: *anyopaque, buf: []u8, a: std.mem.Alignment, new_len: usize, ra: usize) bool {
        const self: *CountingAllocator = @ptrCast(@alignCast(ctx));
        return self.backing.rawResize(buf, a, new_len, ra);
    }
    fn remapFn(ctx: *anyopaque, buf: []u8, a: std.mem.Alignment, new_len: usize, ra: usize) ?[*]u8 {
        const self: *CountingAllocator = @ptrCast(@alignCast(ctx));
        return self.backing.rawRemap(buf, a, new_len, ra);
    }
    fn freeFn(ctx: *anyopaque, buf: []u8, a: std.mem.Alignment, ra: usize) void {
        const self: *CountingAllocator = @ptrCast(@alignCast(ctx));
        self.backing.rawFree(buf, a, ra);
        _ = self.live.fetchSub(1, .monotonic);
    }
};

var counting_allocator = CountingAllocator{ .backing = std.heap.page_allocator };
/// Shared allocator for every primitive constructed in this suite.  Assigned
/// `counting_allocator.allocator()` at the top of main() before any test runs.
var test_allocator: std.mem.Allocator = undefined;

// ---------------------------------------------------------------------------
// Test framework
// ---------------------------------------------------------------------------

const TestFn = *const fn () anyerror!void;

const TestEntry = struct {
    name: []const u8,
    func: TestFn,
};

var total_passed: usize = 0;
var total_failed: usize = 0;

fn runSuite(suite_name: []const u8, tests: []const TestEntry) void {
    w.print("\n=== Zig {s} Tests ===\n", .{suite_name}) catch {};
    w.print("[==========] Running {d} test(s) from {s}\n", .{ tests.len, suite_name }) catch {};
    var passed: usize = 0;
    var failed: usize = 0;
    for (tests) |t| {
        w.print("[ RUN      ] {s}::{s}\n", .{ suite_name, t.name }) catch {};
        if (t.func()) |_| {
            w.print("[       OK ] {s}::{s}\n", .{ suite_name, t.name }) catch {};
            passed += 1;
        } else |err| {
            w.print("[  FAILED  ] {s}::{s}: {}\n", .{ suite_name, t.name, err }) catch {};
            failed += 1;
        }
    }
    w.print("[==========] {d} test(s) from {s} ran ({d} passed, {d} failed)\n", .{ tests.len, suite_name, passed, failed }) catch {};
    if (failed == 0) {
        w.print("[  PASSED  ] {d} test(s) from {s}\n", .{ passed, suite_name }) catch {};
    } else {
        w.print("[  FAILED  ] {d} test(s) from {s}\n", .{ failed, suite_name }) catch {};
    }
    total_passed += passed;
    total_failed += failed;
}

fn expect(ok: bool) !void {
    if (!ok) return error.AssertionFailed;
}

fn expectEqual(comptime T: type, expected: T, actual: T) !void {
    if (expected != actual) return error.AssertionFailed;
}

fn expectError(result: anytype) !void {
    if (result) |_| return error.AssertionFailed else |_| return;
}

// Stricter variant: asserts the call returned a *specific* error variant.
// Prefer this over `expectError` for tests whose value depends on the
// exact error (timeout vs. invalid-arg vs. not-found).
fn expectErrorIs(result: anytype, comptime expected: anyerror) !void {
    if (result) |_| {
        return error.AssertionFailed;
    } else |got| {
        if (got != expected) return error.AssertionFailed;
    }
}

fn testCAllocator() !void {
    const allocator = ove.allocators.c_allocator;
    // Keep oversized requests at comptime so they can never reach libc.
    comptime {
        const max = std.math.maxInt(usize);
        if (allocator.rawAlloc(max, .@"64", 0) != null)
            @compileError("expected alignment padding overflow to fail");
        if (allocator.rawAlloc(max - 64 - @sizeOf(usize) + 1, .@"64", 0) != null)
            @compileError("expected allocation header overflow to fail");
    }

    inline for ([_]std.mem.Alignment{ .@"8", .@"64" }) |alignment| {
        var bytes = try allocator.alignedAlloc(u8, alignment, 17);
        defer allocator.free(bytes);
        try expect(@intFromPtr(bytes.ptr) % alignment.toByteUnits() == 0);
        @memset(bytes, 0xa5);
        bytes = try allocator.realloc(bytes, 97);
        try expect(@intFromPtr(bytes.ptr) % alignment.toByteUnits() == 0);
        for (bytes[0..17]) |byte| try expectEqual(u8, 0xa5, byte);
        bytes[96] = 0xff;
    }
}

// ---------------------------------------------------------------------------
// Mutex tests (9)
// ---------------------------------------------------------------------------

fn testMutexCreate() !void {
    var m = try ove.Mutex.create(test_allocator);
    m.deinit();
}

fn testMutexLockUnlock() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    try m.lockFor(.millis(1000));
    m.unlock();
}

fn testMutexContentionTimeout() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    try m.lockFor(.millis(1000));
    // Same thread, non-recursive: should timeout
    const result = m.lockFor(.{ .ns = 0 });
    try expect(result == error.Timeout);
    m.unlock();
}

fn testMutexLockZeroTimeout() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    // First lock should succeed even with 0 timeout
    try m.lockFor(.{ .ns = 0 });
    m.unlock();
}

fn testMutexRaiiDrop() !void {
    var m = try ove.Mutex.create(test_allocator);
    m.deinit();
}

fn testMutexDeinitIdempotent() !void {
    var m = try ove.Mutex.create(test_allocator);
    m.deinit();
    try expect(m.handle == null);
    try expect(m.storage == null);
    m.deinit();
}

fn testMutexGuardAutoUnlock() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    const guard = try m.acquireFor(.{ .ns = 1000 });
    guard.release();
    // After explicit release, should be able to re-lock
    try m.lockFor(.millis(1000));
    m.unlock();
}

fn testMutexGuardTimeout() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    try m.lockFor(.millis(1000));
    // Lock held, try-lock should fail
    const result = m.lockFor(.{ .ns = 0 });
    try expect(result == error.Timeout);
    m.unlock();
}

fn testMutexErrorMapping() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    try m.lockFor(.millis(1000));
    const result = m.lockFor(.{ .ns = 0 });
    try expect(result == error.Timeout);
    m.unlock();
}

var shared_counter: u32 = 0;
var counter_mutex: ove.Mutex = undefined;

fn counterThread() void {
    var i: u32 = 0;
    while (i < 1000) : (i += 1) {
        counter_mutex.lock();
        shared_counter += 1;
        counter_mutex.unlock();
    }
}

fn testMutexSharedCounter() !void {
    shared_counter = 0;
    counter_mutex = try ove.Mutex.create(test_allocator);
    defer counter_mutex.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "cnt", .priority = .normal }, counterThread, .{});
    // Main thread also increments
    var i: u32 = 0;
    while (i < 1000) : (i += 1) {
        counter_mutex.lock();
        shared_counter += 1;
        counter_mutex.unlock();
    }
    ove.thread.sleepMs(100);
    t.deinit();
    try expectEqual(u32, 2000, shared_counter);
}

// ---------------------------------------------------------------------------
// RecursiveMutex tests (6)
// ---------------------------------------------------------------------------

fn testRecursiveMutexCreate() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    m.deinit();
}

fn testRecursiveMutexLockTwice() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    defer m.deinit();
    try m.lockFor(.millis(1000));
    try m.lockFor(.millis(1000));
    m.unlock();
    m.unlock();
}

fn testRecursiveMutexMatchingUnlocks() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    defer m.deinit();
    try m.lockFor(.millis(1000));
    try m.lockFor(.millis(1000));
    try m.lockFor(.millis(1000));
    m.unlock();
    m.unlock();
    m.unlock();
    // Should be fully unlocked, re-lock succeeds
    try m.lockFor(.{ .ns = 0 });
    m.unlock();
}

fn testRecursiveMutexRaiiDrop() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    m.deinit();
}

fn testRecursiveMutexDeinitIdempotent() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    m.deinit();
    try expect(m.handle == null);
    try expect(m.storage == null);
    m.deinit();
}

fn testRecursiveMutexGuardAutoUnlock() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    defer m.deinit();
    const guard = try m.acquireFor(.{ .ns = 1000 });
    guard.release();
    // After release, should be able to re-lock
    try m.lockFor(.{ .ns = 0 });
    m.unlock();
}

fn testRecursiveMutexGuardNested() !void {
    var m = try ove.RecursiveMutex.create(test_allocator);
    defer m.deinit();
    const g1 = try m.acquireFor(.{ .ns = 1000 });
    const g2 = try m.acquireFor(.{ .ns = 1000 });
    g2.release();
    g1.release();
}

// ---------------------------------------------------------------------------
// Semaphore tests (8)
// ---------------------------------------------------------------------------

fn testSemaphoreCreateBinary() !void {
    var s = try ove.Semaphore.create(test_allocator, 1, 1);
    s.deinit();
}

fn testSemaphoreCreateCounting() !void {
    var s = try ove.Semaphore.create(test_allocator, 0, 10);
    s.deinit();
}

fn testSemaphoreTakeInitialOne() !void {
    var s = try ove.Semaphore.create(test_allocator, 1, 10);
    defer s.deinit();
    try s.timedWait(.{ .ns = 0 });
}

fn testSemaphoreTakeTimeout() !void {
    var s = try ove.Semaphore.create(test_allocator, 0, 10);
    defer s.deinit();
    try expectErrorIs(s.timedWait(.millis(10)), ove.Error.Timeout);
}

fn testSemaphoreGiveThenTake() !void {
    var s = try ove.Semaphore.create(test_allocator, 0, 10);
    defer s.deinit();
    s.post();
    try s.timedWait(.{ .ns = 0 });
}

fn testSemaphoreCounting() !void {
    var s = try ove.Semaphore.create(test_allocator, 0, 10);
    defer s.deinit();
    s.post();
    s.post();
    s.post();
    try s.timedWait(.{ .ns = 0 });
    try s.timedWait(.{ .ns = 0 });
    try s.timedWait(.{ .ns = 0 });
    try expectErrorIs(s.timedWait(.millis(10)), ove.Error.Timeout);
}

var sem_for_thread: ove.Semaphore = undefined;

fn semProducerThread() void {
    ove.thread.sleepMs(50);
    sem_for_thread.post();
}

fn testSemaphoreProducerConsumer() !void {
    sem_for_thread = try ove.Semaphore.create(test_allocator, 0, 1);
    defer sem_for_thread.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "semp", .priority = .normal }, semProducerThread, .{});
    try sem_for_thread.timedWait(.millis(500));
    t.deinit();
}

fn testSemaphoreRaiiDrop() !void {
    var s = try ove.Semaphore.create(test_allocator, 1, 1);
    s.deinit();
}

fn testSemaphoreDeinitIdempotent() !void {
    var s = try ove.Semaphore.create(test_allocator, 1, 1);
    s.deinit();
    try expect(s.handle == null);
    try expect(s.storage == null);
    s.deinit();
}

// ---------------------------------------------------------------------------
// Event tests (7)
// ---------------------------------------------------------------------------

fn testEventCreate() !void {
    var e = try ove.Event.create(test_allocator);
    e.deinit();
}

fn testEventSignalThenWait() !void {
    var e = try ove.Event.create(test_allocator);
    defer e.deinit();
    e.signal();
    try e.timedWait(.millis(1000));
}

fn testEventWaitTimeout() !void {
    var e = try ove.Event.create(test_allocator);
    defer e.deinit();
    try expectErrorIs(e.timedWait(.millis(10)), ove.Error.Timeout);
}

var event_for_thread: ove.Event = undefined;

fn eventSignalThread() void {
    ove.thread.sleepMs(50);
    event_for_thread.signal();
}

fn testEventCrossThread() !void {
    event_for_thread = try ove.Event.create(test_allocator);
    defer event_for_thread.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "esig", .priority = .normal }, eventSignalThread, .{});
    try event_for_thread.timedWait(.millis(500));
    t.deinit();
}

fn testEventSignalFromIsr() !void {
    var e = try ove.Event.create(test_allocator);
    defer e.deinit();
    e.signalFromIsr();
    try e.timedWait(.millis(1000));
}

fn testEventAutoReset() !void {
    var e = try ove.Event.create(test_allocator);
    defer e.deinit();
    e.signal();
    try e.timedWait(.millis(100));
    // Event should auto-reset; second wait should timeout
    try expectErrorIs(e.timedWait(.millis(10)), ove.Error.Timeout);
}

fn testEventRaiiDrop() !void {
    var e = try ove.Event.create(test_allocator);
    e.deinit();
}

fn testEventDeinitIdempotent() !void {
    var e = try ove.Event.create(test_allocator);
    e.deinit();
    try expect(e.handle == null);
    try expect(e.storage == null);
    e.deinit();
}

// ---------------------------------------------------------------------------
// CondVar tests (6)
// ---------------------------------------------------------------------------

fn testCondVarCreate() !void {
    var cv = try ove.CondVar.create(test_allocator);
    cv.deinit();
}

var cv_for_thread: ove.CondVar = undefined;
var cv_mutex_for_thread: ove.Mutex = undefined;
var cv_flag: bool = false;

fn cvWaiterThread() void {
    cv_mutex_for_thread.lock();
    cv_for_thread.wait(cv_mutex_for_thread);
    cv_flag = true;
    cv_mutex_for_thread.unlock();
}

fn testCondVarSignalWakesOne() !void {
    cv_flag = false;
    cv_mutex_for_thread = try ove.Mutex.create(test_allocator);
    defer cv_mutex_for_thread.deinit();
    cv_for_thread = try ove.CondVar.create(test_allocator);
    defer cv_for_thread.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "cvw", .priority = .normal }, cvWaiterThread, .{});
    ove.thread.sleepMs(50);
    cv_for_thread.signal();
    ove.thread.sleepMs(50);
    try expect(cv_flag);
    t.deinit();
}

fn testCondVarWaitTimeout() !void {
    var m = try ove.Mutex.create(test_allocator);
    defer m.deinit();
    var cv = try ove.CondVar.create(test_allocator);
    defer cv.deinit();
    try m.lockFor(.millis(1000));
    try expectErrorIs(cv.timedWait(m, .millis(10)), ove.Error.Timeout);
    m.unlock();
}

var cv_prod_flag: bool = false;
var cv_prod_cv: ove.CondVar = undefined;
var cv_prod_mutex: ove.Mutex = undefined;

fn cvProducerThread() void {
    ove.thread.sleepMs(50);
    cv_prod_mutex.lock();
    cv_prod_flag = true;
    cv_prod_cv.signal();
    cv_prod_mutex.unlock();
}

fn testCondVarProducerConsumer() !void {
    cv_prod_flag = false;
    cv_prod_mutex = try ove.Mutex.create(test_allocator);
    defer cv_prod_mutex.deinit();
    cv_prod_cv = try ove.CondVar.create(test_allocator);
    defer cv_prod_cv.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "cvp", .priority = .normal }, cvProducerThread, .{});
    cv_prod_mutex.lock();
    while (!cv_prod_flag) {
        try cv_prod_cv.timedWait(cv_prod_mutex, .millis(500));
    }
    cv_prod_mutex.unlock();
    try expect(cv_prod_flag);
    t.deinit();
}

fn testCondVarWaitForever() !void {
    cv_prod_flag = false;
    cv_prod_mutex = try ove.Mutex.create(test_allocator);
    defer cv_prod_mutex.deinit();
    cv_prod_cv = try ove.CondVar.create(test_allocator);
    defer cv_prod_cv.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "cvf", .priority = .normal }, cvProducerThread, .{});
    cv_prod_mutex.lock();
    while (!cv_prod_flag) {
        cv_prod_cv.wait(cv_prod_mutex);
    }
    cv_prod_mutex.unlock();
    try expect(cv_prod_flag);
    t.deinit();
}

fn testCondVarRaiiDrop() !void {
    var cv = try ove.CondVar.create(test_allocator);
    cv.deinit();
}

fn testCondVarDeinitIdempotent() !void {
    var cv = try ove.CondVar.create(test_allocator);
    cv.deinit();
    try expect(cv.handle == null);
    try expect(cv.storage == null);
    cv.deinit();
}

// ---------------------------------------------------------------------------
// Queue tests (12)
// ---------------------------------------------------------------------------

const Q5 = ove.Queue(i32, 5);
const Q2 = ove.Queue(i32, 2);
const Q8 = ove.Queue(u32, 8);

fn testQueueStorage() !void {
    var slots: [2]Q5.Storage = undefined;
    var first = try Q5.init(&slots[0]);
    defer first.deinit();
    try first.trySend(&42);
    for (0..2) |_| {
        var second = try Q5.init(&slots[1]);
        defer second.deinit();
        try second.trySend(&17);
        try expectEqual(i32, 17, second.tryRecv() orelse return error.AssertionFailed);
    }
    try expectEqual(i32, 42, first.tryRecv() orelse return error.AssertionFailed);
}

fn testQueueCreateDestroy() !void {
    var q = try Q5.create(test_allocator);
    q.deinit();
}

fn testQueueDeinitIdempotent() !void {
    var q = try Q5.create(test_allocator);
    q.deinit();
    try expect(q.handle == null);
    try expect(q.backing == null);
    q.deinit();
}

fn testQueueSendReceiveSingle() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    const val: i32 = 42;
    try q.sendFor(&val, .millis(1000));
    const received = try q.recvFor(.{ .ns = 1000 });
    try expectEqual(i32, 42, received);
}

fn testQueueFifoOrder() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    var i: i32 = 0;
    while (i < 5) : (i += 1) {
        try q.sendFor(&i, .millis(1000));
    }
    i = 0;
    while (i < 5) : (i += 1) {
        const v = try q.recvFor(.{ .ns = 1000 });
        try expectEqual(i32, i, v);
    }
}

fn testQueueSendFullTimesOut() !void {
    var q = try Q2.create(test_allocator);
    defer q.deinit();
    const a: i32 = 1;
    const b: i32 = 2;
    const c: i32 = 3;
    try q.sendFor(&a, .millis(100));
    try q.sendFor(&b, .millis(100));
    try expectErrorIs(q.sendFor(&c, .millis(10)), ove.Error.Timeout);
}

fn testQueueReceiveEmptyTimesOut() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    try expectErrorIs(q.recvFor(.{ .ns = 10 }), ove.Error.Timeout);
}

fn testQueueSendFromIsr() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    const val: i32 = 99;
    try q.sendFromIsr(&val);
    const received = try q.recvFor(.{ .ns = 100 });
    try expectEqual(i32, 99, received);
}

fn testQueueLenAndCapacity() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    try expect(q.capacity() == 5);
    try expect(q.len() == 0);
    try expect(q.isEmpty());
    var i: i32 = 0;
    while (i < 5) : (i += 1) {
        try q.sendFor(&i, .millis(1000));
    }
    try expect(q.len() == 5);
    try expect(q.lenFromIsr() == 5);
    try expect(q.isFull());
    _ = try q.recvFor(.{ .ns = 1000 });
    try expect(q.len() == 4);
    try expect(!q.isFull());
}

fn testQueueReceiveFromIsr() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    const val: i32 = 77;
    try q.sendFor(&val, .millis(100));
    const received = try q.receiveFromIsr();
    try expectEqual(i32, 77, received);
}

var queue_sum: u32 = 0;
var consumer_queue: Q8 = undefined;

fn queueConsumerThread() void {
    var i: u32 = 0;
    while (i < 5) : (i += 1) {
        const val = consumer_queue.recv();
        queue_sum += val;
    }
}

fn testQueueProducerConsumer() !void {
    queue_sum = 0;
    consumer_queue = try Q8.create(test_allocator);
    defer consumer_queue.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "qcon", .priority = .normal }, queueConsumerThread, .{});
    var i: u32 = 1;
    while (i <= 5) : (i += 1) {
        consumer_queue.send(&i);
    }
    t.deinit();
    try expectEqual(u32, 15, queue_sum);
}

const Pair = extern struct { a: i32, b: i32 };
const QPair = ove.Queue(Pair, 4);

fn testQueueStructItem() !void {
    var q = try QPair.create(test_allocator);
    defer q.deinit();
    const item: Pair = .{ .a = 10, .b = 20 };
    try q.sendFor(&item, .millis(100));
    const got = try q.recvFor(.{ .ns = 100 });
    try expectEqual(i32, 10, got.a);
    try expectEqual(i32, 20, got.b);
}

fn testQueueSendWaitForever() !void {
    var q = try Q5.create(test_allocator);
    defer q.deinit();
    const val: i32 = 123;
    q.send(&val);
    const got = try q.recvFor(.{ .ns = 0 });
    try expectEqual(i32, 123, got);
}

fn testQueueRaiiDrop() !void {
    var q = try Q5.create(test_allocator);
    q.deinit();
}

const QU8 = ove.Queue(u8, 4);
const QU32 = ove.Queue(u32, 4);

fn testQueueTypeSafety() !void {
    var q8 = try QU8.create(test_allocator);
    defer q8.deinit();
    var q32 = try QU32.create(test_allocator);
    defer q32.deinit();
    const v8: u8 = 0xFF;
    const v32: u32 = 0xDEADBEEF;
    try q8.sendFor(&v8, .millis(100));
    try q32.sendFor(&v32, .millis(100));
    try expectEqual(u8, 0xFF, try q8.recvFor(.{ .ns = 100 }));
    try expectEqual(u32, 0xDEADBEEF, try q32.recvFor(.{ .ns = 100 }));
}

// ---------------------------------------------------------------------------
// Timer tests (9)
// ---------------------------------------------------------------------------

var timer_count: u32 = 0;

fn timerCallback() void {
    timer_count += 1;
}

fn testTimerCreateDestroyOneshot() !void {
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 100, .mode = .one_shot }, timerCallback, .{});
    t.deinit();
}

fn testTimerCreateDestroyPeriodic() !void {
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 50, .mode = .periodic }, timerCallback, .{});
    t.deinit();
}

fn testTimerPeriod() !void {
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 100, .mode = .periodic }, timerCallback, .{});
    defer t.deinit();
    try expectEqual(u64, 100_000_000, t.period().ns);
}

fn noopTimerCallback() void {}

fn testTimerClose() !void {
    const live_before = counting_allocator.live.load(.monotonic);
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 50, .mode = .periodic }, noopTimerCallback, .{});
    defer t.deinit();
    try expectEqual(usize, live_before + 1, counting_allocator.live.load(.monotonic));
    try t.start();
    try t.close();
    try expectEqual(usize, live_before, counting_allocator.live.load(.monotonic));
    try expect(t.handle == null);
    try expect(t.storage == null);
    try t.close();
    try expectErrorIs(t.start(), ove.Error.BadHandle);
    try expectErrorIs(t.stop(), ove.Error.BadHandle);
    try expectErrorIs(t.reset(), ove.Error.BadHandle);
    try expectEqual(u64, 0, t.period().ns);
    t.deinit();
    try expectEqual(usize, live_before, counting_allocator.live.load(.monotonic));
}

fn testTimerDeinitIdempotent() !void {
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 100, .mode = .one_shot }, timerCallback, .{});
    t.deinit();
    try expect(t.handle == null);
    try expect(t.storage == null);
    t.deinit();
}

fn testTimerOneshotFiresOnce() !void {
    timer_count = 0;
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 50, .mode = .one_shot }, timerCallback, .{});
    defer t.deinit();
    try t.start();
    ove.thread.sleepMs(200);
    try expectEqual(u32, 1, timer_count);
}

fn testTimerPeriodicFiresMultiple() !void {
    timer_count = 0;
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 50, .mode = .periodic }, timerCallback, .{});
    defer t.deinit();
    try t.start();
    ove.thread.sleepMs(250);
    try t.stop();
    try expect(timer_count >= 3);
}

fn testTimerStopPreventsCallbacks() !void {
    timer_count = 0;
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 50, .mode = .periodic }, timerCallback, .{});
    defer t.deinit();
    try t.start();
    ove.thread.sleepMs(150);
    try t.stop();
    ove.thread.sleepMs(50); // let in-flight callback complete
    const count_at_stop = timer_count;
    ove.thread.sleepMs(200);
    try expectEqual(u32, count_at_stop, timer_count);
}

fn testTimerResetRestarts() !void {
    timer_count = 0;
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 200, .mode = .one_shot }, timerCallback, .{});
    defer t.deinit();
    try t.start();
    ove.thread.sleepMs(100);
    try t.reset();
    ove.thread.sleepMs(100);
    // Should not have fired yet (reset pushed it out)
    try expectEqual(u32, 0, timer_count);
    ove.thread.sleepMs(150);
    try expectEqual(u32, 1, timer_count);
}

fn testTimerDoubleStart() !void {
    timer_count = 0;
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 100, .mode = .periodic }, timerCallback, .{});
    defer t.deinit();
    try t.start();
    try t.start();
    ove.thread.sleepMs(50);
    try t.stop();
}

fn testTimerRaiiDrop() !void {
    var t = try ove.Timer.create(test_allocator, .{ .period_ms = 100, .mode = .periodic }, timerCallback, .{});
    t.deinit();
}

var context_seen = std.atomic.Value(usize).init(0);

fn recordContext(ctx: ?*const usize) void {
    context_seen.store(if (ctx) |value| value.* else 1, .release);
}

fn countTimer(ctx: *std.atomic.Value(usize)) void {
    _ = ctx.fetchAdd(1, .release);
}

fn testTimerStorage() !void {
    var slot: ove.Timer.Storage = undefined;
    var count = std.atomic.Value(usize).init(0);
    var timer = try ove.Timer.init(&slot, .{ .period_ms = 10, .mode = .one_shot }, countTimer, .{&count});
    defer timer.deinit();
    try timer.start();
    try expectEqual(usize, 1, waitNonZero(&count, 1000));
}

fn testTimerContextCallback() !void {
    var count = std.atomic.Value(usize).init(0);
    const cfg: ove.timer.Config = .{ .period_ms = 10, .mode = .one_shot };
    var timer = try ove.Timer.create(test_allocator, cfg, countTimer, .{&count});
    defer timer.deinit();
    try timer.start();
    try expectEqual(usize, 1, waitNonZero(&count, 1000));

    const value: usize = 42;
    for ([_]?*const usize{ &value, null }) |ctx| {
        context_seen.store(0, .release);
        var t = try ove.Timer.create(test_allocator, cfg, recordContext, .{ctx});
        defer t.deinit();
        try t.start();
        try expectEqual(usize, if (ctx == null) 1 else value, waitNonZero(&context_seen, 1000));
    }
}

// ---------------------------------------------------------------------------
// Thread tests (11)
// ---------------------------------------------------------------------------

var thread_ran: bool = false;

fn threadEntry() void {
    thread_ran = true;
}

fn recordTokenContext(stop: ove.StopToken, ctx: ?*const usize) void {
    if (stop.stopPossible()) recordContext(ctx);
}

fn testThreadContextCallback() !void {
    const value: usize = 42;
    const cfg: ove.thread.SpawnConfig = .{ .name = "ctx" };
    context_seen.store(0, .release);
    var plain = try ove.Thread(4096).spawn(test_allocator, cfg, recordContext, .{&value});
    plain.deinit();
    try expectEqual(usize, value, context_seen.load(.acquire));

    for ([_]?*const usize{ &value, null }) |ctx| {
        context_seen.store(0, .release);
        var t = try ove.Thread(4096).spawn(test_allocator, cfg, recordTokenContext, .{ctx});
        t.deinit();
        try expectEqual(usize, if (ctx == null) 1 else value, context_seen.load(.acquire));
    }
}

fn slotWorker(stop: ove.StopToken, seen: *std.atomic.Value(usize)) void {
    seen.store(@intFromPtr(stop.rawHandle()), .release);
    while (!stop.isStopped()) ove.thread.sleepMs(1);
}

fn testThreadStorage() !void {
    const Worker = Thread(4096);
    var slots: [2]Worker.Storage = undefined;
    var seen = [_]std.atomic.Value(usize){.init(0)} ** 2;
    const invalid = ove.thread.SpawnConfig{ .priority = @enumFromInt(32) };
    if (Worker.spawnIn(&slots[0], invalid, slotWorker, .{&seen[0]})) |thread| {
        var unexpected = thread;
        unexpected.deinit();
        return error.AssertionFailed;
    } else |err| {
        try expect(err == ove.Error.InvalidParam);
    }

    var first = try Worker.spawnIn(&slots[0], .{}, slotWorker, .{&seen[0]});
    defer first.deinit();
    var sibling = try Worker.spawnIn(&slots[1], .{}, slotWorker, .{&seen[1]});
    defer sibling.deinit();
    try expect(first.handle != sibling.handle);
    try expectEqual(usize, @intFromPtr(first.handle), waitNonZero(&seen[0], 1000));
    try expectEqual(usize, @intFromPtr(sibling.handle), waitNonZero(&seen[1], 1000));
    first.deinit();
    first.detach();

    seen[0].store(0, .release);
    var next = try Worker.spawnIn(&slots[0], .{}, slotWorker, .{&seen[0]});
    defer next.deinit();
    try expectEqual(usize, @intFromPtr(next.handle), waitNonZero(&seen[0], 1000));
    first.deinit();
    try expect(!next.shouldStop());
    sibling.requestStop();
    try expect(sibling.shouldStop() and !next.shouldStop());
}

fn testThreadCreateDestroy() !void {
    thread_ran = false;
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "test", .priority = .normal }, threadEntry, .{});
    ove.thread.sleepMs(50);
    try expect(thread_ran);
    t.deinit();
}

fn testThreadDeinitIdempotent() !void {
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "tdi", .priority = .normal }, threadEntry, .{});
    t.deinit();
    try expect(t.handle == null);
    try expect(t.backing == null);
    t.deinit();
}

fn testThreadSleepDuration() !void {
    const before = try ove.time.getUs();
    ove.thread.sleepMs(50);
    const after = try ove.time.getUs();
    const elapsed_us = after - before;
    try expect(elapsed_us >= 25_000);
    try expect(elapsed_us <= 150_000);
}

fn testThreadYieldNoCrash() !void {
    ove.thread.yieldCpu();
}

fn testThreadGetSelf() !void {
    _ = ove.thread.getSelf();
}

fn testThreadSetPriority() !void {
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "prio", .priority = .normal }, threadEntry, .{});
    defer t.deinit();
    t.setPriority(.high);
    ove.thread.sleepMs(50);
}

const EmptyPriorityProbe = struct {
    empty: Thread(4096),
    ready: std.atomic.Value(usize) = .init(0),
};

fn emptyPriorityWorker(stop: ove.StopToken, probe: *EmptyPriorityProbe) void {
    probe.empty.setPriority(.high);
    probe.ready.store(1, .release);
    while (!stop.isStopped()) ove.thread.sleepMs(1);
}

fn testThreadEmptySetPriority() !void {
    var probe = EmptyPriorityProbe{ .empty = try Thread(4096).spawn(test_allocator, .{}, threadEntry, .{}) };
    probe.empty.deinit();
    var t = try Thread(4096).spawn(test_allocator, .{ .name = "emptyprio", .priority = .normal }, emptyPriorityWorker, .{&probe});
    defer t.deinit();
    try expectEqual(usize, 1, waitNonZero(&probe.ready, 1000));
    var buf: [16]ove.thread.ThreadInfo = undefined;
    for (try ove.thread.threadList(&buf)) |*info| {
        if (std.mem.eql(u8, info.name(), "emptyprio")) return expect(info.prio() == .normal);
    }
    return error.TestUnexpectedResult;
}

fn testPriorityScale() !void {
    const P = ove.Priority;
    const mid = P.normal.above(1);
    try expect(mid.level() > P.normal.level() and mid.level() < P.above_normal.level());
    try expectEqual(P, P.max, P.high.above(100));
    try expectEqual(P, P.max, P.critical.above(1));
    try expectEqual(P, P.below_normal, P.normal.below(4));
    try expectEqual(P, P.idle, P.low.below(10));
    try expect(P.fromLevel(31).? == P.critical);
    try expect(P.fromLevel(32) == null);
}

fn testThreadBetweenAnchors() !void {
    thread_ran = false;
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "tmid", .priority = ove.Priority.normal.above(1) }, threadEntry, .{});
    defer t.deinit();
    t.setPriority(ove.Priority.high.below(2));
    ove.thread.sleepMs(50);
    try expect(thread_ran);
}

fn testThreadGetStateRunning() !void {
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "stat", .priority = .normal }, threadEntry, .{});
    defer t.deinit();
    const state = t.getState();
    // A freshly-spawned, un-suspended thread must be in one of the active
    // states (the entry may already have returned -> terminated).  The
    // typed `State` enum makes this check exhaustive — it must never be
    // `.suspended` (we never suspended it) or `.unknown`.
    try expect(switch (state) {
        .running, .ready, .blocked, .terminated => true,
        .suspended, .unknown => false,
    });
}

var terminated_flag: bool = false;

fn terminatingThread() void {
    terminated_flag = true;
}

fn testThreadGetStateTerminated() !void {
    terminated_flag = false;
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "term", .priority = .normal }, terminatingThread, .{});
    ove.thread.sleepMs(100);
    try expect(terminated_flag);
    t.deinit();
}

fn testThreadList() !void {
    // Enumeration may be unsupported on some backends; a clean error is
    // acceptable. Every reported entry still carries the ABI-pinned typed
    // State enum and exposes optional metrics through validity-aware methods.
    var buf: [16]ove.thread.ThreadInfo = undefined;
    const list = ove.thread.threadList(&buf) catch return;
    for (list) |info| {
        switch (info.state) {
            .running, .ready, .blocked, .suspended, .terminated, .unknown => {},
        }
        try expect((info.stackUsed() != null) ==
            (info.valid_fields & ove.ffi.OVE_THREAD_INFO_VALID_STACK_USED != 0));
        try expect((info.runningUs() != null) ==
            (info.valid_fields & ove.ffi.OVE_THREAD_INFO_VALID_RUNNING_TIME != 0));
    }
}

fn threadListWorker(stop: ove.StopToken) void {
    while (!stop.isStopped()) ove.thread.sleepMs(1);
}

fn testThreadListUsesFullCallerCapacity() !void {
    var threads: [20]?ove.Thread(4096) = .{null} ** 20;
    defer {
        for (&threads) |*slot| {
            if (slot.*) |*thread| thread.deinit();
        }
    }

    for (&threads) |*slot| {
        slot.* = try ove.Thread(4096).spawn(
            test_allocator,
            .{ .name = "wide", .priority = .normal },
            threadListWorker,
            .{},
        );
    }
    ove.thread.sleepMs(20);

    var too_small: [1]ove.thread.ThreadInfo = undefined;
    try expectErrorIs(ove.thread.threadList(&too_small), ove.Error.QueueFull);

    var buf: [24]ove.thread.ThreadInfo = undefined;
    const list = try ove.thread.threadList(&buf);
    try expect(list.len >= 20);
    var named: usize = 0;
    for (list) |*info| {
        if (std.mem.eql(u8, info.name(), "wide")) {
            named += 1;
            try expect(info.prio().? == .normal);
        }
    }
    try expect(named >= 20);
}

fn testThreadStackUsage() !void {
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "stk", .priority = .normal }, threadEntry, .{});
    ove.thread.sleepMs(50);
    const headroom = t.getStackHeadroom() catch |e| switch (e) {
        error.NotSupported => null,
        else => return e,
    };
    if (headroom) |bytes| try expect(t.getStackUsage() == bytes);
    t.deinit();
}

var suspended_flag: bool = false;

fn suspendableThread() void {
    ove.thread.sleepMs(500);
    suspended_flag = true;
}

fn testThreadSuspendResume() !void {
    suspended_flag = false;
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "susp", .priority = .normal }, suspendableThread, .{});
    ove.thread.sleepMs(50);
    try t.suspendThread();
    ove.thread.sleepMs(100);
    try expect(!suspended_flag);
    try t.resumeThread();
    ove.thread.sleepMs(600);
    try expect(suspended_flag);
    t.deinit();
}

fn testThreadRuntimeStats() !void {
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "rts", .priority = .normal }, threadEntry, .{});
    ove.thread.sleepMs(50);
    // May return error.NotSupported on some backends
    _ = t.getRuntimeStats() catch {};
    t.deinit();
}

fn testThreadRaiiDrop() !void {
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "raii", .priority = .normal }, threadEntry, .{});
    ove.thread.sleepMs(50);
    t.deinit();
}

// ---------------------------------------------------------------------------
// ThreadStop tests — cooperative cancellation (Phase 4 / Iteration 5)
// ---------------------------------------------------------------------------

var stop_observed_false: std.atomic.Value(u32) = std.atomic.Value(u32).init(0);
var stop_observed_true: std.atomic.Value(u32) = std.atomic.Value(u32).init(0);
var stop_exited: std.atomic.Value(u32) = std.atomic.Value(u32).init(0);

fn resetStopFlags() void {
    stop_observed_false.store(0, .release);
    stop_observed_true.store(0, .release);
    stop_exited.store(0, .release);
}

fn waitForFlag(flag: *std.atomic.Value(u32), expected: u32, timeout_ms: u32) bool {
    var i: u32 = 0;
    while (i < timeout_ms) : (i += 1) {
        if (flag.load(.acquire) == expected) return true;
        ove.thread.sleepMs(1);
    }
    return flag.load(.acquire) == expected;
}

fn cooperativeWorker(stop: ove.StopToken) void {
    if (!stop.isStopped()) stop_observed_false.store(1, .release);
    while (!stop.isStopped()) {
        ove.thread.sleepMs(2);
    }
    stop_observed_true.store(1, .release);
    stop_exited.store(1, .release);
}

fn testThreadStopCooperativeDeinit() !void {
    resetStopFlags();
    {
        var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "coop", .priority = .normal }, cooperativeWorker, .{});
        try std.testing.expect(waitForFlag(&stop_observed_false, 1, 1000));
        // deinit calls requestStop, then destroy.  Cooperative worker exits cleanly.
        t.deinit();
    }
    try std.testing.expectEqual(@as(u32, 1), stop_observed_true.load(.acquire));
    try std.testing.expectEqual(@as(u32, 1), stop_exited.load(.acquire));
}

fn testThreadStopExplicitRequest() !void {
    resetStopFlags();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "coop", .priority = .normal }, cooperativeWorker, .{});
    try std.testing.expect(waitForFlag(&stop_observed_false, 1, 1000));
    try std.testing.expect(!t.shouldStop());
    t.requestStop();
    try std.testing.expect(t.shouldStop());
    t.deinit();
    try std.testing.expectEqual(@as(u32, 1), stop_exited.load(.acquire));
}

fn helperChecksToken(tok: ove.StopToken) bool {
    return tok.stopPossible() and tok.isStopped();
}

fn testThreadStopTokenShareable() !void {
    resetStopFlags();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "coop", .priority = .normal }, cooperativeWorker, .{});
    const tok = t.stopToken();
    try std.testing.expect(tok.stopPossible());
    try std.testing.expect(!helperChecksToken(tok));
    t.requestStop();
    try std.testing.expect(helperChecksToken(tok));
    t.deinit();
}

var token_handle: std.atomic.Value(usize) = std.atomic.Value(usize).init(0);

fn tokenHandleWorker(stop: ove.StopToken) void {
    token_handle.store(@intFromPtr(stop.rawHandle()), .release);
    while (!stop.isStopped()) {
        ove.thread.sleepMs(2);
    }
}

fn waitNonZero(flag: *std.atomic.Value(usize), timeout_ms: u32) usize {
    var i: u32 = 0;
    while (i < timeout_ms) : (i += 1) {
        const v = flag.load(.acquire);
        if (v != 0) return v;
        ove.thread.sleepMs(1);
    }
    return flag.load(.acquire);
}

// The token a cooperative entry receives names the spawned thread itself:
// the same handle the Thread holds, whether or not it outranks its creator.
fn testThreadStopTokenIsSpawnedHandle() !void {
    inline for (.{ ove.Priority.normal, ove.Priority.high }) |prio| {
        token_handle.store(0, .release);
        var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "tokh", .priority = prio }, tokenHandleWorker, .{});
        const seen = waitNonZero(&token_handle, 1000);
        try std.testing.expectEqual(@intFromPtr(t.handle), seen);
        t.deinit();
    }
}

fn testThreadStopEmptyToken() !void {
    const tok = ove.StopToken.empty();
    try std.testing.expect(!tok.stopPossible());
    try std.testing.expect(!tok.isStopped());
}

fn legacyOneshotEntry() void {
    stop_exited.store(1, .release);
}

fn testThreadStopLegacyEntryUnaffected() !void {
    resetStopFlags();
    {
        var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "legacy", .priority = .normal }, legacyOneshotEntry, .{});
        try std.testing.expect(waitForFlag(&stop_exited, 1, 500));
        t.deinit();
    }
}

// ---------------------------------------------------------------------------
// EventGroup tests (11)
// ---------------------------------------------------------------------------

const BIT_0: u32 = 0x01;
const BIT_1: u32 = 0x02;

fn testEventGroupCreateDestroy() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    eg.deinit();
}

fn testEventGroupDeinitIdempotent() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    eg.deinit();
    try expect(eg.handle == null);
    try expect(eg.storage == null);
    eg.deinit();
}

fn testEventGroupSetBits() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    _ = eg.setBits(BIT_0 | BIT_1);
    const bits = eg.getBits();
    try expect(bits & (BIT_0 | BIT_1) == (BIT_0 | BIT_1));
}

fn testEventGroupClearBits() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    _ = eg.setBits(BIT_0 | BIT_1);
    _ = eg.clearBits(BIT_1);
    const bits = eg.getBits();
    try expect(bits & BIT_0 != 0);
    try expect(bits & BIT_1 == 0);
}

fn testEventGroupGetBits() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    try expectEqual(u32, 0, eg.getBits());
}

fn testEventGroupWaitAll() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    _ = eg.setBits(BIT_0 | BIT_1);
    const result = try eg.waitBitsFor(BIT_0 | BIT_1, ove.eventgroup.WAIT_ALL, .millis(100));
    try expect(result & (BIT_0 | BIT_1) == (BIT_0 | BIT_1));
}

fn testEventGroupWaitAny() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    _ = eg.setBits(BIT_0);
    const result = try eg.waitBitsFor(BIT_0 | BIT_1, 0, .millis(100));
    try expect(result & BIT_0 != 0);
}

fn testEventGroupWaitTimeout() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    try expectErrorIs(eg.waitBitsFor(BIT_0, 0, .millis(10)), ove.Error.Timeout);
}

fn testEventGroupClearOnExit() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    _ = eg.setBits(BIT_0 | BIT_1);
    _ = try eg.waitBitsFor(BIT_0, ove.eventgroup.CLEAR_ON_EXIT, .millis(100));
    const bits = eg.getBits();
    try expect(bits & BIT_0 == 0);
}

fn testEventGroupSetBitsFromIsr() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    defer eg.deinit();
    _ = eg.setBitsFromIsr(BIT_0);
    const bits = eg.getBits();
    try expect(bits & BIT_0 != 0);
}

var eg_for_thread: ove.EventGroup = undefined;

fn egSetterThread() void {
    ove.thread.sleepMs(50);
    _ = eg_for_thread.setBits(BIT_0);
}

fn testEventGroupCrossThread() !void {
    eg_for_thread = try ove.EventGroup.create(test_allocator);
    defer eg_for_thread.deinit();
    var t = try ove.Thread(4096).spawn(test_allocator, .{ .name = "egst", .priority = .normal }, egSetterThread, .{});
    const result = try eg_for_thread.waitBitsFor(BIT_0, 0, .millis(500));
    try expect(result & BIT_0 != 0);
    t.deinit();
}

fn testEventGroupRaiiDrop() !void {
    var eg = try ove.EventGroup.create(test_allocator);
    eg.deinit();
}

// ---------------------------------------------------------------------------
// Time tests (6)
// ---------------------------------------------------------------------------

fn testTimeFiniteBounds() !void {
    const max = ove.wait_forever;
    const last: ove.Instant = .{ .ns = max - 1 };
    const start: ove.Instant = .{ .ns = 0 };
    for ([_]ove.Duration{ .nanos(max), .micros(max), .millis(max), .secs(max), ove.Instant.forever.sub(start) }) |d| {
        try expectEqual(u64, last.ns, d.ns);
    }
    try expectEqual(u64, last.ns, last.addDuration(.nanos(1)).ns);
    try expectEqual(u64, last.ns, start.addDuration(.{ .ns = max }).ns);
    try expectEqual(u64, max, ove.Instant.forever.addDuration(.secs(1)).ns);
    try expectEqual(u64, 0, start.sub(last).ns);
}

fn testTimeExpiredProbes() !void {
    const expired = try ove.Instant.now();
    var rm = try ove.RecursiveMutex.create(test_allocator);
    defer rm.deinit();
    const guard = try rm.acquireUntil(expired);
    defer guard.release();
    var sem = try ove.Semaphore.create(test_allocator, 1, 1);
    defer sem.deinit();
    try sem.timedWaitUntil(expired);
    var event = try ove.Event.create(test_allocator);
    defer event.deinit();
    event.signal();
    try event.timedWaitUntil(expired);
    var queue = try Q5.create(test_allocator);
    defer queue.deinit();
    const value: i32 = 42;
    try queue.sendUntil(&value, expired);
    try expectEqual(i32, value, try queue.recvUntil(expired));
    var stream = try ove.Stream(16).create(test_allocator, 1);
    defer stream.deinit();
    var buf: [1]u8 = undefined;
    try expectEqual(usize, 1, try stream.sendUntil("z", expired));
    try expectEqual(usize, 1, try stream.recvUntil(&buf, expired));
    try expectEqual(u8, 'z', buf[0]);
}

fn testTimeGetUsReturnsOk() !void {
    const us = try ove.time.getUs();
    _ = us;
}

fn testTimeGetUsMonotonic() !void {
    const a = try ove.time.getUs();
    const b = try ove.time.getUs();
    try expect(b >= a);
}

fn testTimeDelayMs() !void {
    const before = try ove.time.getUs();
    ove.time.delayMs(50);
    const after = try ove.time.getUs();
    try expect(after - before >= 40_000);
}

fn testTimeDelayUs() !void {
    const before = try ove.time.getUs();
    ove.time.delayUs(10_000);
    const after = try ove.time.getUs();
    try expect(after - before >= 5_000);
}

// ---------------------------------------------------------------------------
// Console tests (3)
// ---------------------------------------------------------------------------

fn testConsolePutchar() !void {
    ove.console.putchar('Z');
    ove.console.putchar('\n');
}

fn testConsoleWrite() !void {
    ove.console.write("[I] Zig console test\n");
}

fn testConsoleTryGetchar() !void {
    _ = ove.console.tryGetchar();
}

// ---------------------------------------------------------------------------
// Board tests (2)
// ---------------------------------------------------------------------------

fn testBoardInit() !void {
    try ove.board.init();
}

fn testBoardInitIdempotent() !void {
    try ove.board.init();
    try ove.board.init();
}

// ---------------------------------------------------------------------------
// BSP tests (6)
// ---------------------------------------------------------------------------

fn testBspLedSetNoPanic() !void {
    ove.led.set(0, true);
    ove.led.set(0, false);
    ove.led.set(1, true);
}

fn testBspLedToggleNoPanic() !void {
    ove.led.toggle(0);
    ove.led.toggle(1);
}

fn testBspLedSetOutOfRange() !void {
    ove.led.set(100, true);
}

fn testBspBoardInit() !void {
    try ove.board.init();
}

fn testBspGpioSetGet() !void {
    try ove.gpio.set(0, 0, true);
    const val = try ove.gpio.get(0, 0);
    _ = val;
}

fn gpioIrqCallback(_: u32, _: u32) void {}

fn testBspGpioIrq() !void {
    try ove.gpio.irqRegister(0, 0, 0x01, gpioIrqCallback);
    try ove.gpio.irqEnable(0, 0);
    try ove.gpio.irqDisable(0, 0);
    try ove.gpio.irqUnregister(0, 0);
}

// ---------------------------------------------------------------------------
// GPIO tests (4)
// ---------------------------------------------------------------------------

fn testGpioSetGet() !void {
    try ove.gpio.set(0, 0, true);
    _ = try ove.gpio.get(0, 0);
}

fn testGpioIrq() !void {
    try ove.gpio.irqRegister(0, 0, 0x01, gpioIrqCallback);
    try ove.gpio.irqEnable(0, 0);
    try ove.gpio.irqDisable(0, 0);
    try ove.gpio.irqUnregister(0, 0);
}

fn testGpioIrqSingleOwner() !void {
    try ove.gpio.irqRegister(0, 0, 0x01, gpioIrqCallback);
    try expectErrorIs(ove.gpio.irqRegister(0, 0, 0x02, gpioIrqCallback), error.AlreadyExists);
    try ove.gpio.irqUnregister(0, 0);
    try ove.gpio.irqRegister(0, 0, 0x02, gpioIrqCallback);
    try ove.gpio.irqUnregister(0, 0);
    try expectError(ove.gpio.irqUnregister(0, 0));
}

fn testGpioInvalidPort() !void {
    try expectError(ove.gpio.set(9999, 9999, true));
}

// ---------------------------------------------------------------------------
// LED tests (3)
// ---------------------------------------------------------------------------

fn testLedSetNoPanic() !void {
    ove.led.set(0, true);
    ove.led.set(0, false);
    ove.led.set(1, true);
    ove.led.set(1, false);
}

fn testLedToggleNoPanic() !void {
    ove.led.toggle(0);
    ove.led.toggle(1);
    ove.led.toggle(2);
}

fn testLedSetOutOfRange() !void {
    ove.led.set(100, true);
}

// ---------------------------------------------------------------------------
// NVS tests (7)
// ---------------------------------------------------------------------------

fn testNvsInit() !void {
    try ove.nvs.init();
}

fn testNvsWriteReadRoundtrip() !void {
    try ove.nvs.init();
    try ove.nvs.write("key1", "hello");
    var buf: [32]u8 = undefined;
    const len = try ove.nvs.read("key1", &buf);
    try expectEqual(usize, 5, len);
    try expect(std.mem.eql(u8, buf[0..5], "hello"));
}

fn testNvsReadNonexistentKey() !void {
    try ove.nvs.init();
    var buf: [32]u8 = undefined;
    try expectError(ove.nvs.read("nonexistent_key_xyz", &buf));
}

fn testNvsOverwrite() !void {
    try ove.nvs.init();
    try ove.nvs.write("owkey", "first");
    try ove.nvs.write("owkey", "second");
    var buf: [32]u8 = undefined;
    const len = try ove.nvs.read("owkey", &buf);
    try expectEqual(usize, 6, len);
    try expect(std.mem.eql(u8, buf[0..6], "second"));
}

fn testNvsErase() !void {
    try ove.nvs.init();
    try ove.nvs.write("erkey", "data");
    try ove.nvs.erase("erkey");
    var buf: [32]u8 = undefined;
    try expectError(ove.nvs.read("erkey", &buf));
}

fn testNvsEraseNonexistent() !void {
    try ove.nvs.init();
    // Erasing a key that is not stored has no effect.
    try ove.nvs.erase("never_existed_xyz");
}

fn testNvsBinaryData() !void {
    try ove.nvs.init();
    const data = [_]u8{ 0xFF, 0x00, 0xAB, 0x42 };
    try ove.nvs.write("binkey", &data);
    var buf: [32]u8 = undefined;
    const len = try ove.nvs.read("binkey", &buf);
    try expectEqual(usize, 4, len);
    try expect(std.mem.eql(u8, buf[0..4], &data));
}

// ---------------------------------------------------------------------------
// Watchdog tests (5)
// ---------------------------------------------------------------------------

fn testWatchdogLifecycle() !void {
    const id: ove.WatchdogId = .wdt0;
    const wd = try ove.Watchdog.take(id, 5000);
    try wd.start();
    for (0..10) |_| try wd.feed();
    try wd.stop();
    try wd.deinit();
}

fn testWatchdogInvalidTimeout() !void {
    try expectErrorIs(ove.Watchdog.take(.wdt0, 0), error.InvalidParam);
    const wd = try ove.Watchdog.take(.wdt0, 5000);
    try wd.deinit();
}

fn testWatchdogNativeOwner() !void {
    const c = ove.ffi;
    var native: c.ove_watchdog_t = null;
    try ove.err.fromCode(c.ove_watchdog_take(&native, c.OVE_WATCHDOG_0, 5000));
    try expectErrorIs(ove.Watchdog.take(.wdt0, 5000), error.Busy);
    c.ove_watchdog_release(native);
    const wd = try ove.Watchdog.take(.wdt0, 5000);
    try wd.deinit();
}

fn testWatchdogZigOwner() !void {
    const c = ove.ffi;
    const wd = try ove.Watchdog.take(.wdt0, 5000);
    try expectErrorIs(ove.Watchdog.take(.wdt0, 0), error.InvalidParam);
    try expectErrorIs(ove.Watchdog.take(.wdt0, 5000), error.Busy);
    var native: c.ove_watchdog_t = null;
    try expectErrorIs(ove.err.fromCode(c.ove_watchdog_take(&native, c.OVE_WATCHDOG_0, 5000)), error.Busy);
    try wd.deinit();
    try ove.err.fromCode(c.ove_watchdog_take(&native, c.OVE_WATCHDOG_0, 5000));
    c.ove_watchdog_release(native);
}

fn testWatchdogStaleCopy() !void {
    const wd = try ove.Watchdog.take(.wdt0, 5000);
    const alias = wd;
    try wd.deinit();
    try expectErrorIs(alias.deinit(), error.BadHandle);
    const next = try ove.Watchdog.take(.wdt0, 5000);
    try expectErrorIs(alias.start(), error.BadHandle);
    try next.start();
    try expectErrorIs(alias.feed(), error.BadHandle);
    try expectErrorIs(alias.stop(), error.BadHandle);
    try expectErrorIs(alias.deinit(), error.BadHandle);
    try expectErrorIs(ove.Watchdog.take(.wdt0, 5000), error.Busy);
    try next.feed();
    try next.stop();
    try next.deinit();
}

// ---------------------------------------------------------------------------
// Audio tests (4)
// ---------------------------------------------------------------------------

fn copiedAudioGraph(name: []const u8) !void {
    const Processor = struct {
        calls: usize = 0,

        pub fn process(self: *@This(), _: ove.audio.AudioBuf, _: ove.audio.AudioBuf) void {
            self.calls += 1;
        }
    };
    var processor = Processor{};
    var original: ove.audio.Graph = undefined;
    try original.init(256);
    defer original.deinit();
    var copy = original;
    if (std.mem.eql(u8, name, "copy-build")) {
        try copy.build();
    } else if (std.mem.eql(u8, name, "copy-add-processor")) {
        _ = try copy.addProcessor(Processor, &processor, "inert");
    } else return error.UnknownCase;
}

fn testAudioGraphInitDeinit() !void {
    var g: ove.audio.Graph = undefined;
    try g.init(256);
    defer g.deinit();
    // Graph created with valid frames_per_period and torn down without error
}

fn testAudioGraphInitZeroFrames() !void {
    var g: ove.audio.Graph = undefined;
    const result = g.init(0);
    if (result) |_| {
        return error.AssertionFailed; // should have errored
    } else |_| {
        return; // expected error for zero frames
    }
}

fn testAudioGraphConnectInvalid() !void {
    var g: ove.audio.Graph = undefined;
    try g.init(256);
    defer g.deinit();
    // Connect with no nodes added — indices 0,0 are invalid
    try expectError(g.connect(0, 0));
}

fn testAudioGraphBuildEmpty() !void {
    var g: ove.audio.Graph = undefined;
    try g.init(256);
    defer g.deinit();
    // Build with no nodes succeeds (empty graph is valid)
    try g.build();
}

fn testAudioGraphStartNotReady() !void {
    var g: ove.audio.Graph = undefined;
    try g.init(256);
    defer g.deinit();
    // Graph is IDLE (not built/READY), start should fail
    try expectError(g.start());
}

fn testAudioGraphStopNotRunning() !void {
    var g: ove.audio.Graph = undefined;
    try g.init(256);
    defer g.deinit();
    // Graph is IDLE (not running), stop should fail
    try expectError(g.stop());
}

fn testAudioGraphBuildThenStart() !void {
    var g: ove.audio.Graph = undefined;
    try g.init(256);
    defer g.deinit();
    // Full lifecycle on empty graph: build, start, stop
    try g.build();
    try g.start();
    try g.stop();
}

// ---------------------------------------------------------------------------
// Inference tests (3)
// ---------------------------------------------------------------------------

fn testInferCreateNull() !void {
    const rc = ove.ffi.ove_model_create(null, null);
    try expect(rc != 0); // should fail (stub returns NOT_SUPPORTED)
}

fn testInferInvokeNull() !void {
    const rc = ove.ffi.ove_model_invoke(null);
    try expect(rc != 0);
}

fn testInferLastInferenceNull() !void {
    const us = ove.ffi.ove_model_last_inference_us(null);
    try expect(us == 0);
    try expect(ove.ffi.ove_model_arena_used(null) == 0);
    var closed = std.mem.zeroes(ove.Model);
    try expect((&closed).arenaUsed() == 0);
}

// ---------------------------------------------------------------------------
// Shell tests (5)
// ---------------------------------------------------------------------------

var shell_ping_count: u32 = 0;

fn shellPingHandler(_: c_int, _: [*c]const [*c]const u8) void {
    shell_ping_count += 1;
}

fn testShellInit() !void {
    try ove.shell.init();
}

fn testShellRegisterAndDispatch() !void {
    shell_ping_count = 0;
    try ove.shell.init();
    try ove.shell.registerCmd("ping", "ping help", shellPingHandler);
    for ("ping\n") |ch| {
        ove.shell.processChar(ch);
    }
    try expect(shell_ping_count >= 1);
}

var shell_arg_count: u32 = 0;

fn shellEchoHandler(argc: c_int, _: [*c]const [*c]const u8) void {
    shell_arg_count = @intCast(argc);
}

fn testShellArgsPassedToHandler() !void {
    shell_arg_count = 0;
    try ove.shell.init();
    try ove.shell.registerCmd("echo", "echo help", shellEchoHandler);
    for ("echo hello world\n") |ch| {
        ove.shell.processChar(ch);
    }
    try expectEqual(u32, 3, shell_arg_count);
}

fn testShellUnknownCommandNoCrash() !void {
    try ove.shell.init();
    for ("nonexistent_cmd_xyz\n") |ch| {
        ove.shell.processChar(ch);
    }
}

var shell_aaa_count: u32 = 0;
var shell_bbb_count: u32 = 0;

fn shellAaaHandler(_: c_int, _: [*c]const [*c]const u8) void {
    shell_aaa_count += 1;
}

fn shellBbbHandler(_: c_int, _: [*c]const [*c]const u8) void {
    shell_bbb_count += 1;
}

fn testShellMultipleCommands() !void {
    shell_aaa_count = 0;
    shell_bbb_count = 0;
    try ove.shell.init();
    try ove.shell.registerCmd("aaa", "a help", shellAaaHandler);
    try ove.shell.registerCmd("bbb", "b help", shellBbbHandler);
    for ("aaa\n") |ch| ove.shell.processChar(ch);
    for ("bbb\n") |ch| ove.shell.processChar(ch);
    for ("aaa\n") |ch| ove.shell.processChar(ch);
    try expectEqual(u32, 2, shell_aaa_count);
    try expectEqual(u32, 1, shell_bbb_count);
}

// ---------------------------------------------------------------------------
// FS tests (8)
// ---------------------------------------------------------------------------

fn doFsMount() void {
    // The portable form: the board's volume (a no-op init on the POSIX backend)
    ove.fs.mount(null, null) catch {};
}

fn testFsMount() !void {
    doFsMount();
}

fn testFsFileWriteReadRoundtrip() !void {
    doFsMount();
    {
        var f = try ove.fs.File.open("/tmp/ove_zig_rw.txt", ove.fs.O_WRITE | ove.fs.O_CREATE);
        defer f.close();
        const written = try f.write("hello ove");
        try expectEqual(usize, 9, written);
    }
    {
        var f = try ove.fs.File.open("/tmp/ove_zig_rw.txt", ove.fs.O_READ);
        defer f.close();
        var buf: [64]u8 = undefined;
        const n = try f.read(&buf);
        try expectEqual(usize, 9, n);
        try expect(std.mem.eql(u8, buf[0..9], "hello ove"));
    }
    ove.fs.unlink("/tmp/ove_zig_rw.txt") catch {};
}

fn testFsFileRaiiClose() !void {
    doFsMount();
    {
        var f = try ove.fs.File.open("/tmp/ove_zig_raii.txt", ove.fs.O_WRITE | ove.fs.O_CREATE);
        _ = try f.write("raii");
        f.close();
    }
    var f = try ove.fs.File.open("/tmp/ove_zig_raii.txt", ove.fs.O_READ);
    defer f.close();
    var buf: [16]u8 = undefined;
    const n = try f.read(&buf);
    try expectEqual(usize, 4, n);
    ove.fs.unlink("/tmp/ove_zig_raii.txt") catch {};
}

fn testFsOpenNonexistentFails() !void {
    try expectError(ove.fs.File.open("/tmp/no_such_file_zig_xyz.txt", ove.fs.O_READ));
}

fn testFsDirOpenRead() !void {
    doFsMount();
    {
        var f = try ove.fs.File.open("/tmp/ove_zig_dir_read.txt", ove.fs.O_WRITE | ove.fs.O_CREATE);
        _ = try f.write("x");
        f.close();
    }
    var dir = try ove.fs.Dir.open("/tmp");
    defer dir.close();
    var found = false;
    while (try dir.readEntry()) |entry| {
        const name_slice = std.mem.sliceTo(&entry.name, 0);
        if (std.mem.eql(u8, name_slice, "ove_zig_dir_read.txt")) {
            found = true;
            break;
        }
    }
    try expect(found);
    ove.fs.unlink("/tmp/ove_zig_dir_read.txt") catch {};
}

fn testFsDirEndReturnsNull() !void {
    doFsMount();
    {
        var f = try ove.fs.File.open("/tmp/ove_zig_end_test.txt", ove.fs.O_WRITE | ove.fs.O_CREATE);
        _ = try f.write("x");
        f.close();
    }
    var dir = try ove.fs.Dir.open("/tmp");
    defer dir.close();
    // Find our file (proves readEntry works), then drain
    var found = false;
    while (try dir.readEntry()) |entry| {
        const name_slice = std.mem.sliceTo(&entry.name, 0);
        if (std.mem.eql(u8, name_slice, "ove_zig_end_test.txt")) found = true;
    }
    try expect(found);
    // Past end
    const past = try dir.readEntry();
    try expect(past == null);
    ove.fs.unlink("/tmp/ove_zig_end_test.txt") catch {};
}

fn testFsDirEntryName() !void {
    doFsMount();
    {
        var f = try ove.fs.File.open("/tmp/ove_zig_entry.wav", ove.fs.O_WRITE | ove.fs.O_CREATE);
        _ = try f.write("x");
        f.close();
    }
    var dir = try ove.fs.Dir.open("/tmp");
    defer dir.close();
    var found = false;
    while (try dir.readEntry()) |entry| {
        const name_slice = std.mem.sliceTo(&entry.name, 0);
        if (std.mem.eql(u8, name_slice, "ove_zig_entry.wav")) {
            found = true;
            break;
        }
    }
    try expect(found);
    ove.fs.unlink("/tmp/ove_zig_entry.wav") catch {};
}

fn testFsDirOpenNonexistentFails() !void {
    try expectError(ove.fs.Dir.open("/tmp/no_such_dir_zig_xyz"));
}

// ---------------------------------------------------------------------------
// Stream tests (10)
// ---------------------------------------------------------------------------

fn testStreamCreateDestroy() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    s.deinit();
}

fn testStreamDeinitIdempotent() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    s.deinit();
    try expect(s.handle == null);
    try expect(s.backing == null);
    s.deinit();
}

fn testStreamSendReceive() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    defer s.deinit();
    const data = [_]u8{ 0xDE, 0xAD, 0xBE, 0xEF };
    const sent = try s.sendFor(&data, .millis(1000));
    try expectEqual(usize, 4, sent);
    var buf: [256]u8 = undefined;
    const received = try s.recvFor(&buf, .millis(1000));
    try expectEqual(usize, 4, received);
    try expect(std.mem.eql(u8, buf[0..4], &data));
}

fn testStreamIo() !void {
    var s = try ove.Stream(32).create(test_allocator, 1);
    defer s.deinit();
    var out: [8]u8 = undefined;
    var writer = s.writer(&out);
    try writer.interface.print("n={d}", .{42});
    try expect(s.bytesAvailable() == 0);
    try writer.interface.flush();
    try expect(s.bytesAvailable() == 4);
    var immediate = s.writer(&.{});
    try immediate.interface.writeAll("!");
    try expect(s.bytesAvailable() == 5);
    var in: [2]u8 = undefined;
    var reader = s.reader(&in);
    try expect(std.mem.eql(u8, try reader.interface.take(2), "n="));
    try reader.interface.discardAll(1);
    try expect(std.mem.eql(u8, try reader.interface.take(2), "2!"));
}

fn testStreamBytesAvailable() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    defer s.deinit();
    try expect(s.bytesAvailable() == 0);
    _ = try s.sendFor("abc", .millis(1000));
    try expect(s.bytesAvailable() >= 3);
}

fn testStreamSpaceAvailable() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    defer s.deinit();
    try expect(s.spaceAvailable() == 256);
    _ = try s.sendFor("abcdef", .millis(1000));
    try expect(s.spaceAvailable() == 250);
    try expect(s.spaceAvailable() + s.bytesAvailable() == 256);
}

fn testStreamReset() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    defer s.deinit();
    _ = try s.sendFor("data", .millis(1000));
    try expect(s.bytesAvailable() > 0);
    try s.reset();
    try expect(s.bytesAvailable() == 0);
}

fn testStreamSendFromIsr() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    defer s.deinit();
    const sent = try s.sendFromIsr("isr");
    try expectEqual(usize, 3, sent);
}

fn testStreamReceiveFromIsr() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    defer s.deinit();
    _ = try s.sendFor("isr", .millis(1000));
    var buf: [16]u8 = undefined;
    const received = try s.receiveFromIsr(&buf);
    try expectEqual(usize, 3, received);
}

fn testStreamRaiiDrop() !void {
    var s = try ove.Stream(256).create(test_allocator, 1);
    s.deinit();
}

// ---------------------------------------------------------------------------
// Workqueue tests (11)
// ---------------------------------------------------------------------------

const WorkCount = std.atomic.Value(u32);
var wq_count = WorkCount.init(0);

fn expectOneCall(count: *const WorkCount) !void {
    for (0..1000) |_| {
        if (count.load(.acquire) != 0) break;
        ove.thread.sleepMs(1);
    }
    try expectEqual(u32, 1, count.load(.acquire));
}

fn workHandler() void {
    _ = wq_count.fetchAdd(1, .release);
}

fn testWorkqueueStorage() !void {
    const Wq = ove.Workqueue(4096);
    var queues: [2]Wq.Storage = undefined;
    var items: [2]ove.Work.Storage = undefined;
    var first = try Wq.init(&queues[0], "first", .normal);
    defer first.deinit() catch @panic("workqueue cleanup failed");
    var allocated = try first.createWork(test_allocator, workHandler);
    defer allocated.deinit() catch @panic("workqueue cleanup failed");
    try expectErrorIs(first.deinit(), error.Busy);
    for (0..2) |_| {
        var second = try Wq.init(&queues[1], "second", .normal);
        defer second.deinit() catch @panic("workqueue cleanup failed");
        var count = WorkCount.init(0);
        var a = try first.initWorkWithContext(&items[0], &count, wqSharedCtxHandler);
        defer a.deinit() catch @panic("workqueue cleanup failed");
        var b = try second.initWork(&items[1], workHandler);
        defer b.deinit() catch @panic("workqueue cleanup failed");
        try expectErrorIs(second.deinit(), error.Busy);
        wq_count.store(0, .release);
        try a.submit();
        try b.submit();
        try expectOneCall(&count);
        try expectOneCall(&wq_count);
    }
    var third = try Wq.create(test_allocator, "third", .normal);
    defer third.deinit() catch @panic("workqueue cleanup failed");
    var rebound = try third.initWork(&items[0], workHandler);
    defer rebound.deinit() catch @panic("workqueue cleanup failed");
    try expectErrorIs(third.deinit(), error.Busy);
}

fn testWorkqueueCreateDestroy() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "test\x00", .normal);
    try wq.deinit();
}

fn testWorkqueueDeinitIdempotent() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "wqdi\x00", .normal);
    try wq.deinit();
    try expectErrorIs(wq.createWork(test_allocator, workHandler), error.BadHandle);
    try expect(wq.handle == null);
    try expect(wq.backing == null);
    try wq.deinit();
}

fn testWorkCreateDestroy() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "owner", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    try work.deinit();
}

fn testWorkDeinitIdempotent() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "owner", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    try work.deinit();
    try expectErrorIs(work.submit(), error.BadHandle);
    try expectErrorIs(work.submitFromIsr(), error.BadHandle);
    try expectErrorIs(work.submitDelayedFor(.millis(1)), error.BadHandle);
    try expectErrorIs(work.cancel(), error.BadHandle);
    try expect(!work.isPending());
    try expect(work.box == null);
    try work.deinit();
}

fn testWorkSubmit() !void {
    wq_count.store(0, .release);
    var wq = try ove.Workqueue(4096).create(test_allocator, "sub\x00", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    defer work.deinit() catch @panic("workqueue cleanup failed");
    try work.submit();
    try expectOneCall(&wq_count);
}

// The interrupt-safe submit, called here from a thread: it queues the item
// like submit().  The C suite covers real interrupt context.
fn testWorkSubmitFromIsr() !void {
    wq_count.store(0, .release);
    var wq = try ove.Workqueue(4096).create(test_allocator, "isr\x00", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    defer work.deinit() catch @panic("workqueue cleanup failed");
    try work.submitFromIsr();
    try expectOneCall(&wq_count);
}

fn testWorkSubmitDelayed() !void {
    wq_count.store(0, .release);
    var wq = try ove.Workqueue(4096).create(test_allocator, "del\x00", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    defer work.deinit() catch @panic("workqueue cleanup failed");
    try work.submitDelayedFor(.millis(50));
    try expect(work.isPending());
    try expectOneCall(&wq_count);
}

fn testWorkIsPending() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "pnd\x00", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    defer work.deinit() catch @panic("workqueue cleanup failed");
    try expect(!work.isPending());
    try work.submitDelayedFor(.millis(200));
    try expect(work.isPending());
    try work.cancel();
    try expect(!work.isPending());
}

fn testWorkCancel() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "can\x00", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    defer work.deinit() catch @panic("workqueue cleanup failed");
    _ = work.cancel() catch {};
}

fn wqSharedCtxHandler(count: *WorkCount) void {
    _ = count.fetchAdd(1, .release);
}

fn testWorkContextPerItem() !void {
    var first = try ove.Workqueue(4096).create(test_allocator, "first", .normal);
    defer first.deinit() catch @panic("workqueue cleanup failed");
    var second = try ove.Workqueue(4096).create(test_allocator, "second", .normal);
    defer second.deinit() catch @panic("workqueue cleanup failed");
    var ctx1 = WorkCount.init(0);
    var ctx2 = WorkCount.init(0);
    var w1 = try first.createWorkWithContext(test_allocator, &ctx1, wqSharedCtxHandler);
    defer w1.deinit() catch @panic("workqueue cleanup failed");
    var w2 = try second.createWorkWithContext(test_allocator, &ctx2, wqSharedCtxHandler);
    defer w2.deinit() catch @panic("workqueue cleanup failed");
    try expectErrorIs(first.deinit(), error.Busy);
    try w1.submit();
    try expectOneCall(&ctx1);
    try w1.deinit();
    try first.deinit();
    try expectErrorIs(second.deinit(), error.Busy);
    try w2.submit();
    try expectOneCall(&ctx2);
}

fn testWorkqueueRaiiDrop() !void {
    var wq = try ove.Workqueue(4096).create(test_allocator, "raii", .normal);
    defer wq.deinit() catch @panic("workqueue cleanup failed");
    var work = try wq.createWork(test_allocator, workHandler);
    defer work.deinit() catch @panic("workqueue cleanup failed");
}

fn testI2cDisabled() !void {
    var slot: ove.I2c.Storage = .{};
    var empty = std.heap.FixedBufferAllocator.init(&.{});
    try expectErrorIs(ove.I2c.init(empty.allocator(), .{ .instance = 1 }), error.NotSupported);
    try expectErrorIs(ove.I2c.initIn(&slot, .{ .instance = 1 }), error.NotSupported);
}

fn testUartDisabled() !void {
    var slot: ove.Uart.Storage(8) = .{};
    var empty = std.heap.FixedBufferAllocator.init(&.{});
    const config: ove.Uart.Config = .{ .instance = .data, .baudrate = 115200 };
    try expectErrorIs(ove.Uart.init(empty.allocator(), 8, config), error.NotSupported);
    try expectErrorIs(ove.Uart.initIn(&slot, config), error.NotSupported);
}

fn testSpiDisabled() !void {
    var slot: ove.Spi.Storage = .{};
    var empty = std.heap.FixedBufferAllocator.init(&.{});
    const config: ove.Spi.Config = .{ .instance = 1, .clock_hz = 1_000_000 };
    try expectErrorIs(ove.Spi.init(empty.allocator(), config), error.NotSupported);
    try expectErrorIs(ove.Spi.initIn(&slot, config), error.NotSupported);
}

// ---------------------------------------------------------------------------
// Errors — property-randomized tests of error.zig mapping logic
// ---------------------------------------------------------------------------
//
// Fixed-seed property tests make randomized error-mapping cases reproducible.
//
// These run in the regular test pass and require no fuzz infra.

fn testErrorsKnownCodesRoundTrip() !void {
    // Check every known C error code against its typed Zig error.
    const known = [_]struct { c_int, ove.Error }{
        .{ ove.ffi.OVE_ERR_NOT_REGISTERED, error.NotRegistered },
        .{ ove.ffi.OVE_ERR_INVALID_PARAM, error.InvalidParam },
        .{ ove.ffi.OVE_ERR_NO_MEMORY, error.OutOfMemory },
        .{ ove.ffi.OVE_ERR_TIMEOUT, error.Timeout },
        .{ ove.ffi.OVE_ERR_NOT_SUPPORTED, error.NotSupported },
        .{ ove.ffi.OVE_ERR_QUEUE_FULL, error.QueueFull },
        .{ ove.ffi.OVE_ERR_ML_FAILED, error.MlFailed },
        .{ ove.ffi.OVE_ERR_NET_REFUSED, error.NetRefused },
        .{ ove.ffi.OVE_ERR_NET_UNREACHABLE, error.NetUnreachable },
        .{ ove.ffi.OVE_ERR_NET_ADDR_IN_USE, error.NetAddrInUse },
        .{ ove.ffi.OVE_ERR_NET_ADDR_NOT_AVAILABLE, error.NetAddrNotAvailable },
        .{ ove.ffi.OVE_ERR_NET_RESET, error.NetReset },
        .{ ove.ffi.OVE_ERR_NET_DNS_FAIL, error.NetDnsFail },
        .{ ove.ffi.OVE_ERR_NET_CLOSED, error.NetClosed },
        .{ ove.ffi.OVE_ERR_BUS_NACK, error.BusNack },
        .{ ove.ffi.OVE_ERR_BUS_BUSY, error.BusBusy },
        .{ ove.ffi.OVE_ERR_BUS_ERROR, error.BusError },
        .{ ove.ffi.OVE_ERR_QUEUE_EMPTY, error.QueueEmpty },
        .{ ove.ffi.OVE_ERR_WOULD_BLOCK, error.WouldBlock },
        .{ ove.ffi.OVE_ERR_EOF, error.Eof },
        .{ ove.ffi.OVE_ERR_INVAL, error.Inval },
        .{ ove.ffi.OVE_ERR_NOT_FOUND, error.NotFound },
        .{ ove.ffi.OVE_ERR_ALREADY_EXISTS, error.AlreadyExists },
        .{ ove.ffi.OVE_ERR_NO_SPACE, error.NoSpace },
        .{ ove.ffi.OVE_ERR_NOT_DIR, error.NotDir },
        .{ ove.ffi.OVE_ERR_IS_DIR, error.IsDir },
        .{ ove.ffi.OVE_ERR_NOT_EMPTY, error.NotEmpty },
        .{ ove.ffi.OVE_ERR_READ_ONLY, error.ReadOnly },
        .{ ove.ffi.OVE_ERR_IO, error.Io },
        .{ ove.ffi.OVE_ERR_BUSY, error.Busy },
        .{ ove.ffi.OVE_ERR_NAME_TOO_LONG, error.NameTooLong },
        .{ ove.ffi.OVE_ERR_BAD_HANDLE, error.BadHandle },
        .{ ove.ffi.OVE_ERR_PERMISSION, error.Permission },
        .{ ove.ffi.OVE_ERR_CROSS_DEVICE, error.CrossDevice },
    };
    inline for (known) |entry| {
        const code, const expected = entry;
        try expectErrorIs(ove.err.fromCode(code), expected);
    }
}

fn testErrorsZeroIsOk() !void {
    try ove.err.fromCode(0);
    try expect(try ove.err.fromCodeInt(0) == 0);
    try expect(try ove.err.fromCodeInt(42) == 42);
}

fn testErrorsUnknownCodeGracefulInRelease() !void {
    // Unknown-code policy (T6): an unrecognised negative code panics in
    // `Debug` (loud, localised drift detection) but degrades to
    // `Error.UnknownErrorCode` in release builds — never crashing a
    // shipped binary, mirroring the Rust/C++ `Error::Unknown` policy.
    //
    // `make test-zig` runs this suite in both `ReleaseSafe` (graceful)
    // and `Debug` (panicking).  We can only observe — and only safely
    // invoke — the graceful path when panics are not Debug-fatal, so the
    // Debug pass treats this as a no-op. Use a value well outside the
    // pinned error-code range so adding a new public error cannot alias it.
    if (builtin.mode == .Debug) return;
    try expectErrorIs(ove.err.fromCode(-999), error.UnknownErrorCode);
    try expectErrorIs(ove.err.fromCodeInt(-999), error.UnknownErrorCode);
}

fn testVersionStringSpellsNumbers() !void {
    var buf: [16]u8 = undefined;
    const spelled = try std.fmt.bufPrint(&buf, "{d}.{d}.{d}", .{ ove.version.major, ove.version.minor, ove.version.patch });
    try expect(std.mem.eql(u8, spelled, ove.version.string));
}

fn testVersionPackingOrders() !void {
    const v = ove.version;
    try expect(v.packed_version == v.number(v.major, v.minor, v.patch));
    try expect(v.number(0, 9, 9) < v.number(1, 0, 0));
    try expect(v.number(1, 2, 255) < v.number(1, 3, 0));
    try expect(v.semantic.order(.{ .major = 0, .minor = 1, .patch = 0 }) != .lt);
}

fn testErrorsFromCodeIntPositiveIsValue() !void {
    // fromCodeInt must pass non-negative codes through unchanged.  Random
    // sample over the non-negative i32 range to catch any future logic
    // bug that assumes a particular cap (e.g. u16/u8 truncation).
    var prng = std.Random.DefaultPrng.init(0xBADCAFE);
    const rand = prng.random();
    var i: usize = 0;
    while (i < 1024) : (i += 1) {
        const v: c_int = @intCast(rand.uintLessThan(u32, 0x7FFF_FFFF));
        try expect(try ove.err.fromCodeInt(v) == v);
    }
}

// The C side, tests/rust/abi_roundtrip.c, is in the stub library.
extern fn ove_test_abi_spi_cfg(cfg: *const ove.ffi.ove_spi_cfg) c_uint;
extern fn ove_test_abi_irq_key(key: ove.ffi.ove_irq_key_t) ove.ffi.ove_irq_key_t;

fn testAbiSpiCfgByPointer() !void {
    const cfg = ove.ffi.ove_spi_cfg{
        .instance = 5,
        .clock_hz = 12_345_678,
        .mode = ove.ffi.OVE_SPI_MODE_3,
        .bit_order = ove.ffi.OVE_SPI_LSB_FIRST,
        .word_size = 16,
    };
    try expectEqual(c_uint, 0x1f, ove_test_abi_spi_cfg(&cfg));
}

fn testAbiIrqKeyByValue() !void {
    const key: ove.ffi.ove_irq_key_t = 0x1122_3344_5566_7788;
    try expectEqual(ove.ffi.ove_irq_key_t, key, ove_test_abi_irq_key(key));
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

pub fn main(init: std.process.Init.Minimal) !void {
    if (builtin.mode == .Debug) {
        const args = init.args.vector;
        if (args.len == 2) return copiedAudioGraph(std.mem.span(args[1]));
    }
    test_allocator = counting_allocator.allocator();

    if (!ove.zero_heap) {
        runSuite("Allocator", &.{
            .{ .name = "c_allocator", .func = testCAllocator },
        });
    }

    runSuite("Mutex", &.{
        .{ .name = "create", .func = testMutexCreate },
        .{ .name = "lock_unlock", .func = testMutexLockUnlock },
        .{ .name = "contention_timeout", .func = testMutexContentionTimeout },
        .{ .name = "lock_zero_timeout", .func = testMutexLockZeroTimeout },
        .{ .name = "raii_drop", .func = testMutexRaiiDrop },
        .{ .name = "deinit_idempotent", .func = testMutexDeinitIdempotent },
        .{ .name = "guard_auto_unlock", .func = testMutexGuardAutoUnlock },
        .{ .name = "guard_timeout", .func = testMutexGuardTimeout },
        .{ .name = "error_mapping", .func = testMutexErrorMapping },
        .{ .name = "shared_counter", .func = testMutexSharedCounter },
    });

    runSuite("RecursiveMutex", &.{
        .{ .name = "create", .func = testRecursiveMutexCreate },
        .{ .name = "lock_twice", .func = testRecursiveMutexLockTwice },
        .{ .name = "matching_unlocks", .func = testRecursiveMutexMatchingUnlocks },
        .{ .name = "raii_drop", .func = testRecursiveMutexRaiiDrop },
        .{ .name = "deinit_idempotent", .func = testRecursiveMutexDeinitIdempotent },
        .{ .name = "guard_auto_unlock", .func = testRecursiveMutexGuardAutoUnlock },
        .{ .name = "guard_nested", .func = testRecursiveMutexGuardNested },
    });

    runSuite("Semaphore", &.{
        .{ .name = "create_binary", .func = testSemaphoreCreateBinary },
        .{ .name = "create_counting", .func = testSemaphoreCreateCounting },
        .{ .name = "take_initial_one", .func = testSemaphoreTakeInitialOne },
        .{ .name = "take_timeout", .func = testSemaphoreTakeTimeout },
        .{ .name = "give_then_take", .func = testSemaphoreGiveThenTake },
        .{ .name = "counting", .func = testSemaphoreCounting },
        .{ .name = "producer_consumer", .func = testSemaphoreProducerConsumer },
        .{ .name = "raii_drop", .func = testSemaphoreRaiiDrop },
        .{ .name = "deinit_idempotent", .func = testSemaphoreDeinitIdempotent },
    });

    runSuite("Event", &.{
        .{ .name = "create", .func = testEventCreate },
        .{ .name = "signal_then_wait", .func = testEventSignalThenWait },
        .{ .name = "wait_timeout", .func = testEventWaitTimeout },
        .{ .name = "cross_thread", .func = testEventCrossThread },
        .{ .name = "signal_from_isr", .func = testEventSignalFromIsr },
        .{ .name = "auto_reset", .func = testEventAutoReset },
        .{ .name = "raii_drop", .func = testEventRaiiDrop },
        .{ .name = "deinit_idempotent", .func = testEventDeinitIdempotent },
    });

    runSuite("CondVar", &.{
        .{ .name = "create", .func = testCondVarCreate },
        .{ .name = "signal_wakes_one", .func = testCondVarSignalWakesOne },
        .{ .name = "wait_timeout", .func = testCondVarWaitTimeout },
        .{ .name = "producer_consumer", .func = testCondVarProducerConsumer },
        .{ .name = "wait_forever", .func = testCondVarWaitForever },
        .{ .name = "raii_drop", .func = testCondVarRaiiDrop },
        .{ .name = "deinit_idempotent", .func = testCondVarDeinitIdempotent },
    });

    runSuite("Queue", &.{
        .{ .name = "storage", .func = testQueueStorage },
        .{ .name = "create_destroy", .func = testQueueCreateDestroy },
        .{ .name = "deinit_idempotent", .func = testQueueDeinitIdempotent },
        .{ .name = "send_receive_single", .func = testQueueSendReceiveSingle },
        .{ .name = "fifo_order", .func = testQueueFifoOrder },
        .{ .name = "send_full_times_out", .func = testQueueSendFullTimesOut },
        .{ .name = "receive_empty_times_out", .func = testQueueReceiveEmptyTimesOut },
        .{ .name = "send_from_isr", .func = testQueueSendFromIsr },
        .{ .name = "receive_from_isr", .func = testQueueReceiveFromIsr },
        .{ .name = "producer_consumer", .func = testQueueProducerConsumer },
        .{ .name = "struct_item", .func = testQueueStructItem },
        .{ .name = "send_wait_forever", .func = testQueueSendWaitForever },
        .{ .name = "raii_drop", .func = testQueueRaiiDrop },
        .{ .name = "type_safety", .func = testQueueTypeSafety },
        .{ .name = "len_and_capacity", .func = testQueueLenAndCapacity },
    });

    runSuite("Timer", &.{
        .{ .name = "storage", .func = testTimerStorage },
        .{ .name = "create_destroy_oneshot", .func = testTimerCreateDestroyOneshot },
        .{ .name = "create_destroy_periodic", .func = testTimerCreateDestroyPeriodic },
        .{ .name = "period", .func = testTimerPeriod },
        .{ .name = "close", .func = testTimerClose },
        .{ .name = "deinit_idempotent", .func = testTimerDeinitIdempotent },
        .{ .name = "oneshot_fires_once", .func = testTimerOneshotFiresOnce },
        .{ .name = "periodic_fires_multiple", .func = testTimerPeriodicFiresMultiple },
        .{ .name = "stop_prevents_callbacks", .func = testTimerStopPreventsCallbacks },
        .{ .name = "reset_restarts", .func = testTimerResetRestarts },
        .{ .name = "double_start", .func = testTimerDoubleStart },
        .{ .name = "raii_drop", .func = testTimerRaiiDrop },
        .{ .name = "context_callback", .func = testTimerContextCallback },
    });

    runSuite("Thread", &.{
        .{ .name = "context_callback", .func = testThreadContextCallback },
        .{ .name = "storage", .func = testThreadStorage },
        .{ .name = "create_destroy", .func = testThreadCreateDestroy },
        .{ .name = "deinit_idempotent", .func = testThreadDeinitIdempotent },
        .{ .name = "sleep_duration", .func = testThreadSleepDuration },
        .{ .name = "yield_no_crash", .func = testThreadYieldNoCrash },
        .{ .name = "get_self", .func = testThreadGetSelf },
        .{ .name = "set_priority", .func = testThreadSetPriority },
        .{ .name = "empty_set_priority", .func = testThreadEmptySetPriority },
        .{ .name = "priority_scale", .func = testPriorityScale },
        .{ .name = "between_anchors", .func = testThreadBetweenAnchors },
        .{ .name = "get_state_running", .func = testThreadGetStateRunning },
        .{ .name = "get_state_terminated", .func = testThreadGetStateTerminated },
        .{ .name = "thread_list", .func = testThreadList },
        .{ .name = "thread_list_full_capacity", .func = testThreadListUsesFullCallerCapacity },
        .{ .name = "stack_usage", .func = testThreadStackUsage },
        .{ .name = "suspend_resume", .func = testThreadSuspendResume },
        .{ .name = "runtime_stats", .func = testThreadRuntimeStats },
        .{ .name = "raii_drop", .func = testThreadRaiiDrop },
    });

    runSuite("ThreadStop", &.{
        .{ .name = "cooperative_deinit", .func = testThreadStopCooperativeDeinit },
        .{ .name = "explicit_request", .func = testThreadStopExplicitRequest },
        .{ .name = "token_shareable", .func = testThreadStopTokenShareable },
        .{ .name = "empty_token", .func = testThreadStopEmptyToken },
        .{ .name = "legacy_entry_unaffected", .func = testThreadStopLegacyEntryUnaffected },
        .{ .name = "token_is_spawned_handle", .func = testThreadStopTokenIsSpawnedHandle },
    });

    runSuite("EventGroup", &.{
        .{ .name = "create_destroy", .func = testEventGroupCreateDestroy },
        .{ .name = "deinit_idempotent", .func = testEventGroupDeinitIdempotent },
        .{ .name = "set_bits", .func = testEventGroupSetBits },
        .{ .name = "clear_bits", .func = testEventGroupClearBits },
        .{ .name = "get_bits", .func = testEventGroupGetBits },
        .{ .name = "wait_all", .func = testEventGroupWaitAll },
        .{ .name = "wait_any", .func = testEventGroupWaitAny },
        .{ .name = "wait_timeout", .func = testEventGroupWaitTimeout },
        .{ .name = "clear_on_exit", .func = testEventGroupClearOnExit },
        .{ .name = "set_bits_from_isr", .func = testEventGroupSetBitsFromIsr },
        .{ .name = "cross_thread", .func = testEventGroupCrossThread },
        .{ .name = "raii_drop", .func = testEventGroupRaiiDrop },
    });

    runSuite("Time", &.{
        .{ .name = "finite_bounds", .func = testTimeFiniteBounds },
        .{ .name = "expired_probes", .func = testTimeExpiredProbes },
        .{ .name = "get_us_returns_ok", .func = testTimeGetUsReturnsOk },
        .{ .name = "get_us_monotonic", .func = testTimeGetUsMonotonic },
        .{ .name = "delay_ms", .func = testTimeDelayMs },
        .{ .name = "delay_us", .func = testTimeDelayUs },
    });

    runSuite("Console", &.{
        .{ .name = "putchar", .func = testConsolePutchar },
        .{ .name = "write", .func = testConsoleWrite },
        .{ .name = "try_getchar", .func = testConsoleTryGetchar },
    });

    runSuite("Board", &.{
        .{ .name = "init", .func = testBoardInit },
        .{ .name = "init_idempotent", .func = testBoardInitIdempotent },
    });

    runSuite("BSP", &.{
        .{ .name = "led_set_no_panic", .func = testBspLedSetNoPanic },
        .{ .name = "led_toggle_no_panic", .func = testBspLedToggleNoPanic },
        .{ .name = "led_set_out_of_range", .func = testBspLedSetOutOfRange },
        .{ .name = "board_init", .func = testBspBoardInit },
        .{ .name = "gpio_set_get", .func = testBspGpioSetGet },
        .{ .name = "gpio_irq", .func = testBspGpioIrq },
    });

    runSuite("GPIO", &.{
        .{ .name = "set_get", .func = testGpioSetGet },
        .{ .name = "irq", .func = testGpioIrq },
        .{ .name = "irq_single_owner", .func = testGpioIrqSingleOwner },
        .{ .name = "invalid_port", .func = testGpioInvalidPort },
    });

    runSuite("LED", &.{
        .{ .name = "set_no_panic", .func = testLedSetNoPanic },
        .{ .name = "toggle_no_panic", .func = testLedToggleNoPanic },
        .{ .name = "set_out_of_range", .func = testLedSetOutOfRange },
    });

    runSuite("NVS", &.{
        .{ .name = "init", .func = testNvsInit },
        .{ .name = "write_read_roundtrip", .func = testNvsWriteReadRoundtrip },
        .{ .name = "read_nonexistent_key", .func = testNvsReadNonexistentKey },
        .{ .name = "overwrite", .func = testNvsOverwrite },
        .{ .name = "erase", .func = testNvsErase },
        .{ .name = "erase_nonexistent", .func = testNvsEraseNonexistent },
        .{ .name = "binary_data", .func = testNvsBinaryData },
    });

    runSuite("Watchdog", &.{
        .{ .name = "lifecycle", .func = testWatchdogLifecycle },
        .{ .name = "invalid_timeout", .func = testWatchdogInvalidTimeout },
        .{ .name = "native_owner", .func = testWatchdogNativeOwner },
        .{ .name = "zig_owner", .func = testWatchdogZigOwner },
        .{ .name = "stale_copy", .func = testWatchdogStaleCopy },
    });

    runSuite("Audio", &.{
        .{ .name = "graph_init_deinit", .func = testAudioGraphInitDeinit },
        .{ .name = "graph_init_zero_frames", .func = testAudioGraphInitZeroFrames },
        .{ .name = "graph_connect_invalid", .func = testAudioGraphConnectInvalid },
        .{ .name = "graph_build_empty", .func = testAudioGraphBuildEmpty },
        .{ .name = "graph_start_not_ready", .func = testAudioGraphStartNotReady },
        .{ .name = "graph_stop_not_running", .func = testAudioGraphStopNotRunning },
        .{ .name = "graph_build_then_start", .func = testAudioGraphBuildThenStart },
    });

    if (!ove.zero_heap) {
        runSuite("Inference", &.{
            .{ .name = "create_null", .func = testInferCreateNull },
            .{ .name = "invoke_null", .func = testInferInvokeNull },
            .{ .name = "last_inference_null", .func = testInferLastInferenceNull },
        });
    }

    runSuite("Shell", &.{
        .{ .name = "init", .func = testShellInit },
        .{ .name = "register_and_dispatch", .func = testShellRegisterAndDispatch },
        .{ .name = "args_passed_to_handler", .func = testShellArgsPassedToHandler },
        .{ .name = "unknown_command_no_crash", .func = testShellUnknownCommandNoCrash },
        .{ .name = "multiple_commands", .func = testShellMultipleCommands },
    });

    // Filesystem: the heap fs C API (ove_fs_open/opendir/...) is
    // `#ifndef CONFIG_OVE_ZERO_HEAP`, and the Zig fs wrapper has no zero-heap
    // variant, so the suite is heap-only.
    if (!ove.zero_heap) {
        runSuite("Filesystem", &.{
            .{ .name = "mount", .func = testFsMount },
            .{ .name = "file_write_read_roundtrip", .func = testFsFileWriteReadRoundtrip },
            .{ .name = "file_raii_close", .func = testFsFileRaiiClose },
            .{ .name = "open_nonexistent_fails", .func = testFsOpenNonexistentFails },
            .{ .name = "dir_open_read", .func = testFsDirOpenRead },
            .{ .name = "dir_entry_name", .func = testFsDirEntryName },
            .{ .name = "dir_open_nonexistent_fails", .func = testFsDirOpenNonexistentFails },
            .{ .name = "dir_end_returns_null", .func = testFsDirEndReturnsNull },
        });
    }

    runSuite("Stream", &.{
        .{ .name = "create_destroy", .func = testStreamCreateDestroy },
        .{ .name = "deinit_idempotent", .func = testStreamDeinitIdempotent },
        .{ .name = "send_receive", .func = testStreamSendReceive },
        .{ .name = "io", .func = testStreamIo },
        .{ .name = "bytes_available", .func = testStreamBytesAvailable },
        .{ .name = "space_available", .func = testStreamSpaceAvailable },
        .{ .name = "reset", .func = testStreamReset },
        .{ .name = "send_from_isr", .func = testStreamSendFromIsr },
        .{ .name = "receive_from_isr", .func = testStreamReceiveFromIsr },
        .{ .name = "raii_drop", .func = testStreamRaiiDrop },
    });

    runSuite("Workqueue", &.{
        .{ .name = "storage", .func = testWorkqueueStorage },
        .{ .name = "create_destroy", .func = testWorkqueueCreateDestroy },
        .{ .name = "deinit_idempotent", .func = testWorkqueueDeinitIdempotent },
        .{ .name = "work_create_destroy", .func = testWorkCreateDestroy },
        .{ .name = "work_deinit_idempotent", .func = testWorkDeinitIdempotent },
        .{ .name = "submit", .func = testWorkSubmit },
        .{ .name = "submit_from_isr", .func = testWorkSubmitFromIsr },
        .{ .name = "submit_delayed", .func = testWorkSubmitDelayed },
        .{ .name = "cancel", .func = testWorkCancel },
        .{ .name = "is_pending", .func = testWorkIsPending },
        .{ .name = "raii_drop", .func = testWorkqueueRaiiDrop },
        .{ .name = "context_per_item", .func = testWorkContextPerItem },
    });

    runSuite("I2C", &.{
        .{ .name = "disabled", .func = testI2cDisabled },
    });

    runSuite("UART", &.{
        .{ .name = "disabled", .func = testUartDisabled },
    });

    runSuite("SPI", &.{
        .{ .name = "disabled", .func = testSpiDisabled },
    });

    runSuite("Errors", &.{
        .{ .name = "known_codes_round_trip", .func = testErrorsKnownCodesRoundTrip },
        .{ .name = "zero_is_ok", .func = testErrorsZeroIsOk },
        .{ .name = "from_code_int_positive_passthrough", .func = testErrorsFromCodeIntPositiveIsValue },
        .{ .name = "unknown_code_graceful_in_release", .func = testErrorsUnknownCodeGracefulInRelease },
    });

    runSuite("Version", &.{
        .{ .name = "string_spells_numbers", .func = testVersionStringSpellsNumbers },
        .{ .name = "packing_orders", .func = testVersionPackingOrders },
    });

    runSuite("AbiRoundTrip", &.{
        .{ .name = "spi_cfg_by_pointer", .func = testAbiSpiCfgByPointer },
        .{ .name = "irq_key_by_value", .func = testAbiIrqKeyByValue },
    });

    // Every primitive constructed above should have been deinit'd, so the
    // counting allocator must be back to zero live allocations.  All worker
    // threads have joined by now (their suites returned), so the count is
    // final.  A non-zero value means a wrapper leaked.
    const leaked = counting_allocator.live.load(.monotonic);
    if (leaked != 0) {
        w.print("[  FAILED  ] CountingAllocator: {d} allocation(s) leaked\n", .{leaked}) catch {};
        total_failed += 1;
    }

    w.print("\n=== Summary: {d} passed, {d} failed ===\n", .{ total_passed, total_failed }) catch {};

    if (total_failed > 0) {
        std.process.exit(1);
    }
}

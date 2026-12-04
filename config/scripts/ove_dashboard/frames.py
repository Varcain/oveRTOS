# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Queue frames from bridge threads for the WebSocket server."""

import struct
from contextlib import suppress
from threading import Lock

from .protocol import (
    FRAME_PROFILE,
    FRAME_SERIAL,
    FRAME_SERIAL_TAIL,
    FRAME_THREAD,
    FRAME_TRACE,
    PROFILE_SUB_SAMPLES,
)

SERIAL_TAIL_SIZE = 64 * 1024
MAX_PENDING = 256  # Past this, a slow client misses trace, profiler and thread samples.
_DROPPABLE = (struct.pack("<I", FRAME_TRACE), struct.pack("<I", FRAME_THREAD),
              struct.pack("<IB", FRAME_PROFILE, PROFILE_SUB_SAMPLES))
SERIAL = object()  # Queue marker: send the client's buffered console output.

_server_loop = None
_clients = {}
_last_fb_frame = None
_serial_tail = bytearray()
_serial_lock = Lock()  # Protect the handoff from the serial thread to the server loop.


def post_frame(frame):
    # None wakes the sender to check the latest framebuffer.
    loop = _server_loop
    if loop is not None:
        with suppress(RuntimeError):  # The loop may close during shutdown.
            loop.call_soon_threadsafe(_publish_frame, frame)


def _publish_frame(frame):
    for pending in _clients.values():
        if frame is None:
            if pending.empty():
                pending.put_nowait(frame)
        elif pending.qsize() < MAX_PENDING or not frame.startswith(_DROPPABLE):
            pending.put_nowait(frame)


def post_serial(data):
    with _serial_lock:
        loop = _server_loop
        if loop is None:
            _keep_serial(data)
            return
    with suppress(RuntimeError):  # The loop may close during shutdown.
        loop.call_soon_threadsafe(_publish_serial, data)


def _publish_serial(data):
    # Update the replay and the live queues in the same loop callback. Output
    # a client has not been sent yet joins one frame; past the tail size the
    # client gets the tail again instead.
    _keep_serial(data)
    for pending in _clients.values():
        if not pending.serial:
            pending.put_nowait(SERIAL)
        pending.serial += data
        if len(pending.serial) > SERIAL_TAIL_SIZE:
            pending.serial[:] = _serial_tail
            pending.serial_kind = FRAME_SERIAL_TAIL


def take_serial(pending):
    frame = struct.pack("<I", pending.serial_kind) + pending.serial
    pending.serial.clear()
    pending.serial_kind = FRAME_SERIAL
    return frame


def _keep_serial(data):
    _serial_tail.extend(data)
    excess = len(_serial_tail) - SERIAL_TAIL_SIZE
    if excess > 0:
        newline = _serial_tail.find(b"\n", excess)
        del _serial_tail[:newline + 1 if newline >= 0 else excess]

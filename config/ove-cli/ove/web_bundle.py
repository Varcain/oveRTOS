# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Package firmware and the browser-based QEMU runner."""

import json
import logging
import os
import re
import shutil
import subprocess
import sys

from .ui import current_ui
from .utils import atomic_symlink
from .workspace import LINUX_ROOTFS_ENV, get_bool

logger = logging.getLogger("ove")


def web_index_html(dashboard_dir):
    """Return the dashboard page adapted to run the firmware in the page.

    sim/dashboard/index.html is the page the local bridge serves.  Two
    marked spots differ in the browser bundle: a static host cannot send
    the cross-origin isolation headers, so coi-serviceworker.js takes the
    place of the script that removes stale service workers; and
    qemu-wasm.js is loaded ahead of app.js to provide the firmware link.
    """
    with open(os.path.join(dashboard_dir, "index.html")) as f:
        html = f.read()
    html, heads = re.subn(
        r"<!-- ove:web-head .*?<!-- ove:web-head-end -->",
        '<script src="coi-serviceworker.js"></script>', html, flags=re.S)
    html, links = re.subn(
        r"<!-- ove:web-link .*?-->",
        '<script src="qemu-wasm.js"></script>', html, flags=re.S)
    if heads != 1 or links != 1:
        raise RuntimeError("sim/dashboard/index.html: the web bundle "
                           "markers (ove:web-head, ove:web-link) are gone")
    return html


def write_web_manifest(ws, path):
    """Write the dashboard's manifest.json (board drawing + features).

    The local bridge serves the same document live; both come from
    config/scripts/ove_manifest.py.  In the page there is no debugger,
    and the Terminal panel feeds the firmware's UART.
    """
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        "ove_manifest",
        os.path.join(ws.ove_dir, "config", "scripts", "ove_manifest.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    manifest = mod.build(ws.workspace_dir, ws.ove_dir, debugger=False,
                         console=True, web=True, log=logger.warning)
    with open(path, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")


def strip_firmware(ws, src, dest):
    """Copy the firmware ELF without symbols and debug info.

    The browser downloads this file; QEMU only needs the load segments.
    Falls back to a plain copy when no objcopy is found.
    """
    path = ws.toolchain_env().get("PATH")
    for name in ("arm-none-eabi-objcopy", "arm-zephyr-eabi-objcopy"):
        objcopy = shutil.which(name, path=path)
        if not objcopy:
            continue
        ret = subprocess.run([objcopy, "--strip-all", src, dest],
                             capture_output=True, text=True)
        if ret.returncode == 0:
            return
        logger.debug(f"{name} --strip-all failed: {ret.stderr.strip()}")
    shutil.copy2(src, dest)


# QEMU machine options of the boards a browser bundle can run, as their
# qemu-run.sh passes them.
_WEB_MACHINES = {
    "qemu-mps2-an500": ["-machine", "mps2-an500"],
    "qemu-mps2-an521": ["-cpu", "cortex-m33", "-global", "sse-200.CPU0_DSP=on",
                        "-machine", "mps2-an521"],
}

TERMINAL_PAGES = ("vt.js", "terminal.js", "coi-serviceworker.js")
DASHBOARD_PAGES = ("app.js", "board.js", "style.css", "board.css",
                   "coi-serviceworker.js", "qemu-wasm.js", "vt.js")


def assemble_web_bundle(ws):
    """Package the firmware for a web browser into <workspace>/serve/.

    serve/ holds the page, the firmware, web.json naming what to run, and
    qemu/, a link to the WebAssembly QEMU under output/tools/.  It needs
    nothing else from the tree: copy it with the link dereferenced to put it
    on a static host.  serve/run.sh serves it locally.

    Linux personality bundles carry the rootfs and open the dashboard
    when enabled, or a terminal on the guest console otherwise.
    """
    from .download import build_qemu
    from .manifest import load_manifest

    firmware = os.path.join(ws.images_dir, "firmware.elf")
    if not os.path.isfile(firmware):
        logger.error(f"web bundle: {firmware} not found")
        sys.exit(1)
    machine = _WEB_MACHINES.get(ws.board_name)
    if machine is None:
        logger.error(f"web bundle: no QEMU machine known for {ws.board_name}")
        sys.exit(1)

    emulator = build_qemu(ws.ove_dir, ws.dl_dir,
                          os.path.join(ws.output_dir, "tools"), "wasm",
                          manifest=load_manifest(ws.ove_dir))
    if emulator is None:
        logger.error("web bundle: the WebAssembly QEMU could not be built; "
                     "see 'ove ensure-toolchain qemu-wasm'")
        sys.exit(1)

    serve_dir = os.path.join(ws.workspace_dir, "serve")
    if os.path.isdir(serve_dir):
        shutil.rmtree(serve_dir)
    os.makedirs(serve_dir)

    dash_dir = os.path.join(ws.ove_dir, "sim", "dashboard")
    linux = get_bool(ws.config, "CONFIG_OVE_LINUX")
    if linux and not get_bool(ws.config, "CONFIG_OVE_SIM_DASHBOARD"):
        # A fresh mtime, so a browser that cached another bundle's page
        # does not get a 304 (see the rootfs copy).
        shutil.copyfile(os.path.join(dash_dir, "terminal.html"),
                        os.path.join(serve_dir, "index.html"))
        pages = TERMINAL_PAGES
    else:
        with open(os.path.join(serve_dir, "index.html"), "w") as f:
            f.write(web_index_html(dash_dir))
        pages = DASHBOARD_PAGES
        write_web_manifest(ws, os.path.join(serve_dir, "manifest.json"))
    if linux:
        web = personality_web_config(ws, machine, serve_dir)
    else:
        web = {"firmware": "firmware.elf", "emulator": "qemu/",
               "machine": machine[-1]}
    for name in pages:
        shutil.copy2(os.path.join(dash_dir, name), serve_dir)

    strip_firmware(ws, firmware, os.path.join(serve_dir, "firmware.elf"))
    atomic_symlink(emulator, os.path.join(serve_dir, "qemu"))
    with open(os.path.join(serve_dir, "web.json"), "w") as f:
        json.dump(web, f, indent=2)
        f.write("\n")

    write_web_run_sh(os.path.join(serve_dir, "run.sh"))

    # The workspace-level run script follows 'ove run': the browser.
    run_script = os.path.join(ws.workspace_dir, "run")
    with open(run_script, "w") as f:
        f.write('#!/bin/bash\n')
        f.write('set -e\n')
        f.write('DIR="$(cd "$(dirname "$0")" && pwd)"\n')
        f.write('exec "$DIR/serve/run.sh" "$@"\n')
    os.chmod(run_script, 0o755)
    if current_ui() is None:
        logger.info(f"Web bundle: {serve_dir}/")


def personality_web_config(ws, machine, serve_dir):
    """Stage a Linux personality build's rootfs; return its web.json.

    The page runs QEMU with the arguments the board's qemu-run.sh uses for
    a personality build: the guest console on UART1 (stdio) and the rootfs
    loaded raw into its window.  The rootfs is the one ove build staged in
    the build directory; one larger than its window is refused.
    """
    from .workspace import get_str

    rootfs = os.path.join(ws.build_dir, "rootfs.cpio")
    base = get_str(ws.config, "CONFIG_OVE_LINUX_ROOTFS_BASE")
    size = get_str(ws.config, "CONFIG_OVE_LINUX_ROOTFS_SIZE")
    pool_base = get_str(ws.config, "CONFIG_OVE_LINUX_GUEST_POOL_BASE")
    pool_size = get_str(ws.config, "CONFIG_OVE_LINUX_GUEST_POOL_SIZE")
    if not os.path.isfile(rootfs):
        logger.error(f"web bundle: {rootfs} not found (build Buildroot or "
                     f"set {LINUX_ROOTFS_ENV}, then run 'ove build')")
        sys.exit(1)
    if not base or not size or not pool_base or not pool_size:
        logger.error("web bundle: the rootfs window or guest pool is not "
                     "configured")
        sys.exit(1)
    base, size = int(base, 0), int(size, 0)
    # The PSRAM spans the rootfs window and the guest pool above it, as in
    # qemu-run.sh.
    psram_mib = -(-(int(pool_base, 0) + int(pool_size, 0) - base) >> 20)

    # QEMU would load a larger image past the window, over the guest pool.
    if os.path.getsize(rootfs) > size:
        logger.error(f"web bundle: {rootfs} is {os.path.getsize(rootfs)} "
                     f"bytes; the rootfs window holds {size}")
        sys.exit(1)
    # Not copy2: the server answers If-Modified-Since by mtime, so a copy
    # dated like an older rootfs would leave the browser on its cached one.
    shutil.copyfile(rootfs, os.path.join(serve_dir, "rootfs.cpio"))

    args = machine + [
        "-m", str(psram_mib),
        # UART1 is the guest console; UART0, the engine's, is discarded.
        "-semihosting-config", "enable=on,chardev=c0", "-chardev", "null,id=c0",
        "-serial", "none", "-serial", "stdio", "-monitor", "none",
        "-display", "none",
        "-kernel", "/firmware.elf",
        "-device", f"loader,file=/rootfs.cpio,addr={base:#x},force-raw=on",
        # The default translation cache would take hundreds of megabytes.
        "-accel", "tcg,tb-size=32",
    ]
    return {"firmware": "firmware.elf", "emulator": "qemu/",
            "files": {"rootfs.cpio": "/rootfs.cpio"}, "args": args}


def write_web_run_sh(path):
    """Generate serve/run.sh: a local server for the browser bundle.

    The emulator's threads need a cross-origin isolated page.  This server
    sends the headers for it; on a static host coi-serviceworker.js does.
    The launcher uses the first free port at or above the requested port.
    """
    content = '''#!/usr/bin/env bash
# Auto-generated — serves this browser bundle with COOP/COEP headers.
# Usage: ./run.sh [PORT] (start at PORT or 8080; use the next free port if taken)

set -e
DIR="$(cd "$(dirname "$0")" && pwd)"

exec python3 -c "
import errno, functools, http.server, sys, threading, webbrowser

class H(http.server.SimpleHTTPRequestHandler):
    extensions_map = dict(http.server.SimpleHTTPRequestHandler.extensions_map,
                          **{'.wasm': 'application/wasm'})
    def end_headers(self):
        self.send_header('Cross-Origin-Opener-Policy', 'same-origin')
        self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        self.send_header('Cache-Control', 'no-cache')
        super().end_headers()
    def log_message(self, *a):
        pass

handler = functools.partial(H, directory=sys.argv[2])
port = int(sys.argv[1])
while True:
    try:
        server = http.server.ThreadingHTTPServer(('127.0.0.1', port), handler)
        break
    except OSError as exc:
        if exc.errno != errno.EADDRINUSE or port >= 65535:
            sys.exit(f'run.sh: cannot serve on port {port}: {exc.strerror}')
        port += 1

url = f'http://127.0.0.1:{server.server_port}'
print(f'=== Serving the browser bundle at {url} ===', flush=True)
print(f'  Files:  {sys.argv[2]}', flush=True)
print('  Press Ctrl+C to stop.', flush=True)
threading.Thread(target=webbrowser.open, args=(url,), daemon=True).start()
try:
    server.serve_forever()
except KeyboardInterrupt:
    pass
" "${1:-8080}" "$DIR"
'''
    with open(path, "w") as f:
        f.write(content)
    os.chmod(path, 0o755)

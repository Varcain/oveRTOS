# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check public LVGL types without executing native operations."""
import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "config/ove-cli"))
from ove.cargo_artifacts import cargo_libs

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
libs, search = cargo_libs(["cargo", "test", "--locked", "--no-run", "--manifest-path",
                           str(Path(__file__).with_name("Cargo.toml"))], os.environ)
library = Path(libs["ove"])
cases = []
for method in ["init_layer", "finish_layer"]:
    body = f"canvas.{method}(core::ptr::null_mut());"
    for safe in [True, False]:
        name = method + ("_safe" if safe else "_unsafe")
        source = "pub fn operation(canvas: ove::lvgl::Canvas) {" + (body if safe else "unsafe {" + body + "}") + "}\n"
        cases.append((name, source, "E0133" if safe else None))
cases += [("copied_initializer", """
pub fn copied(parent: ove::lvgl::Obj) -> ove::Result<ove::lvgl::Canvas> {
    let source = [0u8; 64];
    ove::lvgl::Canvas::create(parent).set_buffer(
        ove::lvgl::CanvasBuffer::new(&source, 4, 4, ove::lvgl::ColorFormat::XRGB8888)?
    )
}
""", None), ("copy_view", """
fn copy<T: Copy>() {}
pub fn check() { copy::<ove::lvgl::Canvas>(); }
""", None), ("fallible_state_get", """
pub fn read(state: &ove::lvgl::State<u8>) -> u8 { state.get() }
""", "E0277"), ("guard_local", """
const _: () = assert!(core::mem::size_of::<ove::lvgl::LvglGuard>() == 0);
pub fn check() {
    let guard = ove::lvgl::lock();
    drop(guard);
}
""", None), ("guard_send", """
fn require_send<T: Send>() {}
pub fn check() { require_send::<ove::lvgl::LvglGuard>(); }
""", "E0277"), ("guard_sync", """
fn require_sync<T: Sync>() {}
pub fn check() { require_sync::<ove::lvgl::LvglGuard>(); }
""", "E0277")]
cases.append(("forged_widget", """
#[derive(Copy, Clone)]
pub struct Forged;
impl ove::lvgl::Widget for Forged {
    fn raw(self) -> *mut ove::ffi::lv_obj_t { core::ptr::null_mut() }
}
""", "E0277"))
rows = []
for name, source, error in cases:
    path = args.output / (name + ".rs")
    path.write_text(source)
    command = ["rustc", "--edition", "2024", "--crate-type", "lib", "--emit", "metadata",
               "--crate-name", name, *search,
               "--extern", "ove=" + str(library), str(path), "-o", str(args.output / (name + ".rmeta"))]
    result = subprocess.run(command, capture_output=True, text=True, env=dict(os.environ), timeout=30, check=False)
    (args.output / (name + ".log")).write_text(result.stdout + result.stderr)
    passed = result.returncode == 0 if error is None else result.returncode == 1 and error in result.stderr
    rows.append({"case": name, "must_compile": error is None, "rc": result.returncode, "passed": passed})
    if not passed:
        raise SystemExit(f"LVGL type case failed: {name}")
(args.output / "results.json").write_text(json.dumps({"library": str(library),
    "sha256": hashlib.sha256(library.read_bytes()).hexdigest(), "cases": rows}, indent=2) + "\n")
print(f"LVGL type checks: {len(rows)} passed")

// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

use std::env;

fn main() {
    if env::var_os("CARGO_FEATURE_FREERTOS_POSIX").is_some() {
        let lib_dir = env::var("FREERTOS_POSIX_LIB_DIR")
            .expect("FREERTOS_POSIX_LIB_DIR must be set (path to libove_freertos_posix.a)");
        println!("cargo:rustc-link-search=native={lib_dir}");
        println!("cargo:rustc-link-lib=static:+whole-archive=ove_freertos_posix");
        println!("cargo:rustc-link-lib=dylib=pthread");
        println!("cargo:rerun-if-changed={lib_dir}/libove_freertos_posix.a");
        println!("cargo:rerun-if-env-changed=FREERTOS_POSIX_LIB_DIR");
    } else if env::var_os("CARGO_FEATURE_UART").is_some() {
        let lib_dir = env::var("OVE_GEN_DIR").expect("OVE_GEN_DIR must point to the UART build");
        println!("cargo:rustc-link-search=native={lib_dir}");
        println!("cargo:rustc-link-lib=static=ove_uart_test");
        println!("cargo:rustc-link-lib=dylib=pthread");
        println!("cargo:rustc-link-lib=dylib=rt");
        println!("cargo:rerun-if-changed={lib_dir}/libove_uart_test.a");
    } else {
        let stub_lib_dir =
            env::var("STUB_LIB_DIR").expect("STUB_LIB_DIR must be set (path to libove_stub.a)");

        println!("cargo:rustc-link-search=native={stub_lib_dir}");
        println!("cargo:rustc-link-lib=static:+whole-archive=ove_stub");
        println!("cargo:rustc-link-arg-bin=async-queue=-Wl,--wrap=ove_hal_gpio_irq_hw_enable");
        println!("cargo:rustc-link-arg-bin=async-queue=-Wl,--wrap=ove_timer_set_period_ns");
        println!("cargo:rustc-link-arg-bin=async-queue=-Wl,--wrap=ove_timer_stop");
        println!("cargo:rustc-link-lib=dylib=pthread");
        println!("cargo:rustc-link-lib=dylib=rt");
        // Cargo does not track the C library, so without this a rebuilt
        // libove_stub.a is not relinked and the tests run the old C code.
        println!("cargo:rerun-if-changed={stub_lib_dir}/libove_stub.a");
        println!("cargo:rerun-if-env-changed=STUB_LIB_DIR");
    }

    // Mirror bindings/rust/ove/build.rs: enable the `zero_heap` cfg (which
    // gates the test crate's zero-heap suite) when OVE_GEN_DIR/ove_config.h
    // selects the static-storage mode. cfgs are per-crate, so the test crate
    // needs its own emission even though the ove crate emits the same signal.
    println!("cargo:rustc-check-cfg=cfg(zero_heap)");
    if let Ok(gen_dir) = env::var("OVE_GEN_DIR") {
        let cfg = std::path::Path::new(&gen_dir).join("ove_config.h");
        println!("cargo:rerun-if-changed={}", cfg.display());
        if std::fs::read_to_string(&cfg).is_ok_and(|s| s.contains("#define CONFIG_OVE_ZERO_HEAP 1"))
        {
            println!("cargo:rustc-cfg=zero_heap");
        }
    }

    println!("cargo:rerun-if-env-changed=OVE_GEN_DIR");
}

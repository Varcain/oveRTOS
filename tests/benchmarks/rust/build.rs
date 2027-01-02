// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

// Bench crate moved from `apps/rust/benchmark/` → `tests/benchmarks/rust/`;
// the shared rust build helper still lives next to the rust app crates
// at `apps/rust/ove_build_common.rs`.
include!("../../../apps/rust/ove_build_common.rs");

fn main() {
    ove_detect_config();

    // Benchmark configuration
    println!("cargo:rustc-check-cfg=cfg(bench_iterations)");
    println!("cargo:rustc-check-cfg=cfg(bench_warmup)");

    let gen_dir = std::env::var("OVE_GEN_DIR").unwrap_or_default();
    let config_path = format!("{}/ove_config.h", gen_dir);
    if !gen_dir.is_empty() {
        println!("cargo:rerun-if-changed={config_path}");
    }
    let config = std::fs::read_to_string(&config_path).unwrap_or_default();

    // Match the C harness defaults in benchmark.h.
    for (define, env_name, default) in [
        (
            "CONFIG_OVE_BENCHMARK_ITERATIONS",
            "OVE_BENCH_ITERATIONS",
            "1000",
        ),
        ("CONFIG_OVE_BENCHMARK_WARMUP", "OVE_BENCH_WARMUP", "100"),
    ] {
        let prefix = format!("#define {define} ");
        let value = config
            .lines()
            .find_map(|line| line.strip_prefix(&prefix))
            .and_then(|rest| rest.split_whitespace().next())
            .unwrap_or(default);
        println!("cargo:rustc-env={env_name}={value}");
    }
}

/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

mod common;
mod criterion;
mod load;
mod profile;
mod sse;
mod trace;

fn print_usage() {
    eprintln!(
        "Usage: cargo bench --bench http_client [-- <benchmark> | <criterion args>]\n\n\
         Available benchmarks:\n  \
           (none)     Run Criterion micro-benchmarks (default, accepts Criterion's own args)\n  \
           load       Run load & concurrency benchmark\n  \
           sse        Run SSE streaming benchmark\n  \
           profile    Run memory profile & leak analysis\n  \
           trace      Run async tracing & Tokio Console benchmark\n  \
           all        Run all benchmarks sequentially\n\n\
         Examples:\n  \
           cargo bench --bench http_client\n  \
           cargo bench --bench http_client -- load\n  \
           cargo bench --bench http_client -- sse\n  \
           cargo bench --bench http_client -- profile\n  \
           cargo bench --bench http_client -- trace\n  \
           cargo bench --bench http_client -- --quick get\n  \
           cargo bench --bench http_client -- --profile-time 5"
    );
}

fn main() {
    // Anything that isn't a subcommand is left to Criterion, which reads `std::env::args()` itself.
    match std::env::args().nth(1).as_deref() {
        Some("load") => load::run(),
        Some("sse") => sse::run(),
        Some("profile") => profile::run(),
        Some("trace") => trace::run(),
        Some("all") => {
            println!(">>> Running load benchmark...");
            load::run();
            println!("\n>>> Running sse benchmark...");
            sse::run();
            println!("\n>>> Running profile benchmark...");
            profile::run();
            println!("\n>>> Running trace benchmark...");
            trace::run();
            println!("\n>>> Running criterion micro-benchmarks...");
            criterion::run(false);
        }
        Some("help") => print_usage(),
        _ => criterion::run(true),
    }
}

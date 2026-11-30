# Argus Benchmarks

This directory contains performance and scalability benchmarks for the Argus engine. Benchmarks are organized by domain under subdirectories (e.g., `benches/http_client/`).

---

## HTTP Client Benchmarks (`benches/http_client/`)

Measures the internal `http_client` actor engine (`Client<Connected>`, Tokio channels, and Tauri IPC conversions).

To eliminate external network latency and mock server lock contention, benchmarks run against an in-memory loopback HTTP server powered by **Hyper v1.12** (`benches/http_client/common.rs`).

All HTTP client benchmarks are unified under a single entry point: `benches/http_client/main.rs`.

### Available Benchmarks

| Subcommand  | Module                             | Description                                                                                              |
| ----------- | ---------------------------------- | -------------------------------------------------------------------------------------------------------- |
| (none)      | `benches/http_client/criterion.rs` | Micro-benchmarks for channel dispatch roundtrip, Tauri IPC serialization, and payload scaling (default). |
| `load`      | `benches/http_client/load.rs`      | Concurrency, backpressure, and in-flight cancellation stress using `hdrhistogram`.                       |
| `sse`       | `benches/http_client/sse.rs`       | High-throughput concurrent Server-Sent Events streaming and inter-event latency.                         |
| `profile`   | `benches/http_client/profile.rs`   | Real-time memory footprint (RSS) and leak detection over 200,000+ requests.                              |
| `trace`     | `benches/http_client/trace.rs`     | Top-level request span exporter (Chrome / Perfetto JSON) and Tokio Console server.                       |
| `all`       | All of the above                   | Executes all benchmarks sequentially.                                                                    |

---

## How to Run

### General Usage

```bash
cargo bench --bench http_client [-- <benchmark> | <criterion args>]
```

Run help to inspect available subcommands (`-- --help` shows Criterion's options):

```bash
cargo bench --bench http_client -- help
```

---

### 1. Load & Concurrency Benchmark (`load`)

```bash
cargo bench --bench http_client -- load
```

Customizable via environment variables:

```bash
BENCH_TOTAL=20000 BENCH_CONCURRENCY=200 BENCH_CANCEL_RATE=0.20 cargo bench --bench http_client -- load
```

- `BENCH_TOTAL`: Total requests to dispatch (default: `10000`).
- `BENCH_CONCURRENCY`: Maximum concurrent worker tasks (default: `100`).
- `BENCH_CANCEL_RATE`: Ratio of requests cancelled in-flight (default: `0.20` for 20%).

### 2. Micro-benchmarks (Criterion)

Full statistical run (default when no subcommand is specified):

```bash
cargo bench --bench http_client
```

Fast run (reduced sampling iterations):

```bash
cargo bench --bench http_client -- --quick
```

Any other argument is passed to Criterion, e.g. a name filter or a baseline:

```bash
cargo bench --bench http_client -- --quick http_methods/get
cargo bench --bench http_client -- --save-baseline before
```

HTML reports are generated automatically in `target/criterion/`.

### 3. SSE Streaming Benchmark (`sse`)

```bash
cargo bench --bench http_client -- sse
```

Customizable via environment variables:

```bash
BENCH_SSE_STREAMS=100 BENCH_SSE_EVENTS=5000 cargo bench --bench http_client -- sse
```

- `BENCH_SSE_STREAMS`: Number of concurrent streams (default: `20`).
- `BENCH_SSE_EVENTS`: Events per stream (default: `5000`).

### 4. Memory Profile & Leak Analysis (`profile`)

```bash
cargo bench --bench http_client -- profile
```

Customizable via environment variables:

```bash
PROFILE_TOTAL=300000 PROFILE_PATH="/large" cargo bench --bench http_client -- profile
```

- `PROFILE_TOTAL`: Total requests to dispatch (default: `200000`).
- `PROFILE_PATH`: Target endpoint on the loopback server (`/large`, `/test`, `/error`, default: `/large`).

#### Chrome / Perfetto JSON Trace

Export a trace file of top-level request spans (`http_request_span`) to visualize request concurrency and end-to-end duration:

```bash
TRACE_FILE="trace.json" TRACE_TOTAL=5000 cargo bench --bench http_client -- trace
```

Open `trace.json` in [https://ui.perfetto.dev/](https://ui.perfetto.dev/) or `chrome://tracing` to inspect concurrent request timelines.

#### Tokio Console (Live async task monitor)

Start the benchmark with Tokio Console support (requires `--cfg tokio_unstable`):

```bash
RUSTFLAGS="--cfg tokio_unstable" TOKIO_CONSOLE=1 cargo bench --bench http_client -- trace
```

In another terminal, connect using:

```bash
tokio-console
```

### 5. Flamegraphs

Pass `--profile-time <seconds>` to Criterion (optionally with a name filter); flamegraphs will be saved under `target/criterion/<group>/<benchmark>/profile/flamegraph.svg`:

```bash
cargo bench --bench http_client -- --profile-time 5
```

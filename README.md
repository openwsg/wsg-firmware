# OpenWSG Acceld Firmware (`v1.0.0`)

English | [简体中文](README.zh-CN.md)

`openwsg-acceld` is an out-of-process Linux compute daemon designed to run alongside a Waves SoundGrid Server. It lets OpenWSG audio plugins offload heavy DSP or neural-network inference out of hard real-time audio callbacks onto isolated CPU cores or asynchronous GPU backends—without touching the stock SoundGrid mixing engine, routing matrix, or global delay compensation (PDC).

Instead of each plugin spawning its own hidden worker threads inside the audio server (which competes with real-time audio threads and causes CPU spikes or dropouts), all compute threads, memory locking, model weights, and GPU runtimes live inside this single managed daemon.

> **Status:** Early release (`v1.0.0`) under active development. The daemon, SHM protocol, and calibration workflow are not yet production-stable and have limited physical hardware mileage. Contributions, bug reports, and testing on real SoundGrid servers, different CPU topologies, and GPU backends are welcome.
>
> **Scope:** This repository contains only the external compute daemon (`openwsg-acceld`), Pure-SHM v3 transport, engine loader, model packer, quota calibrator, and systemd deployment scripts. It does **not** contain any Waves, eMotion LV1, SuperRack, or SoundGrid Server licensing, activation, DRM, or authorization bypass code, nor any proprietary firmware images.

## Architecture

```text
SoundGrid Server Real-Time Audio Thread (SCHED_FIFO, dedicated audio cores)
  └── OpenWSG Plugin (XLMC / XLAV)
        - Zero threads, zero heap allocations, zero syscalls in audio callbacks
        - Load-time once-only route lock (wsg_backend_route.h)
        - Lock-free SPSC mailbox & generation-fenced slot access
                      │
                      │  /dev/shm/openwsg_accel_v3 (Pure-SHM v3)
                      │  6,557,696 bytes | 80 slots | 64 B aligned
                      │  4 KiB request / 16 KiB reply transparent payloads
                      ▼
openwsg-acceld (SCHED_OTHER, dedicated dispatcher + worker P-Cores)
  ├── Engine Registry (engines.json, 1..16 engines, SHA-256 verified .so & mlock'd WSGM models)
  ├── EDF Deadline Scheduler (unified board total_cost_units budget, 500 ms claim lease & GC)
  └── Loadable Compute Engines (Engine ABI v2)
        ├── CPU batch engine (.so, isolated AVX2/FMA worker threads)
        └── Async GPU engine (.so, non-blocking submit_batch / poll_completed)
```

- **Non-preemptive toward stock audio**: On startup `openwsg-acceld` enforces `SCHED_OTHER` scheduling and pins its dispatcher and worker threads to dedicated physical cores, so it never preempts stock `SCHED_FIFO` SoundGrid audio threads.
- **100% plugin-agnostic**: Zero plugin algorithm or model code is compiled into `openwsg-acceld`. Each plugin supplies its own loadable `.so` engine (implementing `wsg_accel_engine_v2`) and packed `WSGM` v1 model file, registered in `engines.json`.
- **Fail-safe degradation**: If the daemon is absent, crashes, restarts, or rejects a new channel with `NoQuota`, audio plugins stay lock-free and hold safe coefficients or pass equal-latency dry audio until steady-state recovery—never stalling the audio server.

## Features

- **Pure-SHM v3 Transport (`include/wsg_compute_abi.h`)**: Fixed-size `6,557,696`-byte arena with 80 slots, 64-byte alignment, transparent 4 KiB request / 16 KiB reply payloads, single 64-bit CAS state/generation/pin fencing (`FREE`, `CLAIMING`, `REQUESTED`, `RESERVED`, `REJECTED`, `ACTIVE`, `SUSPENDED`, `REVOKING`), and 500 ms orphan claim/pin reclamation.
- **Multi-Engine Registry & Engine ABI v2 (`wsg_accel_engine_v2`)**: Loads 1..16 concurrent engines from `engines.json` with SHA-256 verification on both engine `.so` and model pack, supporting CPU synchronous batches and GPU asynchronous `submit_batch` / `poll_completed` backends (`CPU`, `CUDA`, `ROCM`, `VULKAN`, `ORT`).
- **GPU-First Auto-Routing (`WSG_BACKEND_AUTO`)**: Plugins request compute by engine ID and model digest without hardcoding hardware; `openwsg-acceld` matches an available GPU engine first and falls back to CPU at load time, locking the choice for the slot's lifetime.
- **Unified Board Cost-Unit Budget & Signed Calibration**: Calibrates real latency deadlines across 8–64 lanes on target hardware (`--calibrate`), seals the result in an Ed25519-signed `board_quota.json`, and enforces `total_cost_units` admission so excess channels receive `NoQuota` instead of overloading active live channels. Muted/bypassed channels retain their reserved quota without executing inference.
- **Content-Addressed Model Store (`WSGM` v1)**: `--pack` bundles raw model assets into an immutable `<sha256>.wsgm` archive that is SHA-256 verified and `mlock`'d at startup for zero runtime disk I/O.
- **Minimal Dynamic Dependencies & Symmetric P-Core Deployment**: Statically links `libstdc++`, `libgcc`, and `libcrypto` (runtime `DT_NEEDED` limited to `libc.so.6`, `libm.so.6`, `ld-linux-x86-64.so.2`). Includes `deploy/openwsg-acceld-prepare.sh` and systemd units for automatic physical-core partitioning (skipping SMT siblings, warning on online hybrid E-Cores) and first-boot auto-calibration.

## Build & Verification

Requires Linux x86-64 with GCC 13+ (or Clang 18+), OpenSSL 3 dev headers, `pkg-config`, and `make`:

```sh
sudo apt-get install -y build-essential libssl-dev zlib1g-dev libzstd-dev pkg-config clang

# Build daemon binary (build/openwsg-acceld)
make -j4

# Run release test suite (self-test, WSGM store, adversarial fuzzing, control, EDF scheduler, seccomp integration) + ELF symbol check
make -j4 test symbols

# Check byte-for-byte ABI header parity against openwsg/wpapi-sdk
make wire ABI_DIR=/path/to/wpapi-sdk/include/native

# Sanitizers
make -j4 test CXX=clang++ SANITIZE=address,undefined
make -j4 test CXX=clang++ SANITIZE=thread
```

Running the `mlock` tests requires `RLIMIT_MEMLOCK >= 32 MiB` (e.g. `prlimit --pid $$ --memlock=33554432:33554432`).

## CLI Usage

```text
openwsg-acceld --self-test [--engine SO]
openwsg-acceld --pack MODEL_DIR STORE
openwsg-acceld --keygen PRIVATE_PEM PUBLIC_PEM
openwsg-acceld [--calibrate --private-key PEM | --verify] \
               (--engines MANIFEST | --engine SO [--engine-sha256 HEX] --model SHA.wsgm [--cost-units N]) \
               --quota JSON --public-key PEM \
               [--arena PATH] [--arena-mode 0660] [--workers N] [--cpu-affinity LIST|0xMASK] [--dispatch-cpu N]
```

- `--pack MODEL_DIR STORE`: pack raw model files into a content-addressed `<sha256>.wsgm` archive.
- `--keygen PRIVATE PUBLIC`: generate an Ed25519 keypair for signing `board_quota.json`.
- `--calibrate --private-key PEM`: benchmark 8–64 lane tiers against live deadlines and write a signed `board_quota.json`.
- `--verify`: verify `board_quota.json` against the current `engines.json` fingerprint and CPU topology.

### `engines.json` Format

```json
{
  "schema": 1,
  "total_cost_units": 64,
  "engines": [
    {
      "id": "example.ai.mode_a.gpu",
      "engine_path": "/opt/openwsg/engines/example_gpu_engine.so",
      "engine_sha256": "<64-hex-sha256>",
      "model_path": "/opt/openwsg/models/<64-hex-sha256>.wsgm",
      "model_sha256": "<64-hex-sha256>",
      "cost_units": 1,
      "max_lanes": 64,
      "workers": 1,
      "device_index": 0
    }
  ]
}
```

Relative `engine_path` and `model_path` entries resolve relative to the directory containing `engines.json`. Setting `cost_units`, `max_lanes`, or `workers` to `0` uses the engine vtable or CLI default.

## Systemd Deployment (Symmetric P-Core Baseline)

Disable hybrid E-Cores in BIOS so the server runs on symmetric P-Cores. On startup, `deploy/openwsg-acceld-prepare.sh` checks `/sys/devices/cpu_atom/cpus` (warning if E-Cores are online), partitions physical primary cores across SoundGrid audio, 1 dispatcher core, and up to 8 worker cores, and automatically calibrates `board_quota.json` on first boot or configuration change.

```sh
sudo useradd --system --no-create-home --shell /usr/sbin/nologin openwsg
sudo install -m 0755 build/openwsg-acceld /usr/local/bin/openwsg-acceld
sudo install -m 0755 deploy/openwsg-acceld-prepare.sh /usr/local/libexec/openwsg-acceld-prepare.sh
sudo install -m 0644 deploy/openwsg-tmpfiles.conf /etc/tmpfiles.d/openwsg.conf
sudo install -m 0644 deploy/openwsg-acceld.service /etc/systemd/system/openwsg-acceld.service

# Place /etc/openwsg/engines.json and its referenced .so / .wsgm files, then start:
sudo systemd-tmpfiles --create /etc/tmpfiles.d/openwsg.conf
sudo systemctl daemon-reload
sudo systemctl enable --now openwsg-acceld.service
```

Optional overrides (`OPENWSG_SGS_CORES`, `OPENWSG_DISPATCH_CPU`, `OPENWSG_WORKER_CPUS`, `OPENWSG_AUTO_KEYGEN=0`, `OPENWSG_ARGS`) can be placed in `/etc/openwsg/acceld.conf`.

## Repository Layout & Companion Repositories

- `include/` — Shared Pure-SHM v3 & Engine ABI v2 headers (canonical source: `openwsg/wpapi-sdk`) plus lock-free client helpers (`rt_claim.hpp`, `rt_client.hpp`).
- `src/` — Daemon entry (`acceld_main.cpp`), arena owner, EDF scheduler, SHA-256 engine loader, `engines.json` registry, `WSGM` model store, Ed25519 quota signing, and calibrator.
- `deploy/` — `openwsg-acceld-prepare.sh`, `openwsg-acceld.service`, `openwsg-tmpfiles.conf`.
- `tests/` — ABI layout, model store, adversarial fuzzing, lease/control, EDF scheduler, real-process `seccomp` integration, and mock CPU/async-GPU engines.

Companion OpenWSG repositories (`v1.0.0`, `GPL-3.0-or-later`): **`openwsg/wpapi-sdk`**, **`openwsg/wpapi-plugin-template`**, **`openwsg/wpapi-marketplace`**.

## Contributing & Hardware Testing

This daemon is still under active development and has only been validated on a small set of Linux/WSL environments so far. PRs, real-server stress logs, CPU/GPU latency measurements, and deployment fixes are very welcome. Before opening a PR, please make sure `make -j4 test symbols`, ASan/UBSan, and TSan all pass.

## License

Licensed under **GPL-3.0-or-later**; see [LICENSE](LICENSE).

*Waves*, *SoundGrid*, *eMotion LV1*, and *SuperRack* are trademarks of Waves Audio Ltd. This project is independent and not affiliated with or endorsed by Waves Audio Ltd.

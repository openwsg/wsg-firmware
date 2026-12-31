# OpenWSG Acceld Firmware — v1.0.0 Verification Summary

This document summarizes the verification baseline for **`openwsg/wsg-firmware` `v1.0.0`** (`GPL-3.0-or-later`).

## ABI & Runtime Invariants

- **Pure-SHM v3** (`include/wsg_compute_abi.h`): `WSG_ABI_VERSION = 3`, `sizeof(WsgArena) = 6,557,696` bytes, `80` slots, `64 B` alignment, transparent `4 KiB` request / `16 KiB` reply payloads, `WSG_BACKEND_AUTO` GPU-first load-time routing, 56-bit generation + pin CAS fencing, and 500 ms claim lease reclamation.
- **Engine ABI v2** (`include/native/wsg_accel_engine_abi.h`): plugin-agnostic dynamic engine interface supporting synchronous CPU batch engines and asynchronous GPU engines (`submit_batch` / `poll_completed`), loaded through SHA-256-verified `engines.json` (`1..16` engines) and `mlock`-pinned `WSGM` v1 model packs.
- **Wire Parity**: `make wire ABI_DIR=<wpapi-sdk>/include/native` verifies byte-for-byte parity of all shared ABI headers and clean compilation under `-std=c11`, `-std=c++17`, and `-std=c++20` with `-Wall -Wextra -Werror -pedantic`.
- **Binary Symbol Floor**: `make symbols` verifies static C++ runtime & `libcrypto` linkage, limiting runtime `DT_NEEDED` strictly to `libc.so.6`, `libm.so.6`, and `ld-linux-x86-64.so.2`.
- **Real-Time Isolation**: `openwsg-acceld` enforces `SCHED_OTHER`, dedicated dispatcher/worker CPU pinning (`deploy/openwsg-acceld-prepare.sh` symmetric P-Core baseline), and Ed25519-signed `board_quota.json` cost-unit budgets.

## Standalone Verification Matrix

```sh
make -j4 test symbols
make -j4 test CXX=clang++ SANITIZE=address,undefined
make -j4 test CXX=clang++ SANITIZE=thread
```

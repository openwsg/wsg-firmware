#ifndef WSG_ACCEL_ENGINE_ABI_H
#define WSG_ACCEL_ENGINE_ABI_H

/* OpenWSG loadable accelerator engine C ABI v2.
 *
 * Keeps openwsg-acceld 100% plugin-agnostic and multi-engine / GPU-ready:
 * - Supports CPU, CUDA, ROCm, Vulkan, and ONNX Runtime backends.
 * - Advertises cost_units_per_lane for unified board compute-unit quotas.
 * - Supports both synchronous batching (run_mode_a / run_mode_b_batch) and
 *   non-blocking async GPU batching (submit_batch / poll_completed).
 * - Mode A payloads are completely transparent byte envelopes (Pure-SHM v3).
 */

#include <stddef.h>
#include <stdint.h>
#include "wsg_compute_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WSG_ACCEL_ENGINE_ABI_VERSION 2u
#define WSG_ACCEL_ENGINE_SYMBOL "wsg_accel_engine_v2"

enum {
    WSG_ACCEL_MODE_BIT_A = 1u << WSG_MODE_A,
    WSG_ACCEL_MODE_BIT_B = 1u << WSG_MODE_B
};

enum WsgAccelBackendKind {
    WSG_ENGINE_BACKEND_CPU    = 1u,
    WSG_ENGINE_BACKEND_CUDA   = 2u,
    WSG_ENGINE_BACKEND_ROCM   = 3u,
    WSG_ENGINE_BACKEND_VULKAN = 4u,
    WSG_ENGINE_BACKEND_ORT    = 5u
};

enum WsgAccelEngineCaps {
    WSG_ENGINE_CAP_ASYNC_SUBMIT = 1u << 0,
    WSG_ENGINE_CAP_GPU_DEVICE   = 1u << 1 /* Explicit GPU execution provider for hybrid runtimes (e.g. ORT) */
};

typedef struct WsgModelBlob {
    const char* name;    /* NUL-terminated logical blob name inside WSGM pack */
    const void* data;    /* 64-byte aligned, PROT_READ + mlocked for engine lifetime */
    size_t bytes;
} WsgModelBlob;

typedef struct WsgModelPackView {
    const char* sha256_hex;       /* 64-char lowercase hex digest of verified WSGM pack */
    const WsgModelBlob* blobs;    /* Verified blobs in directory order */
    size_t blob_count;
    size_t locked_bytes;
} WsgModelPackView;

typedef struct WsgAccelEngineConfig {
    uint32_t abi_version;         /* Must equal WSG_ACCEL_ENGINE_ABI_VERSION */
    uint32_t max_lanes;           /* Logical lane budget (1..64) */
    uint32_t workers;             /* Persistent worker thread count (1..8) */
    const int32_t* cpu_list;      /* Optional CPU affinity list (length 0 or `workers`) */
    uint32_t cpu_count;
    uint32_t device_index;        /* Optional GPU/accelerator device ordinal (0 default) */
    uint32_t reserved;
} WsgAccelEngineConfig;

typedef struct WsgModeBJob {
    int32_t lane_id;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t hop_frames;
    const float* in_hop;
    float* out_hop;
} WsgModeBJob;

typedef struct WsgBatchRequest {
    uint64_t job_tag;             /* Opaque scheduler tag echoed back on completion */
    int32_t lane_id;
    uint32_t mode;                /* WSG_MODE_A or WSG_MODE_B */
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t hop_frames;
    uint32_t reserved;
    const WsgRequest* mode_a_in;  /* Valid when mode == WSG_MODE_A */
    WsgReply* mode_a_out;         /* Valid when mode == WSG_MODE_A */
    const float* mode_b_in;       /* Valid when mode == WSG_MODE_B */
    float* mode_b_out;            /* Valid when mode == WSG_MODE_B */
} WsgBatchRequest;

typedef struct WsgBatchCompletion {
    uint64_t job_tag;
    int32_t lane_id;
    uint32_t status;              /* WsgReplyStatus (WSG_REPLY_OK on success) */
    uint64_t compute_ns;
} WsgBatchCompletion;

typedef struct WsgAccelEngineV2 {
    uint32_t abi_version;         /* WSG_ACCEL_ENGINE_ABI_VERSION */
    uint32_t struct_size;         /* sizeof(WsgAccelEngineV2) */
    const char* engine_id;        /* Stable non-empty identifier, e.g. "openwsg.example.cpu_avx2" */
    uint32_t backend_kind;        /* WsgAccelBackendKind (CPU/CUDA/ROCM/VULKAN/ORT) */
    uint32_t mode_mask;           /* Bitmask of WSG_ACCEL_MODE_BIT_A | WSG_ACCEL_MODE_BIT_B */
    uint32_t capabilities;        /* Bitmask of WsgAccelEngineCaps */
    uint32_t max_lanes;           /* Max logical lanes supported (1..64) */
    uint32_t cost_units_per_lane; /* Default compute units per lane (>= 1) */
    uint32_t min_hop_frames;      /* Minimum supported Mode-B hop (0 if Mode-A only) */
    uint32_t max_hop_frames;      /* Maximum supported Mode-B hop (0 if Mode-A only) */
    /* Optional host/ISA/GPU self-test; returns 0 on success, non-zero on failure. */
    int (*self_test)(char* err_buf, size_t err_cap);
    /* Create an engine bound to `model` (outlives instance). Returns NULL on error. */
    void* (*create)(const WsgModelPackView* model, const WsgAccelEngineConfig* cfg,
                    char* err_buf, size_t err_cap);
    void (*destroy)(void* inst);
    /* Synchronous Mode-A batch (optional if WSG_ENGINE_CAP_ASYNC_SUBMIT is set). */
    void (*run_mode_a)(void* inst, const int32_t* lane_ids, const WsgRequest* in_reqs,
                       WsgReply* out_replies, int32_t count);
    /* Synchronous Mode-B batch (optional if WSG_ENGINE_CAP_ASYNC_SUBMIT is set). */
    void (*run_mode_b_batch)(void* inst, const WsgModeBJob* jobs, int32_t count);
    /* Non-blocking async GPU/stream submission & completion polling (required when
     * WSG_ENGINE_CAP_ASYNC_SUBMIT is set; submit returns 0 on success). */
    int (*submit_batch)(void* inst, const WsgBatchRequest* jobs, int32_t count);
    int32_t (*poll_completed)(void* inst, WsgBatchCompletion* out, int32_t max_out);
    /* Reset per-lane recurrent/analysis state. */
    void (*reset_lane)(void* inst, int32_t lane_id);
    /* Critical-path network/compute time of the last batch (ns). */
    uint64_t (*inference_ns)(const void* inst);
    /* Cumulative CPU time of persistent worker threads only (ns). */
    uint64_t (*worker_cpu_ns)(const void* inst);
    /* Optional Mode-A calibration stimulus builder (checked via struct_size).
     * Populates out_req->payload and out_req->payload_bytes; returns 0 on success. */
    int (*build_calibration_request)(void* inst, int32_t lane_id, uint32_t hop_index,
                                     uint32_t sample_rate, uint32_t hop_frames,
                                     WsgRequest* out_req);
} WsgAccelEngineV2;

typedef const WsgAccelEngineV2* (*WsgAccelEngineEntryFn)(void);

#ifdef __cplusplus
}
#endif

#endif

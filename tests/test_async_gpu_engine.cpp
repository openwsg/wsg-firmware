// Non-blocking async GPU-style accelerator engine implementing `wsg_accel_engine_v2`.
// Exercises WSG_ENGINE_BACKEND_CUDA + WSG_ENGINE_CAP_ASYNC_SUBMIT (submit_batch + poll_completed),
// pinned memory staging, multi-unit cost accounting (cost_units_per_lane = 4), and Mode-B batching
// without blocking the openwsg-acceld dispatcher thread.
#include "native/wsg_accel_engine_abi.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace {

uint64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

void copy_err(char* dst, size_t cap, const char* msg) noexcept {
    if (!dst || !cap) return;
    std::snprintf(dst, cap, "%s", msg ? msg : "unknown error");
}

inline float sanitize_sample(float x) noexcept {
    uint32_t u;
    std::memcpy(&u, &x, 4);
    const uint32_t exp = u & 0x7f800000u;
    if (exp == 0u || exp == 0x7f800000u) return 0.f;
    return (x > 1.e6f || x < -1.e6f) ? 0.f : x;
}

struct AsyncGpuInstance {
    struct SlotFlight {
        bool in_flight = false;
        uint64_t tag = 0;
        int32_t lane = 0;
        uint32_t status = WSG_REPLY_OK;
        uint64_t ready_ns = 0;
        uint64_t compute_ns = 0;
    };
    SlotFlight flights[WSG_SLOTS]{};
    float scale = 0.5f;
    uint64_t latency_ns = 80'000;
    uint64_t last_ns = 0;

    int submit(const WsgBatchRequest* jobs, int32_t count) noexcept {
        if (!jobs || count <= 0 || count > WSG_SLOTS) return -1;
        const auto start = now_ns();
        for (int32_t i = 0; i < count; ++i) {
            const auto& j = jobs[i];
            int free_idx = -1;
            for (int k = 0; k < WSG_SLOTS; ++k) {
                if (!flights[k].in_flight) { free_idx = k; break; }
            }
            if (free_idx < 0) return -1;
            uint32_t status = WSG_REPLY_OK;
            bool hang_flight = false;
            if (j.mode == WSG_MODE_B) {
                if (!j.mode_b_in || !j.mode_b_out || !j.hop_frames) return -1;
                if (j.mode_b_in[0] == -777.0f) status = WSG_REPLY_ERROR;
                else if (j.mode_b_in[0] == -999.0f) hang_flight = true;
                for (uint32_t s = 0; s < j.hop_frames; ++s)
                    j.mode_b_out[s] = scale * sanitize_sample(j.mode_b_in[s]);
            } else if (j.mode == WSG_MODE_A) {
                if (!j.mode_a_in || !j.mode_a_out) return -1;
                const uint32_t bytes = j.mode_a_in->payload_bytes <= WSG_REQ_MAX_BYTES
                                       ? j.mode_a_in->payload_bytes : 0u;
                if (bytes) std::memcpy(j.mode_a_out->payload, j.mode_a_in->payload, bytes);
                j.mode_a_out->payload_bytes = bytes;
                j.mode_a_out->status = WSG_REPLY_OK;
            } else {
                return -1;
            }
            auto& f = flights[free_idx];
            f.in_flight = true;
            f.tag = j.job_tag;
            f.lane = j.lane_id;
            f.status = status;
            f.compute_ns = now_ns() - start;
            f.ready_ns = hang_flight ? UINT64_MAX : (start + latency_ns);
        }
        last_ns = now_ns() - start;
        return 0;
    }

    int32_t poll(WsgBatchCompletion* out, int32_t max_out) noexcept {
        if (!out || max_out <= 0) return 0;
        const auto now = now_ns();
        int32_t emitted = 0;
        for (int k = 0; k < WSG_SLOTS && emitted < max_out; ++k) {
            auto& f = flights[k];
            if (!f.in_flight || now < f.ready_ns) continue;
            out[emitted++] = {f.tag, f.lane, f.status, f.compute_ns};
            f.in_flight = false;
        }
        return emitted;
    }
};

int gpu_self_test(char*, size_t) { return 0; }

void* gpu_create(const WsgModelPackView* model, const WsgAccelEngineConfig* cfg,
                 char* err, size_t cap) {
    if (!model || !cfg || cfg->abi_version != WSG_ACCEL_ENGINE_ABI_VERSION) {
        copy_err(err, cap, "invalid async GPU engine create args");
        return nullptr;
    }
    auto* inst = new (std::nothrow) AsyncGpuInstance();
    if (!inst) { copy_err(err, cap, "oom"); return nullptr; }
    for (size_t i = 0; i < model->blob_count; ++i) {
        const auto& b = model->blobs[i];
        if (b.name && std::string_view(b.name) == "weights.bin" && b.bytes >= sizeof(float)) {
            float s = 0.5f;
            std::memcpy(&s, b.data, sizeof(float));
            if (std::isfinite(s) && s > 0.f && s <= 1.f) inst->scale = s;
        }
    }
    return inst;
}

void gpu_destroy(void* p) { delete static_cast<AsyncGpuInstance*>(p); }
int gpu_submit(void* p, const WsgBatchRequest* jobs, int32_t count) {
    return static_cast<AsyncGpuInstance*>(p)->submit(jobs, count);
}
int32_t gpu_poll(void* p, WsgBatchCompletion* out, int32_t max_out) {
    return static_cast<AsyncGpuInstance*>(p)->poll(out, max_out);
}
void gpu_reset(void*, int32_t) {}
uint64_t gpu_infer_ns(const void* p) { return static_cast<const AsyncGpuInstance*>(p)->last_ns; }
uint64_t gpu_cpu_ns(const void*) { return 0; }
int gpu_build_calibration_request(void*, int32_t lane_id, uint32_t hop_index,
                                  uint32_t sample_rate, uint32_t hop_frames, WsgRequest* out_req) {
    if (!out_req || !hop_frames) return -1;
    constexpr uint32_t kCustomBytes = 1552u;
    std::memset(out_req->payload, 0, kCustomBytes);
    const uint32_t tag[4] = {uint32_t(lane_id), hop_index, sample_rate, hop_frames};
    std::memcpy(out_req->payload, tag, sizeof(tag));
    out_req->payload_bytes = kCustomBytes;
    return 0;
}

const WsgAccelEngineV2 kAsyncGpuEngine = {
    WSG_ACCEL_ENGINE_ABI_VERSION,
    uint32_t(sizeof(WsgAccelEngineV2)),
    "openwsg.test.async_gpu",
    WSG_ENGINE_BACKEND_CUDA,
    WSG_ACCEL_MODE_BIT_A | WSG_ACCEL_MODE_BIT_B,
    WSG_ENGINE_CAP_ASYNC_SUBMIT,
    16u,
    4u,
    64u,
    512u,
    gpu_self_test,
    gpu_create,
    gpu_destroy,
    nullptr,
    nullptr,
    gpu_submit,
    gpu_poll,
    gpu_reset,
    gpu_infer_ns,
    gpu_cpu_ns,
    gpu_build_calibration_request,
};

} // namespace

extern "C" __attribute__((visibility("default")))
const WsgAccelEngineV2* wsg_accel_engine_v2(void) {
    return &kAsyncGpuEngine;
}

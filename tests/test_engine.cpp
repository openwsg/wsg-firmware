// Generic plugin-agnostic CPU test compute engine implementing `wsg_accel_engine_v2`.
// Exercises dynamic dlopen, Pure-SHM v3 transparent payloads, persistent pinned worker threads,
// deterministic stateful Mode-A targets (immune to split-hop batching), and batched Mode-B hops.
#include "native/wsg_accel_engine_abi.h"
#include "rt_client.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <string_view>
#include <sys/syscall.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

using Word = std::atomic<uint32_t>;

void wait_while(Word& word, uint32_t value) noexcept {
    while (word.load(std::memory_order_acquire) == value)
        syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, value, nullptr, nullptr, 0);
}

void wake_one(Word& word) noexcept {
    syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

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

struct Worker {
    mutable std::thread thread;
    alignas(64) Word ticket{};
    int items[64]{};
    int count{};
    uint64_t elapsed{};
};

struct TestEngineInstance {
    float scale = 0.5f;
    float lane_env[64]{};
    std::vector<Worker> workers;
    alignas(64) Word pending{};
    const int32_t* ids{};
    const WsgRequest* in{};
    WsgReply* out{};
    uint64_t last_ns{};

    TestEngineInstance(float s, uint32_t n_workers, const int32_t* cpus, uint32_t cpu_count)
        : scale(s), workers(n_workers) {
        for (uint32_t i = 0; i < n_workers; ++i) {
            Worker& w = workers[i];
            w.thread = std::thread([this, &w] { loop(w); });
            if (cpu_count == n_workers && cpus) {
                cpu_set_t mask;
                CPU_ZERO(&mask);
                CPU_SET(cpus[i], &mask);
                (void)pthread_setaffinity_np(w.thread.native_handle(), sizeof(mask), &mask);
            }
        }
    }

    ~TestEngineInstance() {
        for (auto& w : workers) {
            if (!w.thread.joinable()) continue;
            w.count = 0;
            w.ticket.fetch_add(1, std::memory_order_release);
            wake_one(w.ticket);
            w.thread.join();
        }
    }

    void process_lane(int32_t lane, const WsgRequest& req, WsgReply& rep) noexcept {
        using namespace wsg_ref_payload;
        if (req.payload_bytes != sizeof(ModeARequest)) {
            rep.status = WSG_REPLY_INVALID;
            rep.payload_bytes = 0;
            return;
        }
        ModeARequest body{};
        std::memcpy(&body, req.payload, sizeof(body));
        float energy = 0.f;
        for (uint32_t k = 0; k < kHop; ++k) energy += std::abs(sanitize_sample(body.audio[k]));
        const float avg = energy / float(kHop);
        const float env = 0.5f * lane_env[lane] + 0.5f * avg;
        lane_env[lane] = env;

        const float atten = std::clamp(1.f - scale * std::min(env * 4.f, 0.9f), 0.1f, 1.f);
        const float gr_db = 20.f * std::log10(atten);
        ModeAReply out_body{};
        out_body.amplitude = atten;
        out_body.gr_db = gr_db;
        for (uint32_t i = 0; i < kMeters; ++i) out_body.band_gr_db[i] = gr_db * 0.5f;
        for (uint32_t i = 0; i < kBands; ++i) {
            const float g = 0.05f + 0.02f * float(i);
            const float q = 2.0f;
            const float k = 1.f / q;
            const float a = 1.f / (1.f + g * (g + k));
            out_body.bands[i] = {a, g * a, g * g * a, 0.f, q};
        }
        std::memcpy(rep.payload, &out_body, sizeof(out_body));
        rep.payload_bytes = uint32_t(sizeof(out_body));
        rep.status = WSG_REPLY_OK;
    }

    void loop(Worker& w) noexcept {
        uint32_t seen = 0;
        for (;;) {
            wait_while(w.ticket, seen);
            seen = w.ticket.load(std::memory_order_acquire);
            if (!w.count) return;
            const auto t0 = now_ns();
            for (int i = 0; i < w.count; ++i) {
                const int idx = w.items[i];
                process_lane(ids[idx], in[idx], out[idx]);
            }
            w.elapsed = now_ns() - t0;
            if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1) wake_one(pending);
        }
    }

    void run_mode_a(const int32_t* lane_ids, const WsgRequest* reqs, WsgReply* reps, int32_t count) noexcept {
        last_ns = 0;
        if (count <= 0 || count > 64 || !lane_ids || !reqs || !reps) return;
        ids = lane_ids;
        in = reqs;
        out = reps;
        for (auto& w : workers) w.count = 0;
        int active_workers = 0;
        for (int32_t i = 0; i < count; ++i) {
            if (uint32_t(lane_ids[i]) >= 64u) continue;
            auto& w = workers[size_t(i) % workers.size()];
            if (w.count == 0) ++active_workers;
            w.items[w.count++] = i;
        }
        if (active_workers == 0) return;
        pending.store(uint32_t(active_workers), std::memory_order_relaxed);
        for (auto& w : workers) {
            if (w.count == 0) continue;
            w.ticket.fetch_add(1, std::memory_order_release);
            wake_one(w.ticket);
        }
        while (const auto left = pending.load(std::memory_order_acquire)) wait_while(pending, left);
        for (auto& w : workers) {
            if (w.count > 0) last_ns = std::max(last_ns, w.elapsed);
        }
    }
};

int engine_self_test(char*, size_t) { return 0; }

void* engine_create(const WsgModelPackView* model, const WsgAccelEngineConfig* cfg,
                    char* err, size_t cap) {
    if (!model || !cfg || cfg->abi_version != WSG_ACCEL_ENGINE_ABI_VERSION) {
        copy_err(err, cap, "invalid engine create args");
        return nullptr;
    }
    if (cfg->workers < 1 || cfg->workers > 8) {
        copy_err(err, cap, "workers out of range");
        return nullptr;
    }
    float scale = 0.5f;
    bool found_weights = false;
    for (size_t i = 0; i < model->blob_count; ++i) {
        const auto& b = model->blobs[i];
        if (b.name && std::string_view(b.name) == "weights.bin" && b.bytes >= sizeof(float)) {
            std::memcpy(&scale, b.data, sizeof(float));
            if (!std::isfinite(scale) || scale <= 0.f || scale > 1.f) scale = 0.5f;
            found_weights = true;
        }
    }
    if (!found_weights) {
        copy_err(err, cap, "missing weights.bin in test WSGM pack");
        return nullptr;
    }
    return new (std::nothrow) TestEngineInstance(scale, cfg->workers, cfg->cpu_list, cfg->cpu_count);
}

void engine_destroy(void* p) { delete static_cast<TestEngineInstance*>(p); }

void engine_run_a(void* p, const int32_t* ids, const WsgRequest* in, WsgReply* out, int32_t count) {
    static_cast<TestEngineInstance*>(p)->run_mode_a(ids, in, out, count);
}

void engine_run_b_batch(void* p, const WsgModeBJob* jobs, int32_t count) {
    auto* inst = static_cast<TestEngineInstance*>(p);
    const auto t0 = now_ns();
    for (int32_t j = 0; j < count; ++j) {
        const auto& job = jobs[j];
        for (uint32_t k = 0; k < job.hop_frames; ++k)
            job.out_hop[k] = inst->scale * sanitize_sample(job.in_hop[k]);
    }
    inst->last_ns = now_ns() - t0;
}

void engine_reset(void* p, int32_t lane) {
    if (uint32_t(lane) < 64u) static_cast<TestEngineInstance*>(p)->lane_env[lane] = 0.f;
}

uint64_t engine_infer_ns(const void* p) {
    return static_cast<const TestEngineInstance*>(p)->last_ns;
}

uint64_t engine_cpu_ns(const void* p) {
    const auto* inst = static_cast<const TestEngineInstance*>(p);
    uint64_t total = 0;
    for (const auto& w : inst->workers) {
        clockid_t cid;
        if (pthread_getcpuclockid(w.thread.native_handle(), &cid) == 0) {
            timespec ts{};
            if (clock_gettime(cid, &ts) == 0)
                total += uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
        }
    }
    return total;
}

const WsgAccelEngineV2 kEngineTable = {
    WSG_ACCEL_ENGINE_ABI_VERSION,
    uint32_t(sizeof(WsgAccelEngineV2)),
    "openwsg.test.generic_cpu",
    WSG_ENGINE_BACKEND_CPU,
    WSG_ACCEL_MODE_BIT_A | WSG_ACCEL_MODE_BIT_B,
    0u,
    64u,
    1u,
    64u,
    512u,
    engine_self_test,
    engine_create,
    engine_destroy,
    engine_run_a,
    engine_run_b_batch,
    nullptr,
    nullptr,
    engine_reset,
    engine_infer_ns,
    engine_cpu_ns,
    nullptr,
};

} // namespace

extern "C" __attribute__((visibility("default")))
const WsgAccelEngineV2* wsg_accel_engine_v2(void) {
    return &kEngineTable;
}

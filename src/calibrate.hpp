#pragma once
#include "edf_scheduler.hpp"
#include "quota_signature.hpp"
#include <cmath>
#include <cstring>
#include <future>
#include <immintrin.h>
#include <memory>
#include <numeric>
#include <sched.h>
#include <thread>
#include <vector>

namespace wsg {
inline constexpr uint64_t window_ns = 4'000'000;
inline constexpr int hops = 500;

struct Latencies {
    std::vector<uint64_t> ns;
    std::string report() {
        std::sort(ns.begin(), ns.end());
        auto mean = std::accumulate(ns.begin(), ns.end(), uint64_t(0)) / ns.size();
        auto percentile = [&](int p) { return ns[(p * ns.size() + 999) / 1000 - 1]; };
        return "{\"mean\":" + std::to_string(mean) + ",\"p99\":" + std::to_string(percentile(990)) +
               ",\"p999\":" + std::to_string(percentile(999)) + ",\"max\":" + std::to_string(ns.back()) + "}";
    }
};

struct Trial {
    Latencies rtt, compute, infer;
    int misses = 0, split = 0;
    bool passes() const {
        return !misses && *std::max_element(rtt.ns.begin(), rtt.ns.end()) < 7 * window_ns / 10;
    }
};

inline void pin_dispatcher(int core) {
    (void)prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
    if (core < 0) return;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core, &cpuset);
    if (sched_setaffinity(0, sizeof(cpuset), &cpuset)) throw std::runtime_error("dispatcher affinity");
}

struct ScopedTempArenaPath {
    std::string path;
    explicit ScopedTempArenaPath(uint32_t tag = 0)
        : path("/dev/shm/openwsg_cal_" + std::to_string(getpid()) + "_" + std::to_string(tag)) {
        (void)::unlink(path.c_str());
    }
    ~ScopedTempArenaPath() { (void)::unlink(path.c_str()); }
};

inline Trial benchmark(const std::string& path, EngineDispatch& disp, int width, int core) {
    const bool run_a = (disp.mode_mask() & WSG_ACCEL_MODE_BIT_A) != 0;
    constexpr uint32_t cal_l = 16u, cal_k = 64u, cal_block = 48u;
    uint32_t cal_hop = 192u;
    if (!run_a) {
        cal_hop = std::clamp<uint32_t>(192u, disp.min_hop_frames(),
                                       std::min<uint32_t>(disp.max_hop_frames(), WSG_RING / 4u));
    }
    const uint32_t cal_delay = cal_hop + 192u + cal_l + cal_k + cal_block;
    const uint32_t budget = uint32_t(width) * disp.cost_units();
    ArenaOwner owner(path, budget, WSG_BACKEND_CAP_BIT(disp.shm_backend()), 1u, 0600);
    auto& a = owner.get();
    EdfScheduler edf(a, disp);
    Trial t;
    auto slack = wsg_compute_causal_slack_samples(cal_delay, cal_hop, cal_l, cal_k, cal_block);
    if (slack <= 0 || uint64_t(slack) * 1'000'000'000 / 48'000 != window_ns)
        throw std::runtime_error("calibration budget and ABI differ");
    const auto sid = wsg_load(&a.header.session_id);
    const auto owner_id = uint64_t(getpid()) << 32;
    uint64_t generations[WSG_SLOTS]{};
    WsgSlotSpec spec{};
    spec.mode = run_a ? WSG_MODE_A : WSG_MODE_B;
    spec.backend = disp.shm_backend();
    spec.sample_rate = 48000u;
    spec.channels = 1u;
    spec.hop_frames = cal_hop;
    spec.delay_frames = cal_delay;
    spec.engine_id_hash = disp.engine_id_hash();
    spec.model_sha256_prefix = disp.model_sha256_prefix();
    for (int i = 0; i < width; ++i) {
        if (!wsg_claim_spec(&a, i, &spec, owner_id + i + 1, sid, &generations[i]))
            throw std::runtime_error("calibration claim");
    }
    auto pin = [&](int i) {
        if (!wsg_enter(&a, i, sid, generations[i], owner_id + i + 1))
            throw std::runtime_error("calibration lease revoked");
        return std::unique_ptr<WsgSlot, decltype(&wsg_leave)>(&a.slots[i], wsg_leave);
    };
    edf.step();
    for (int i = 0; i < width; ++i) {
        auto slot = pin(i);
        if (!wsg_move(&slot->ctrl, WSG_RESERVED, WSG_ACTIVE))
            throw std::runtime_error("calibration admission");
    }
    std::promise<void> ready;
    std::jthread dispatch([&](std::stop_token token) {
        try { pin_dispatcher(core); }
        catch (...) { ready.set_exception(std::current_exception()); return; }
        ready.set_value();
        serve(edf, a, [&] { return token.stop_requested(); });
    });
    ready.get_future().get();
    auto signals = std::make_unique<WsgRequest[]>(size_t(width));
    WsgReply result{};
    for (int hop = 1; hop <= hops + 32; ++hop) {
        if (run_a) {
            for (int i = 0; i < width; ++i) {
                auto& r = signals[size_t(i)];
                std::memset(&r, 0, sizeof(r));
                r.seq = uint64_t(hop);
                r.sample_rate = 48000u;
                r.channels = 1u;
                r.hop_frames = cal_hop;
                if (disp.has_calibration_builder()) {
                    if (disp.build_calibration_request(i, uint32_t(hop), 48000u, cal_hop, &r) != 0 ||
                        r.payload_bytes > WSG_REQ_MAX_BYTES)
                        throw std::runtime_error("engine build_calibration_request failed");
                    r.seq = uint64_t(hop);
                    r.sample_rate = 48000u;
                    if (!r.channels) r.channels = 1u;
                    r.hop_frames = cal_hop;
                } else {
                    const uint32_t hdr[2] = {100u, 300u};
                    std::memcpy(r.payload, hdr, sizeof(hdr));
                    float audio[192];
                    for (uint32_t k = 0; k < cal_hop; ++k)
                        audio[k] = .15f * std::sin((i + 12) * .003f * ((hop - 1) * cal_hop + k));
                    std::memcpy(r.payload + 8, audio, cal_hop * sizeof(float));
                    r.payload_bytes = uint32_t(8 + cal_hop * sizeof(float));
                }
            }
        }
        auto& h = a.header;
        auto batches = wsg_load(&h.batches);
        auto start = mono_ns();
        for (int i = 0; i < width; ++i) {
            auto slot = pin(i);
            auto& s = *slot;
            wsg_store(&s.ctrl.lease_cursor, uint64_t(hop + 1));
            if (run_a) {
                signals[size_t(i)].deadline_ns = start + window_ns;
                wsg_post(&s, &signals[size_t(i)]);
            } else {
                auto& st = s.stream;
                const uint64_t base = uint64_t(hop - 1) * uint64_t(cal_hop);
                if (hop == 1) wsg_store(&st.segment_gen, 1u);
                for (uint32_t k = 0; k < cal_hop; ++k)
                    st.in_ring[(base + k) % WSG_RING] =
                        .15f * std::sin((i + 12) * .003f * float(base + k));
                __atomic_store_n(&st.hop_deadlines[(base / cal_hop) % 16], start + window_ns, __ATOMIC_RELAXED);
                wsg_store(&st.deadline_ns, start + window_ns);
                wsg_store(&st.read_cursor, base);
                wsg_store(&st.in_cursor, base + cal_hop);
            }
        }
        for (int i = 0; i < width; ++i) {
            auto slot = pin(i);
            if (run_a) {
                while (!wsg_receive(slot.get(), &result)) {
                    if (mono_ns() - start > 1'000'000'000) throw std::runtime_error("calibration stalled");
                    _mm_pause();
                }
                if (!wsg_reply_envelope_valid(&result, sid, generations[i], owner_id + i + 1,
                                              uint64_t(hop), UINT64_MAX, WSG_REP_MAX_BYTES))
                    throw std::runtime_error("engine reply mismatch");
            } else {
                const uint64_t target = uint64_t(hop) * uint64_t(cal_hop);
                while (wsg_load(&slot->stream.wet_cursor) < target) {
                    if (wsg_load(&slot->stream.consumed_cursor) >= target &&
                        wsg_load(&slot->stream.wet_cursor) < target)
                        throw std::runtime_error("engine Mode-B calibration failed");
                    if (mono_ns() - start > 1'000'000'000) throw std::runtime_error("calibration stalled");
                    _mm_pause();
                }
                wsg_store(&slot->stream.read_cursor, target);
            }
        }
        uint64_t elapsed = mono_ns() - start;
        if (hop <= 32) continue;
        t.rtt.ns.push_back(elapsed);
        t.misses += elapsed > window_ns;
        if (wsg_load(&h.batches) - batches == 1 && wsg_load(&h.last_batch_width) == uint64_t(width)) {
            t.compute.ns.push_back(wsg_load(&h.last_compute_ns));
            t.infer.ns.push_back(wsg_load(&h.last_inference_ns));
        } else {
            t.split++;
        }
    }
    if (t.infer.ns.empty()) throw std::runtime_error("no full batches");
    return t;
}
} // namespace wsg

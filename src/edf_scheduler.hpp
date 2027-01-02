#pragma once
#include "arena.hpp"
#include "engine_loader.hpp"
#include <algorithm>
#include <cstring>
#include <immintrin.h>
#include <memory>
#include <span>
#include <sys/prctl.h>
#include <vector>

namespace wsg {
struct Job {
    uint64_t deadline;
    int slot, lane;
    uint32_t engine_idx, mode, hop_frames, sample_rate, channels;
    const WsgRequest* request = nullptr;
};

inline void finish(WsgArena& a, WsgSlot& s, uint64_t now, uint64_t deadline) {
    if (now > deadline) {
        __atomic_fetch_add(&s.ctrl.expired, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&a.header.expired, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&a.header.dispatched, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s.ctrl.completed, 1, __ATOMIC_RELEASE);
}

inline bool publish_wet(WsgArena& a, WsgSlot& s, uint64_t offset, uint32_t hop,
                        const float* wet, uint64_t deadline) {
    auto& t = s.stream;
    if (wsg_state(&s.ctrl) != WSG_ACTIVE) return false;
    for (uint32_t j = 0; j < hop; ++j) t.wet_ring[(offset + j) % WSG_RING] = wet[j];
    wsg_store(&t.consumed_cursor, offset + hop);
    finish(a, s, mono_ns(), deadline);
    wsg_store(&t.wet_cursor, offset + hop);
    return true;
}

struct Backend {
    virtual uint32_t shm_backend() const noexcept = 0;
    virtual uint32_t mode_mask() const noexcept = 0;
    virtual uint32_t max_lanes() const noexcept = 0;
    virtual uint32_t cost_units() const noexcept = 0;
    virtual uint64_t engine_id_hash() const noexcept = 0;
    virtual uint64_t model_sha256_prefix() const noexcept = 0;
    virtual uint32_t min_hop_frames() const noexcept { return 1u; }
    virtual uint32_t max_hop_frames() const noexcept { return WSG_RING / 2; }
    virtual void reset(int lane) = 0;
    virtual bool busy(int slot) const = 0;
    virtual void poll(WsgArena&, uint64_t) {}
    virtual void submit(WsgArena&, std::span<const Job>) = 0;
    virtual ~Backend() = default;
};

// Unified dispatcher for any loadable `wsg_accel_engine_v2` engine:
// - Synchronous engines execute batched `run_mode_a` / `run_mode_b_batch`.
// - Async engines (`WSG_ENGINE_CAP_ASYNC_SUBMIT`, e.g. CUDA/ROCm/Vulkan/ORT) stage
//   into pinned memory and drive non-blocking `submit_batch` / `poll_completed`.
class EngineDispatch final : public Backend {
    struct alignas(64) AsyncFlight {
        bool active = false;
        uint64_t tag = 0, offset = 0, deadline = 0, submitted_mono_ns = 0;
        uint64_t session = 0, generation = 0, epoch = 0, seq = 0;
        int slot = -1, lane = -1;
        uint32_t mode = 0, hop = 0;
        WsgRequest req{};
        WsgReply rep{};
        float dry[WSG_RING / 2]{};
        float wet[WSG_RING / 2]{};
    };

    DynamicEngineBackend& eng_;
    uint32_t max_lanes_;
    uint32_t cost_units_;
    uint64_t flight_timeout_ns_ = WSG_LEASE_NS;
    std::unique_ptr<WsgRequest[]> in_a_;
    std::unique_ptr<WsgReply[]> out_a_;
    std::unique_ptr<float[]> dry_b_;
    std::unique_ptr<float[]> wet_b_;
    std::unique_ptr<AsyncFlight[]> flights_;
    bool flights_locked_ = false;
    int32_t ids_[64]{};
    uint64_t last_seq_[64]{};
    uint64_t last_seg_gen_[64]{};
    uint64_t next_b_off_[64]{};
    uint64_t lane_resets_[64]{};
    bool has_b_off_[64]{};
    uint64_t next_tag_ = 1;

public:
    EngineDispatch(DynamicEngineBackend& eng, uint32_t max_lanes = 0, uint32_t cost_units = 0)
        : eng_(eng),
          max_lanes_(max_lanes ? std::min(max_lanes, eng.max_lanes()) : eng.max_lanes()),
          cost_units_(cost_units ? cost_units : eng.default_cost_units()) {
        if (eng_.is_async()) {
            flights_ = std::make_unique<AsyncFlight[]>(WSG_SLOTS);
            flights_locked_ = (mlock(flights_.get(), sizeof(AsyncFlight) * WSG_SLOTS) == 0);
        } else {
            if (eng_.mode_mask() & WSG_ACCEL_MODE_BIT_A) {
                in_a_ = std::make_unique<WsgRequest[]>(64);
                out_a_ = std::make_unique<WsgReply[]>(64);
            }
            if (eng_.mode_mask() & WSG_ACCEL_MODE_BIT_B) {
                dry_b_ = std::make_unique<float[]>(size_t(64) * (WSG_RING / 2));
                wet_b_ = std::make_unique<float[]>(size_t(64) * (WSG_RING / 2));
            }
        }
    }

    ~EngineDispatch() override {
        if (flights_ && flights_locked_)
            munlock(flights_.get(), sizeof(AsyncFlight) * WSG_SLOTS);
    }

    uint32_t shm_backend() const noexcept override { return eng_.shm_backend(); }
    uint32_t mode_mask() const noexcept override { return eng_.mode_mask(); }
    uint32_t max_lanes() const noexcept override { return max_lanes_; }
    uint32_t cost_units() const noexcept override { return cost_units_; }
    uint64_t engine_id_hash() const noexcept override { return eng_.engine_id_hash(); }
    uint64_t model_sha256_prefix() const noexcept override { return eng_.model_sha256_prefix(); }
    uint32_t min_hop_frames() const noexcept override { return eng_.min_hop_frames(); }
    uint32_t max_hop_frames() const noexcept override { return eng_.max_hop_frames(); }
    bool has_calibration_builder() const noexcept { return eng_.has_calibration_builder(); }
    int build_calibration_request(int32_t lane_id, uint32_t hop_index, uint32_t sample_rate,
                                  uint32_t hop_frames, WsgRequest* out_req) const {
        return eng_.build_calibration_request(lane_id, hop_index, sample_rate, hop_frames, out_req);
    }
    void set_flight_timeout_ns(uint64_t ns) noexcept { flight_timeout_ns_ = ns ? ns : WSG_LEASE_NS; }
    uint64_t lane_resets(int lane) const noexcept {
        return unsigned(lane) < 64u ? lane_resets_[lane] : 0u;
    }

    void reset(int lane) override {
        if (unsigned(lane) < 64u) {
            last_seq_[lane] = 0;
            last_seg_gen_[lane] = 0;
            next_b_off_[lane] = 0;
            has_b_off_[lane] = false;
            ++lane_resets_[lane];
        }
        eng_.reset(lane);
    }

    bool busy(int slot) const override {
        return flights_ && unsigned(slot) < WSG_SLOTS && flights_[slot].active;
    }

    void poll(WsgArena& a, uint64_t now) override {
        if (!flights_) return;
        WsgBatchCompletion done[WSG_SLOTS]{};
        const int32_t count = eng_.poll_completed(done, WSG_SLOTS);
        for (int32_t k = 0; k < count; ++k) {
            const auto& comp = done[k];
            AsyncFlight* match = nullptr;
            for (int i = 0; i < WSG_SLOTS; ++i) {
                if (flights_[i].active && flights_[i].tag == comp.job_tag) {
                    match = &flights_[i];
                    break;
                }
            }
            if (!match) continue;
            auto& s = a.slots[match->slot];
            const bool fenced =
                wsg_load(&a.header.session_id) == match->session &&
                wsg_load(&s.ctrl.session_id) == match->session &&
                wsg_generation(&s.ctrl) == match->generation &&
                wsg_load(&s.ctrl.binding_epoch) == match->epoch &&
                wsg_state(&s.ctrl) == WSG_ACTIVE;
            if (fenced) {
                if (match->mode == WSG_MODE_A) {
                    auto& r = match->rep;
                    r.session_id = match->session;
                    r.slot_generation = match->generation;
                    r.binding_epoch = match->epoch;
                    r.seq = match->seq;
                    r.finished_ns = now ? now : 1u;
                    r.status = comp.status;
                    finish(a, s, r.finished_ns, match->deadline);
                    if (comp.status == WSG_REPLY_OK &&
                        wsg_reply_envelope_valid(&r, r.session_id, r.slot_generation,
                                                 r.binding_epoch, r.seq, UINT64_MAX, WSG_REP_MAX_BYTES)) {
                        wsg_reply(&s, &r);
                    } else {
                        r.status = comp.status == WSG_REPLY_INVALID ? WSG_REPLY_INVALID : WSG_REPLY_ERROR;
                        r.payload_bytes = 0;
                        wsg_reply(&s, &r);
                    }
                } else if (comp.status == WSG_REPLY_OK) {
                    if (!publish_wet(a, s, match->offset, match->hop, match->wet, match->deadline))
                        reset(match->lane);
                } else {
                    /* Advance consumed_cursor without wet_cursor on Mode-B failure so the
                     * scheduler never re-submits a failing hop in a zero-sleep tight loop. */
                    reset(match->lane);
                    wsg_store(&s.stream.consumed_cursor, match->offset + match->hop);
                    finish(a, s, mono_ns(), match->deadline);
                }
            } else if (match->mode == WSG_MODE_B) {
                reset(match->lane);
            }
            match->active = false;
        }
        const uint64_t cur_mono = mono_ns();
        for (int i = 0; i < WSG_SLOTS; ++i) {
            auto& f = flights_[i];
            if (!f.active || !f.submitted_mono_ns || cur_mono <= f.submitted_mono_ns ||
                cur_mono - f.submitted_mono_ns < flight_timeout_ns_)
                continue;
            auto& s = a.slots[f.slot];
            const bool fenced =
                wsg_load(&a.header.session_id) == f.session &&
                wsg_load(&s.ctrl.session_id) == f.session &&
                wsg_generation(&s.ctrl) == f.generation &&
                wsg_load(&s.ctrl.binding_epoch) == f.epoch &&
                wsg_state(&s.ctrl) == WSG_ACTIVE;
            if (fenced) {
                if (f.mode == WSG_MODE_A) {
                    WsgReply err{};
                    err.session_id = f.session;
                    err.slot_generation = f.generation;
                    err.binding_epoch = f.epoch;
                    err.seq = f.seq;
                    err.finished_ns = now ? now : cur_mono;
                    err.status = WSG_REPLY_ERROR;
                    err.payload_bytes = 0;
                    finish(a, s, UINT64_MAX, 0);
                    wsg_reply(&s, &err);
                } else {
                    wsg_store(&s.stream.consumed_cursor, f.offset + f.hop);
                    finish(a, s, UINT64_MAX, 0);
                }
            }
            reset(f.lane);
            f.active = false;
        }
    }

    void submit(WsgArena& a, std::span<const Job> jobs) override {
        if (jobs.empty()) return;
        if (flights_) {
            WsgBatchRequest reqs[WSG_SLOTS]{};
            int32_t n = 0;
            const uint64_t sub_mono = mono_ns();
            for (const auto& j : jobs) {
                if (unsigned(j.slot) >= WSG_SLOTS || flights_[j.slot].active) continue;
                auto& s = a.slots[j.slot];
                if (wsg_state(&s.ctrl) != WSG_ACTIVE) continue;
                auto& f = flights_[j.slot];
                f.tag = next_tag_++;
                if (!next_tag_) next_tag_ = 1;
                f.slot = j.slot;
                f.lane = j.lane;
                f.mode = j.mode;
                f.deadline = j.deadline;
                f.submitted_mono_ns = sub_mono;
                f.session = wsg_load(&s.ctrl.session_id);
                f.generation = wsg_generation(&s.ctrl);
                f.epoch = wsg_load(&s.ctrl.binding_epoch);
                auto& br = reqs[n];
                br.job_tag = f.tag;
                br.lane_id = j.lane;
                br.mode = j.mode;
                br.sample_rate = j.sample_rate;
                br.channels = j.channels;
                br.hop_frames = j.hop_frames;
                if (j.mode == WSG_MODE_A) {
                    f.req = *j.request;
                    if (f.req.payload_bytes > WSG_REQ_MAX_BYTES) f.req.payload_bytes = WSG_REQ_MAX_BYTES;
                    std::memset(&f.rep, 0, sizeof(f.rep));
                    if (last_seq_[j.lane] && (f.req.seq <= last_seq_[j.lane] || f.req.seq - last_seq_[j.lane] != 1))
                        reset(j.lane);
                    last_seq_[j.lane] = f.req.seq;
                    f.seq = f.req.seq;
                    br.mode_a_in = &f.req;
                    br.mode_a_out = &f.rep;
                } else {
                    f.offset = wsg_load(&s.stream.consumed_cursor);
                    f.hop = j.hop_frames;
                    const uint64_t seg = wsg_load(&s.stream.segment_gen);
                    if (unsigned(j.lane) < 64u) {
                        if (has_b_off_[j.lane] && (f.offset != next_b_off_[j.lane] || seg != last_seg_gen_[j.lane]))
                            reset(j.lane);
                        has_b_off_[j.lane] = true;
                        last_seg_gen_[j.lane] = seg;
                        next_b_off_[j.lane] = f.offset + f.hop;
                    }
                    for (uint32_t k = 0; k < f.hop; ++k)
                        f.dry[k] = s.stream.in_ring[(f.offset + k) % WSG_RING];
                    br.mode_b_in = f.dry;
                    br.mode_b_out = f.wet;
                }
                f.active = true;
                ++n;
            }
            if (!n) return;
            const auto begin = mono_ns();
            if (eng_.submit_batch(reqs, n) != 0) {
                for (int32_t k = 0; k < n; ++k) {
                    for (int i = 0; i < WSG_SLOTS; ++i)
                        if (flights_[i].active && flights_[i].tag == reqs[k].job_tag)
                            flights_[i].active = false;
                }
                return;
            }
            wsg_store(&a.header.last_compute_ns, mono_ns() - begin);
            wsg_store(&a.header.last_inference_ns, eng_.inference_ns());
            wsg_store(&a.header.last_batch_width, uint64_t(n));
            __atomic_fetch_add(&a.header.batches, 1, __ATOMIC_RELEASE);
            return;
        }

        if (jobs.front().mode == WSG_MODE_B) {
            constexpr size_t stride = WSG_RING / 2;
            WsgModeBJob bjobs[64]{};
            int slots[64]{};
            uint64_t offsets[64]{};
            uint64_t deadlines[64]{};
            int32_t n = 0;
            for (const auto& j : jobs) {
                if (n >= 64) break;
                auto& s = a.slots[j.slot];
                if (wsg_state(&s.ctrl) != WSG_ACTIVE) continue;
                const uint64_t off = wsg_load(&s.stream.consumed_cursor);
                const uint64_t seg = wsg_load(&s.stream.segment_gen);
                if (unsigned(j.lane) < 64u) {
                    if (has_b_off_[j.lane] && (off != next_b_off_[j.lane] || seg != last_seg_gen_[j.lane]))
                        reset(j.lane);
                    has_b_off_[j.lane] = true;
                    last_seg_gen_[j.lane] = seg;
                    next_b_off_[j.lane] = off + j.hop_frames;
                }
                float* dry = dry_b_.get() + size_t(n) * stride;
                float* wet = wet_b_.get() + size_t(n) * stride;
                for (uint32_t k = 0; k < j.hop_frames; ++k)
                    dry[k] = s.stream.in_ring[(off + k) % WSG_RING];
                bjobs[n] = {j.lane, j.sample_rate, j.channels, j.hop_frames, dry, wet};
                slots[n] = j.slot;
                offsets[n] = off;
                deadlines[n] = j.deadline;
                ++n;
            }
            if (!n) return;
            const auto begin = mono_ns();
            eng_.run_mode_b_batch(bjobs, n);
            wsg_store(&a.header.last_compute_ns, mono_ns() - begin);
            wsg_store(&a.header.last_inference_ns, eng_.inference_ns());
            wsg_store(&a.header.last_batch_width, uint64_t(n));
            __atomic_fetch_add(&a.header.batches, 1, __ATOMIC_RELEASE);
            for (int32_t k = 0; k < n; ++k) {
                auto& s = a.slots[slots[k]];
                if (!publish_wet(a, s, offsets[k], bjobs[k].hop_frames, bjobs[k].out_hop, deadlines[k]))
                    reset(bjobs[k].lane_id);
            }
            return;
        }

        int32_t n = 0;
        int slots[64]{};
        for (const auto& j : jobs) {
            if (n >= 64) break;
            auto& s = a.slots[j.slot];
            if (wsg_state(&s.ctrl) != WSG_ACTIVE) continue;
            in_a_[n] = *j.request;
            if (in_a_[n].payload_bytes > WSG_REQ_MAX_BYTES) in_a_[n].payload_bytes = WSG_REQ_MAX_BYTES;
            std::memset(&out_a_[n], 0, sizeof(WsgReply));
            if (last_seq_[j.lane] && (in_a_[n].seq <= last_seq_[j.lane] || in_a_[n].seq - last_seq_[j.lane] != 1))
                reset(j.lane);
            last_seq_[j.lane] = in_a_[n].seq;
            slots[n] = j.slot;
            ids_[n++] = j.lane;
        }
        if (!n) return;
        const auto begin = mono_ns();
        eng_.run_mode_a(ids_, in_a_.get(), out_a_.get(), n);
        wsg_store(&a.header.last_compute_ns, mono_ns() - begin);
        wsg_store(&a.header.last_inference_ns, eng_.inference_ns());
        wsg_store(&a.header.last_batch_width, uint64_t(n));
        __atomic_fetch_add(&a.header.batches, 1, __ATOMIC_RELEASE);
        for (int32_t k = 0; k < n; ++k) {
            auto& s = a.slots[slots[k]];
            if (wsg_state(&s.ctrl) != WSG_ACTIVE) continue;
            auto& r = out_a_[k];
            r.session_id = wsg_load(&s.ctrl.session_id);
            r.slot_generation = wsg_generation(&s.ctrl);
            r.binding_epoch = wsg_load(&s.ctrl.binding_epoch);
            r.seq = in_a_[k].seq;
            r.finished_ns = mono_ns();
            if (!r.finished_ns) r.finished_ns = 1u;
            finish(a, s, r.finished_ns, in_a_[k].deadline_ns);
            if (r.status == WSG_REPLY_OK &&
                wsg_reply_envelope_valid(&r, r.session_id, r.slot_generation,
                                         r.binding_epoch, r.seq, UINT64_MAX, WSG_REP_MAX_BYTES)) {
                wsg_reply(&s, &r);
            } else {
                r.status = r.status == WSG_REPLY_INVALID ? WSG_REPLY_INVALID : WSG_REPLY_ERROR;
                r.payload_bytes = 0;
                wsg_reply(&s, &r);
            }
        }
    }
};

class EdfScheduler {
    struct Lease {
        uint64_t cursor = 0, changed = 0;
        int lane = -1;
        uint32_t engine_idx = 0, mode = 0, cost_units = 0;
        uint32_t sample_rate = 48000, channels = 1, hop_frames = 0;
        uint32_t req_front = 0;
    } leases_[WSG_SLOTS]{};

    WsgArena& a_;
    std::vector<Backend*> engines_;
    uint64_t used_lanes_[WSG_MAX_ENGINES]{};
    uint64_t waiting_eng_[WSG_MAX_ENGINES]{};
    std::unique_ptr<WsgRequest[]> staged_reqs_ = std::make_unique<WsgRequest[]>(WSG_SLOTS);
    uint32_t total_cost_units_ = 0;
    uint32_t used_cost_units_ = 0;
    uint32_t reserved_slots_ = 0;

    static uint32_t effective_cost_units(uint32_t base_units, uint32_t sample_rate, bool& rate_ok) noexcept {
        rate_ok = (sample_rate == 0u || (sample_rate >= 8000u && sample_rate <= 384000u));
        if (!rate_ok) return 0u;
        const uint32_t eff_rate = sample_rate ? sample_rate : 48000u;
        const uint32_t mult = eff_rate > 48000u ? (eff_rate + 47999u) / 48000u : 1u;
        const uint64_t scaled = uint64_t(base_units) * uint64_t(mult);
        if (scaled == 0u || scaled > UINT32_MAX) { rate_ok = false; return 0u; }
        return uint32_t(scaled);
    }

    static bool take_request_safe(WsgSlot& s, uint32_t& daemon_front, WsgRequest& out) noexcept {
        auto& m = s.mailbox;
        const uint32_t shm_front = __atomic_load_n(&m.req_front, __ATOMIC_RELAXED);
        auto middle = wsg_load(&m.req_middle);
        if (!(middle & WSG_DIRTY)) return false;
        if (daemon_front >= 3u || shm_front != daemon_front ||
            (middle & 3u) >= 3u || (middle & 3u) == daemon_front) {
            __atomic_compare_exchange_n(&m.req_middle, &middle, middle & ~uint32_t(WSG_DIRTY),
                                        false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            return false;
        }
        const uint32_t b = __atomic_exchange_n(&m.req_middle, daemon_front, __ATOMIC_ACQ_REL) & 3u;
        if (b >= 3u || b == daemon_front) return false;
        daemon_front = b;
        __atomic_store_n(&m.req_front, b, __ATOMIC_RELAXED);
        /* Single atomic-fenced copy out of writable SHM into daemon-private staging. */
        out = m.requests[b];
        return out.seq != 0u && out.payload_bytes <= WSG_REQ_MAX_BYTES;
    }

    int match_engine(const WsgControl& c, uint32_t& reject_out, uint32_t& scaled_units_out) const noexcept {
        bool id_matched = false;
        bool mode_backend_matched = false;
        bool saw_bad_spec = false;
        int best_gpu = -1, best_cpu = -1;
        uint32_t gpu_units = 0, cpu_units = 0;
        const uint32_t mode_bit = (c.mode == WSG_MODE_A) ? uint32_t(WSG_ACCEL_MODE_BIT_A) :
                                  (c.mode == WSG_MODE_B) ? uint32_t(WSG_ACCEL_MODE_BIT_B) : 0u;
        const bool is_auto = (c.backend == WSG_BACKEND_AUTO);
        const uint32_t req_rate = c.sample_rate;
        const uint32_t req_ch = c.channels;
        for (size_t i = 0; i < engines_.size(); ++i) {
            const auto* e = engines_[i];
            if (c.engine_id_hash && e->engine_id_hash() != c.engine_id_hash) continue;
            if (c.model_sha256_prefix && e->model_sha256_prefix() != c.model_sha256_prefix) continue;
            id_matched = true;
            if (!mode_bit || !(e->mode_mask() & mode_bit)) continue;
            if (!is_auto && e->shm_backend() != c.backend) continue;
            mode_backend_matched = true;
            bool rate_ok = true;
            const uint32_t units = effective_cost_units(e->cost_units(), req_rate, rate_ok);
            if (!rate_ok || req_ch > 64u) {
                saw_bad_spec = true;
                continue;
            }
            if (c.mode == WSG_MODE_B) {
                if (c.hop_frames == 0 || c.hop_frames < e->min_hop_frames() ||
                    c.hop_frames > e->max_hop_frames() || c.hop_frames > WSG_RING / 2) {
                    saw_bad_spec = true;
                    continue;
                }
            }
            const uint32_t used_count = uint32_t(__builtin_popcountll(used_lanes_[i]));
            const bool has_room = used_count < e->max_lanes() &&
                                  uint64_t(used_cost_units_) + uint64_t(units) <= uint64_t(total_cost_units_);
            if (!is_auto) {
                if (has_room) { scaled_units_out = units; return int(i); }
                continue;
            }
            if (!has_room) continue;
            if (e->shm_backend() == WSG_GPU && best_gpu < 0) { best_gpu = int(i); gpu_units = units; }
            else if (e->shm_backend() == WSG_CPU && best_cpu < 0) { best_cpu = int(i); cpu_units = units; }
        }
        if (best_gpu >= 0) { scaled_units_out = gpu_units; return best_gpu; }
        if (best_cpu >= 0) { scaled_units_out = cpu_units; return best_cpu; }
        if (saw_bad_spec) reject_out = WSG_BAD_SPEC;
        else reject_out = id_matched ? (mode_backend_matched ? WSG_NO_QUOTA : WSG_NO_BACKEND) : WSG_NO_ENGINE;
        return -1;
    }

    void decide(WsgControl& c, Lease& l) {
        uint32_t reject = WSG_NO_BACKEND;
        uint32_t units = 0;
        const int idx = match_engine(c, reject, units);
        if (idx < 0) {
            c.reject_reason = reject;
            wsg_move(&c, WSG_REQUESTED, WSG_REJECTED);
            return;
        }
        auto* eng = engines_[size_t(idx)];
        const uint32_t used_count = uint32_t(__builtin_popcountll(used_lanes_[idx]));
        if (used_count >= eng->max_lanes() ||
            uint64_t(used_cost_units_) + uint64_t(units) > uint64_t(total_cost_units_)) {
            c.reject_reason = WSG_NO_QUOTA;
            wsg_move(&c, WSG_REQUESTED, WSG_REJECTED);
            return;
        }
        const int lane = __builtin_ctzll(~used_lanes_[idx]);
        eng->reset(lane);
        c.backend = eng->shm_backend();
        c.cost_units = units;
        c.engine_slot = uint32_t(idx);
        if (wsg_move(&c, WSG_REQUESTED, WSG_RESERVED)) {
            l.lane = lane;
            l.engine_idx = uint32_t(idx);
            l.mode = c.mode;
            l.cost_units = units;
            l.sample_rate = c.sample_rate ? c.sample_rate : 48000u;
            l.channels = c.channels ? c.channels : 1u;
            l.hop_frames = c.hop_frames;
            l.req_front = 0;
            used_lanes_[idx] |= uint64_t(1) << lane;
            used_cost_units_ += units;
            ++reserved_slots_;
        }
    }

public:
    EdfScheduler(WsgArena& arena, std::vector<Backend*> engines)
        : a_(arena), engines_(std::move(engines)),
          total_cost_units_(a_.header.total_cost_units) {
        if (engines_.empty() || engines_.size() > WSG_MAX_ENGINES)
            throw std::runtime_error("scheduler requires 1..16 engines");
        for (const auto* e : engines_) {
            if (!e || e->max_lanes() == 0 || e->max_lanes() > 64 || e->cost_units() == 0)
                throw std::runtime_error("invalid engine descriptor");
        }
    }

    EdfScheduler(WsgArena& arena, Backend& single)
        : EdfScheduler(arena, std::vector<Backend*>{&single}) {}

    bool step(uint64_t now = mono_ns()) {
        auto& h = a_.header;
        heartbeat(h, now);
        for (auto* e : engines_) e->poll(a_, now);

        Job jobs[WSG_SLOTS];
        int requests[WSG_SLOTS];
        int active_eng[WSG_MAX_ENGINES]{};
        int cand_eng[WSG_MAX_ENGINES]{};
        int invalid_eng[WSG_MAX_ENGINES]{};
        int n = 0, active = 0, requested = 0;
        bool pending = false;

        for (int i = 0; i < WSG_SLOTS; ++i) {
            auto& s = a_.slots[i];
            auto& c = s.ctrl;
            auto& l = leases_[i];
            const auto gate = wsg_load(&c.gate);
            auto state = uint32_t(gate & WSG_STATE_MASK);
            if (state == WSG_FREE) continue;
            const auto cursor = wsg_load(&c.lease_cursor);
            if (state == WSG_REQUESTED || !l.changed || l.cursor != cursor) {
                l.cursor = cursor;
                l.changed = now;
            }
            const bool expired = now >= l.changed && now - l.changed >= WSG_LEASE_NS;
            const bool old = state != WSG_CLAIMING && wsg_load(&c.session_id) != wsg_load(&h.session_id);
            if (state < WSG_REVOKING && (expired || old)) {
                if (!wsg_gate_cas(&c, gate, (gate ^ state) | WSG_REVOKING)) continue;
                state = WSG_REVOKING;
                __atomic_fetch_add(&h.reaped, 1, __ATOMIC_RELAXED);
            }
            if (state == WSG_REVOKING) {
                if (l.lane >= 0 && engines_[l.engine_idx]->busy(i)) continue;
                if (wsg_load(&c.gate) & WSG_PIN) {
                    if (!expired) continue;
                    if (!drain_claim(c)) { l.changed = now; continue; }
                }
                if (!recycle(s) && wsg_load(&c.gate) != wsg_gate(WSG_GEN_MAX, WSG_REVOKING)) continue;
                if (l.lane >= 0) {
                    used_lanes_[l.engine_idx] &= ~(uint64_t(1) << l.lane);
                    used_cost_units_ -= l.cost_units;
                    --reserved_slots_;
                }
                l = {};
            } else if (state == WSG_REQUESTED) {
                if (wsg_claim_detail::is_claim_owner(cursor)) {
                    wsg_store(&c.lease_cursor, 1);
                    l.cursor = 1;
                }
                requests[requested++] = i;
            } else if (state == WSG_ACTIVE && l.lane >= 0) {
                ++active;
                ++active_eng[l.engine_idx];
                if (engines_[l.engine_idx]->busy(i)) { pending = true; continue; }
                uint64_t deadline = 0;
                if (l.mode == WSG_MODE_A) {
                    auto& m = s.mailbox;
                    const uint32_t shm_front = __atomic_load_n(&m.req_front, __ATOMIC_RELAXED);
                    auto middle = wsg_load(&m.req_middle);
                    if (!(middle & WSG_DIRTY)) continue;
                    if (l.req_front >= 3u || shm_front >= 3u || shm_front != l.req_front ||
                        (middle & 3u) >= 3u || (middle & 3u) == l.req_front) {
                        __atomic_compare_exchange_n(&m.req_middle, &middle, middle & ~uint32_t(WSG_DIRTY),
                                                    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
                        ++invalid_eng[l.engine_idx];
                        continue;
                    }
                } else {
                    auto& t = s.stream;
                    const uint32_t hop = l.hop_frames;
                    const uint64_t start = wsg_load(&t.consumed_cursor), end = wsg_load(&t.in_cursor);
                    const uint64_t read = wsg_load(&t.read_cursor);
                    if (!hop || end < start || end - start < hop || end - start > WSG_RING ||
                        start < read || start - read > WSG_RING - hop) continue;
                    deadline = __atomic_load_n(&t.hop_deadlines[(start / hop) % 16], __ATOMIC_RELAXED);
                }
                ++cand_eng[l.engine_idx];
                jobs[n++] = {deadline, i, l.lane, l.engine_idx, l.mode, l.hop_frames, l.sample_rate, l.channels, nullptr};
            }
        }
        for (int k = 0; k < requested; ++k) {
            const int i = requests[k];
            decide(a_.slots[i].ctrl, leases_[i]);
        }
        wsg_store(&h.active_slots, uint32_t(active));
        wsg_store(&h.reserved_slots, reserved_slots_);
        wsg_store(&h.used_cost_units, used_cost_units_);
        if (!n) {
            for (size_t e = 0; e < engines_.size(); ++e) waiting_eng_[e] = 0;
            return pending;
        }
        bool engine_ready[WSG_MAX_ENGINES]{};
        bool any_ready = false, any_waiting = false;
        for (size_t e = 0; e < engines_.size(); ++e) {
            if (!cand_eng[e]) { waiting_eng_[e] = 0; continue; }
            if (!waiting_eng_[e]) waiting_eng_[e] = now;
            if (cand_eng[e] + invalid_eng[e] >= active_eng[e] ||
                (now >= waiting_eng_[e] && now - waiting_eng_[e] >= 40000)) {
                engine_ready[e] = true;
                waiting_eng_[e] = 0;
                any_ready = true;
            } else {
                any_waiting = true;
            }
        }
        if (!any_ready) return true;
        int ready = 0;
        uint64_t eng_min_dl[WSG_MAX_ENGINES];
        std::fill_n(eng_min_dl, WSG_MAX_ENGINES, UINT64_MAX);
        uint64_t global_min_dl = UINT64_MAX;
        for (int i = 0; i < n; ++i) {
            auto j = jobs[i];
            if (!engine_ready[j.engine_idx]) continue;
            if (j.mode == WSG_MODE_A) {
                auto& dst = staged_reqs_[j.slot];
                if (!take_request_safe(a_.slots[j.slot], leases_[j.slot].req_front, dst)) continue;
                j.request = &dst;
                j.deadline = dst.deadline_ns;
                j.sample_rate = dst.sample_rate ? dst.sample_rate : j.sample_rate;
                j.channels = dst.channels ? dst.channels : j.channels;
                j.hop_frames = dst.hop_frames;
            }
            eng_min_dl[j.engine_idx] = std::min(eng_min_dl[j.engine_idx], j.deadline);
            global_min_dl = std::min(global_min_dl, j.deadline);
            jobs[ready++] = j;
        }
        if (!ready) return pending || any_waiting;
        n = ready;
        std::sort(jobs, jobs + n, [&](const Job& x, const Job& y) {
            if (x.engine_idx != y.engine_idx) {
                constexpr uint64_t kUrgencyWindowNs = 250'000ULL;
                const uint64_t wx = (x.deadline - global_min_dl) / kUrgencyWindowNs;
                const uint64_t wy = (y.deadline - global_min_dl) / kUrgencyWindowNs;
                if (wx != wy) return wx < wy;
                if (eng_min_dl[x.engine_idx] != eng_min_dl[y.engine_idx])
                    return eng_min_dl[x.engine_idx] < eng_min_dl[y.engine_idx];
                return x.engine_idx < y.engine_idx;
            }
            return x.deadline != y.deadline ? x.deadline < y.deadline : x.slot < y.slot;
        });
        for (int i = 0; i < n;) {
            int e = i + 1;
            while (e < n && jobs[e].engine_idx == jobs[i].engine_idx && jobs[e].mode == jobs[i].mode) ++e;
            engines_[jobs[i].engine_idx]->submit(a_, {jobs + i, size_t(e - i)});
            i = e;
        }
        return true;
    }
};

template<class Stop>
void serve(EdfScheduler& scheduler, WsgArena& arena, Stop stop) {
    (void)prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
    while (!stop()) {
        if (scheduler.step()) {
            _mm_pause();
            continue;
        }
        timespec delay{0, wsg_load(&arena.header.active_slots) ? 30000L : 1000000L};
        nanosleep(&delay, nullptr);
    }
}
} // namespace wsg

#pragma once
#include "arena.hpp"
#include "engine_loader.hpp"
#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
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

inline void publish_wet(WsgArena& a, WsgSlot& s, uint64_t offset, uint32_t hop,
                        const float* wet, uint64_t deadline) {
    auto& t = s.stream;
    if (wsg_state(&s.ctrl) != WSG_ACTIVE) return;
    for (uint32_t j = 0; j < hop; ++j) t.wet_ring[(offset + j) % WSG_RING] = wet[j];
    wsg_store(&t.consumed_cursor, offset + hop);
    finish(a, s, mono_ns(), deadline);
    wsg_store(&t.wet_cursor, offset + hop);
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
        uint64_t tag = 0, offset = 0, deadline = 0, session = 0, generation = 0, epoch = 0, seq = 0;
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
    std::unique_ptr<WsgRequest[]> in_a_;
    std::unique_ptr<WsgReply[]> out_a_;
    std::unique_ptr<float[]> dry_b_;
    std::unique_ptr<float[]> wet_b_;
    std::unique_ptr<AsyncFlight[]> flights_;
    bool flights_locked_ = false;
    int32_t ids_[64]{};
    uint64_t last_seq_[64]{};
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

    void reset(int lane) override {
        if (unsigned(lane) < 64u) last_seq_[lane] = 0;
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
            if (fenced && comp.status == WSG_REPLY_OK) {
                if (match->mode == WSG_MODE_A) {
                    auto& r = match->rep;
                    r.session_id = match->session;
                    r.slot_generation = match->generation;
                    r.binding_epoch = match->epoch;
                    r.seq = match->seq;
                    r.finished_ns = now;
                    r.status = comp.status;
                    finish(a, s, r.finished_ns, match->deadline);
                    if (wsg_reply_envelope_valid(&r, r.session_id, r.slot_generation,
                                                 r.binding_epoch, r.seq, UINT64_MAX, WSG_REP_MAX_BYTES))
                        wsg_reply(&s, &r);
                } else {
                    publish_wet(a, s, match->offset, match->hop, match->wet, match->deadline);
                }
            }
            match->active = false;
        }
    }

    void submit(WsgArena& a, std::span<const Job> jobs) override {
        if (jobs.empty()) return;
        if (flights_) {
            WsgBatchRequest reqs[WSG_SLOTS]{};
            int32_t n = 0;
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
                publish_wet(a, s, offsets[k], bjobs[k].hop_frames, bjobs[k].out_hop, deadlines[k]);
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
            finish(a, s, r.finished_ns, in_a_[k].deadline_ns);
            if (wsg_reply_envelope_valid(&r, r.session_id, r.slot_generation,
                                         r.binding_epoch, r.seq, UINT64_MAX, WSG_REP_MAX_BYTES))
                wsg_reply(&s, &r);
        }
    }
};

class EdfScheduler {
    struct Lease {
        uint64_t cursor = 0, changed = 0;
        int lane = -1;
        uint32_t engine_idx = 0, mode = 0, cost_units = 0;
        uint32_t sample_rate = 48000, channels = 1, hop_frames = 0;
    } leases_[WSG_SLOTS]{};

    WsgArena& a_;
    std::vector<Backend*> engines_;
    uint64_t used_lanes_[WSG_MAX_ENGINES]{};
    uint64_t waiting_ = 0;
    uint32_t total_cost_units_ = 0;
    uint32_t used_cost_units_ = 0;
    uint32_t reserved_slots_ = 0;

    int match_engine(const WsgControl& c, uint32_t& reject_out) const noexcept {
        bool id_matched = false;
        bool mode_backend_matched = false;
        bool saw_bad_spec = false;
        int best_gpu = -1, best_cpu = -1;
        const uint32_t mode_bit = (c.mode == WSG_MODE_A) ? uint32_t(WSG_ACCEL_MODE_BIT_A) :
                                  (c.mode == WSG_MODE_B) ? uint32_t(WSG_ACCEL_MODE_BIT_B) : 0u;
        const bool is_auto = (c.backend == WSG_BACKEND_AUTO);
        for (size_t i = 0; i < engines_.size(); ++i) {
            const auto* e = engines_[i];
            if (c.engine_id_hash && e->engine_id_hash() != c.engine_id_hash) continue;
            if (c.model_sha256_prefix && e->model_sha256_prefix() != c.model_sha256_prefix) continue;
            id_matched = true;
            if (!mode_bit || !(e->mode_mask() & mode_bit)) continue;
            if (!is_auto && e->shm_backend() != c.backend) continue;
            mode_backend_matched = true;
            if (c.mode == WSG_MODE_B) {
                if (c.hop_frames == 0 || c.hop_frames < e->min_hop_frames() ||
                    c.hop_frames > e->max_hop_frames() || c.hop_frames > WSG_RING / 2) {
                    saw_bad_spec = true;
                    continue;
                }
            }
            const uint32_t used_count = uint32_t(__builtin_popcountll(used_lanes_[i]));
            const bool has_room = used_count < e->max_lanes() &&
                                  used_cost_units_ + e->cost_units() <= total_cost_units_;
            if (!is_auto) {
                if (has_room) return int(i);
                continue;
            }
            if (!has_room) continue;
            if (e->shm_backend() == WSG_GPU && best_gpu < 0) best_gpu = int(i);
            else if (e->shm_backend() == WSG_CPU && best_cpu < 0) best_cpu = int(i);
        }
        if (best_gpu >= 0) return best_gpu;
        if (best_cpu >= 0) return best_cpu;
        if (saw_bad_spec) reject_out = WSG_BAD_SPEC;
        else reject_out = id_matched ? (mode_backend_matched ? WSG_NO_QUOTA : WSG_NO_BACKEND) : WSG_NO_ENGINE;
        return -1;
    }

    void decide(WsgControl& c, Lease& l) {
        uint32_t reject = WSG_NO_BACKEND;
        const int idx = match_engine(c, reject);
        if (idx < 0) {
            c.reject_reason = reject;
            wsg_move(&c, WSG_REQUESTED, WSG_REJECTED);
            return;
        }
        auto* eng = engines_[size_t(idx)];
        const uint32_t units = eng->cost_units();
        const uint32_t used_count = uint32_t(__builtin_popcountll(used_lanes_[idx]));
        if (used_count >= eng->max_lanes() || used_cost_units_ + units > total_cost_units_) {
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
        int n = 0, active = 0, invalid = 0, requested = 0;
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
                    if (l.lane >= 0 || !expired) continue;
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
                if (engines_[l.engine_idx]->busy(i)) { pending = true; continue; }
                uint64_t deadline = 0;
                if (l.mode == WSG_MODE_A) {
                    auto& m = s.mailbox;
                    auto middle = wsg_load(&m.req_middle);
                    if (!(middle & WSG_DIRTY)) continue;
                    if (m.req_front >= 3 || (middle & 3u) == 3u) {
                        __atomic_compare_exchange_n(&m.req_middle, &middle, middle & ~WSG_DIRTY,
                                                    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
                        ++invalid;
                        continue;
                    }
                } else {
                    auto& t = s.stream;
                    const uint32_t hop = l.hop_frames;
                    const uint64_t start = wsg_load(&t.consumed_cursor), end = wsg_load(&t.in_cursor);
                    const uint64_t read = wsg_load(&t.read_cursor);
                    if (!hop || end < start || end - start < hop || end - start > WSG_RING ||
                        start < read || start - read > WSG_RING - hop) continue;
                    deadline = t.hop_deadlines[(start / hop) % 16];
                }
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
        if (!n) { waiting_ = 0; return pending; }
        if (!waiting_) waiting_ = now;
        if (n + invalid < active && now - waiting_ < 40000) return true;
        waiting_ = 0;
        int ready = 0;
        for (int i = 0; i < n; ++i) {
            auto& j = jobs[i];
            if (j.mode == WSG_MODE_A) {
                j.request = wsg_acquire_request(&a_.slots[j.slot]);
                if (!j.request || !j.request->seq || j.request->payload_bytes > WSG_REQ_MAX_BYTES) continue;
                j.deadline = j.request->deadline_ns;
                j.sample_rate = j.request->sample_rate ? j.request->sample_rate : j.sample_rate;
                j.channels = j.request->channels ? j.request->channels : j.channels;
                j.hop_frames = j.request->hop_frames;
            }
            jobs[ready++] = j;
        }
        if (!ready) return pending;
        n = ready;
        std::sort(jobs, jobs + n, [](const Job& x, const Job& y) {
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
    while (!stop()) {
        if (scheduler.step()) continue;
        timespec delay{0, wsg_load(&arena.header.active_slots) ? 30000L : 1000000L};
        nanosleep(&delay, nullptr);
    }
}
} // namespace wsg

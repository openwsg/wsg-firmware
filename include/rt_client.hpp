#pragma once

#include "rt_claim.hpp"
#include "native/wsg_bypass.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unistd.h>
#include <xmmintrin.h>

namespace wsg_ref_payload {
constexpr uint32_t kHop = 192u;
constexpr uint32_t kDelay = 512u;
constexpr uint32_t kLookahead = 16u;
constexpr uint32_t kFade = 64u;
constexpr uint32_t kMaxBlock = (kDelay - kHop - kLookahead - kFade + 1u) / 2u;
constexpr uint32_t kBands = 16u;
constexpr uint32_t kMeters = 32u;

struct ModeARequest {
    uint32_t p0, p1;
    float audio[kHop];
};
struct BandTarget {
    float a, b, c, mix, q;
};
struct ModeAReply {
    float gr_db, amplitude;
    float band_gr_db[kMeters];
    BandTarget bands[kBands];
};
static_assert(sizeof(ModeARequest) <= WSG_REQ_MAX_BYTES);
static_assert(sizeof(ModeAReply) <= WSG_REP_MAX_BYTES);

inline bool valid_reply_payload(const ModeAReply& r) noexcept {
    if (!wsg_between(r.gr_db, -30.01f, 0.f) || !wsg_between(r.amplitude, 0.f, 1.001f)) return false;
    for (unsigned i = 0; i < kMeters; ++i)
        if (!wsg_between(r.band_gr_db[i], -30.01f, 0.f)) return false;
    for (unsigned i = 0; i < kBands; ++i) {
        const auto& t = r.bands[i];
        if (!wsg_between(t.a, 0.f, 1.f) || !wsg_between(t.b, 0.f, 1.f) ||
            !wsg_between(t.c, 0.f, 1.f) || !wsg_between(t.mix, -512.f, 512.f) ||
            !wsg_between(t.q, .1f, 64.f)) return false;
        const double a = t.a, b = t.b, c = t.c, d = b * b - a * c;
        if (a <= 0 || b <= 0 || c <= 0 || d < -1e-6 || d > 1e-6 ||
            a + d <= 0 || c + d <= 0 || a + c + 2 * d >= 1) return false;
    }
    return true;
}
} // namespace wsg_ref_payload

// Reference mono Pure-SHM v3 real-time client for firmware verification.
// Live Lock: mode, delay, engine, and backend are immutable; backend 0 means Off.
class RtClient {
public:
    enum class Pause { Mute, Bypass, Standby };
    int index = -1;
    uint64_t session = 0, generation = 0, epoch = 0;

    explicit RtClient(WsgArena* a, uint32_t mode = WSG_MODE_A,
                      uint32_t backend = WSG_CPU,
                      uint64_t engine_hash = 0,
                      uint64_t model_prefix = 0,
                      uint32_t hop_frames = wsg_ref_payload::kHop,
                      uint32_t delay_frames = wsg_ref_payload::kDelay) noexcept
        : arena_(a), mode_(mode), backend_(backend),
          engine_hash_(engine_hash), model_prefix_(model_prefix),
          hop_frames_(hop_frames), delay_frames_(delay_frames),
          pid_(getpid()), owner_(wsg_claim_detail::owner_token(pid_)) {
        static_assert(WSG_RING > wsg_ref_payload::kDelay && !(WSG_RING & (WSG_RING - 1)));
        wsg_bypass_line_init(&line_, 1, delay_frames_, history_, WSG_RING);
    }
    RtClient(const RtClient&) = delete;
    RtClient& operator=(const RtClient&) = delete;

    bool valid() const noexcept {
        if (!arena_ || unsigned(index) >= WSG_SLOTS || !wsg_compatible(&arena_->header)) return false;
        const auto& c = arena_->slots[index].ctrl;
        const auto st = wsg_state(&c);
        return st != WSG_REVOKING && st != WSG_CLAIMING && st != WSG_FREE &&
               wsg_load(&arena_->header.session_id) == session &&
               wsg_load(&c.session_id) == session && wsg_generation(&c) == generation &&
               wsg_load(&c.binding_epoch) == epoch;
    }
    bool ready() const noexcept {
        return healthy_ && !paused_ && !locked_ && valid() &&
               wsg_state(&arena_->slots[index].ctrl) == WSG_ACTIVE;
    }
    bool locked() const noexcept { return locked_; }
    bool rejected() const noexcept { return rejected_; }
    uint32_t reject_reason() const noexcept { return reject_reason_; }
    bool armed() const noexcept { return armed_; }
    bool held() const noexcept { return armed_ && !paused_ && (fault_ || !ready()); }
    bool dry() const noexcept {
        return mode_ == WSG_MODE_B ? wet_mix_ == 0 : !armed_ || bypass_mix_ == 0;
    }
    float gain() const noexcept { return gain_; }
    float gr_db() const noexcept { return gr_; }

    uint64_t eq_fingerprint() const noexcept {
        uint64_t h = 14695981039346656037ull;
        auto add = [&h](float x) {
            uint32_t bits;
            std::memcpy(&bits, &x, sizeof bits);
            h = (h ^ bits) * 1099511628211ull;
        };
        add(gain_);
        for (const auto& z : bank_) {
            add(z.a); add(z.b); add(z.c); add(z.mix);
        }
        return h;
    }

    void tick(uint64_t now_ns) noexcept {
        if (!arena_ || released_ || !backend_) return;
        now_ = now_ns;
        const auto& h = arena_->header;
        if (!wsg_compatible(&h)) { healthy_ = false; freeze(); return; }
        const auto id = wsg_load(&h.session_id);
        const auto beat = wsg_load(&h.heartbeat_mono_ns);
        const auto since = wsg_load(&h.healthy_since_ns);
        if (!id || id < session || id != wsg_load(&h.session_id) || !beat || !since ||
            beat < since || (beat > now_ns ? beat - now_ns : now_ns - beat) > WSG_STALE_NS) {
            if (healthy_ && session == id) outage();
            healthy_ = false;
            freeze();
            return;
        }
        if (id != session) {
            restarting_ = session != 0;
            session = id;
            index = -1;
            generation = epoch = last_seq_ = 0;
            input_ = processed_ = ready_ = read_ = 0;
            healthy_ = tried_ = false;
            freeze();
        }
        if (!tried_) {
            if (restarting_ && (beat - since < WSG_HEALTH_NS || now_ns < since ||
                                now_ns - since < WSG_HEALTH_NS)) return;
            locked_ = outage_ = rejected_ = false;
            reject_reason_ = WSG_OK;
            timeout_count_ = 0;
            tried_ = true;
            epoch = wsg_claim_detail::allocate_epoch(pid_, next_epoch_);
            if (!epoch) return;
            WsgSlotSpec spec{};
            spec.mode = mode_;
            spec.backend = backend_;
            spec.sample_rate = 48000u;
            spec.channels = 1u;
            spec.hop_frames = hop_frames_;
            spec.delay_frames = delay_frames_;
            spec.engine_id_hash = engine_hash_;
            spec.model_sha256_prefix = model_prefix_;
            for (int i = 0; i < WSG_SLOTS; ++i) {
                if (!wsg_claim_detail::claim_slot(*arena_, i, spec, owner_, epoch,
                                                  session, generation))
                    continue;
                index = i;
                break;
            }
        }
        healthy_ = true;
        if (unsigned(index) >= WSG_SLOTS || wsg_state(&arena_->slots[index].ctrl) == WSG_REQUESTED) return;
        Pin p(*this);
        if (!p.slot) { freeze(); return; }
        auto& c = p.slot->ctrl;
        if (wsg_state(&c) == WSG_REJECTED) {
            rejected_ = true;
            reject_reason_ = c.reject_reason;
            wsg_revoke(&c);
            p.leave();
            index = -1;
            freeze();
            return;
        }
        wsg_store(&c.lease_cursor, wsg_load(&c.lease_cursor) + 1);
        if (wsg_state(&c) == WSG_RESERVED)
            wsg_move(&c, WSG_RESERVED, WSG_ACTIVE);
        sync_pause(c);
    }

    void suspend(bool on, Pause kind = Pause::Mute) noexcept {
        paused_ = on;
        pause_kind_ = kind;
        if (on) freeze();
        Pin p(*this);
        if (p.slot) sync_pause(p.slot->ctrl);
    }

    void release() noexcept {
        if (valid()) {
            auto& c = arena_->slots[index].ctrl;
            wsg_gate_cas(&c, wsg_gate(generation, WSG_REQUESTED), wsg_gate(generation, WSG_REVOKING));
        }
        Pin p(*this);
        if (p.slot) {
            auto& c = p.slot->ctrl;
            const auto st = wsg_state(&c);
            if (st != WSG_REVOKING) wsg_move(&c, st, WSG_REVOKING);
        }
        index = -1;
        released_ = true;
        freeze();
    }

    void timeout(uint64_t now_ns) noexcept {
        freeze();
        if (locked_) return;
        if (timeout_count_ == 2) {
            if (now_ns - timeouts_[0] <= 1'000'000'000) locked_ = true;
            timeouts_[0] = timeouts_[1];
            timeout_count_ = 1;
        }
        timeouts_[timeout_count_++] = now_ns;
    }

    bool post(const float* samples, uint64_t seq, uint64_t deadline_ns) noexcept {
        using namespace wsg_ref_payload;
        if (mode_ != WSG_MODE_A || !samples || seq <= last_seq_ || deadline_ns < now_ ||
            !ready()) return false;
        WsgRequest r{};
        r.seq = seq;
        r.deadline_ns = deadline_ns;
        r.sample_rate = 48000u;
        r.channels = 1u;
        r.hop_frames = kHop;
        ModeARequest body{100u, 300u, {}};
        for (uint32_t i = 0; i < kHop; ++i) body.audio[i] = clean(samples[i]);
        std::memcpy(r.payload, &body, sizeof(body));
        r.payload_bytes = uint32_t(sizeof(body));
        Pin p(*this);
        if (!p.active()) { freeze(); return false; }
        wsg_post(p.slot, &r);
        last_seq_ = seq;
        posted_ = now_;
        deadline_ = deadline_ns;
        pending_ = true;
        return true;
    }

    bool receive(WsgReply& r) noexcept {
        using namespace wsg_ref_payload;
        if (mode_ != WSG_MODE_A || !pending_ || !ready()) return false;
        Pin p(*this);
        if (!p.active()) { freeze(); return false; }
        if (now_ > deadline_) { outage(); return false; }
        WsgReply candidate;
        if (!wsg_receive(p.slot, &candidate)) return false;
        if (!wsg_reply_envelope_valid(&candidate, session, generation, epoch, last_seq_,
                                      deadline_, sizeof(ModeAReply)) ||
            candidate.payload_bytes != sizeof(ModeAReply) ||
            candidate.finished_ns < posted_ || !valid() || !p.active()) {
            freeze();
            return false;
        }
        ModeAReply body{};
        std::memcpy(&body, candidate.payload, sizeof(body));
        if (!valid_reply_payload(body)) {
            freeze();
            return false;
        }
        pending_ = false;
        r = candidate;
        const bool consecutive = last_good_ && r.seq - 1 == last_good_;
        last_good_ = r.seq;
        if ((restarting_ || (armed_ && fault_)) && !consecutive) return true;
        restarting_ = fault_ = outage_ = false;
        for (uint32_t i = 0; i < kBands; ++i) {
            auto& z = bank_[i];
            const auto& t = body.bands[i];
            if (!armed_) { z.a = t.a; z.b = t.b; z.c = t.c; }
            const float k = std::min(1.f, .1f * t.q) / float(kHop);
            z.da = (t.a - z.a) * k;
            z.db = (t.b - z.b) * k;
            z.dc = (t.c - z.c) * k;
            z.dm = (t.mix - z.mix) * k;
        }
        gain_step_ = (body.amplitude - gain_) * (.8f / float(kHop));
        gr_ = body.gr_db;
        left_ = kHop;
        armed_ = true;
        return true;
    }

    void render(float* data, unsigned frames) noexcept {
        using namespace wsg_ref_payload;
        if (!data || frames > WSG_MAX_FRAMES || mode_ != WSG_MODE_A) return;
        if (armed_ && !ready()) freeze();
        const auto saved = _mm_getcsr();
        _mm_setcsr(saved | 0x8040u);
        while (frames) {
            const auto n = std::min(frames, left_ ? left_ : unsigned(kHop));
            float dry[kHop];
            for (unsigned i = 0; i < n; ++i) dry[i] = data[i] = clean(data[i]);
            if (armed_) {
                if (left_) cascade<true>(data, n);
                else cascade<false>(data, n);
            }
            for (unsigned i = 0; i < n; ++i) {
                if (paused_ && !muted() && bypass_mix_) --bypass_mix_;
                if ((!paused_ || muted()) && bypass_mix_ < kHop) ++bypass_mix_;
                if (muted()) data[i] = 0.f;
                else if (bypass_mix_ == 0) data[i] = dry[i];
                else if (bypass_mix_ < kHop)
                    data[i] = dry[i] + (data[i] - dry[i]) * (float(bypass_mix_) / float(kHop));
            }
            frames -= n;
            data += n;
        }
        _mm_setcsr(saved);
    }

    bool stream(const float* in, float* out, unsigned frames, uint64_t deadline_ns) noexcept {
        using namespace wsg_ref_payload;
        if (!out || !frames || frames > WSG_MAX_FRAMES) return false;
        if (!in || mode_ != WSG_MODE_B) { std::fill_n(out, frames, 0.f); return false; }
        float wet[kMaxBlock + kFade];
        unsigned first = frames;
        const bool eligible = frames <= kMaxBlock && ready() &&
            wsg_compute_phase_floor(delay_frames_, hop_frames_, kLookahead, kFade, kMaxBlock) > 0;
        const bool submitted = eligible && exchange(in, frames, deadline_ns, wet, first);
        if (!submitted) {
            if (eligible) outage();
            else freeze();
        }
        for (unsigned start = 0; start < frames;) {
            const auto n = std::min<unsigned>(delay_frames_, frames - start);
            for (unsigned j = 0; j < n; ++j) {
                const auto i = start + j;
                const float dry = line_.cursor < delay_frames_ ? 0.f :
                    history_[(line_.cursor - delay_frames_) & line_.ring_mask];
                float y = dry;
                if (i < kMaxBlock && i >= first) {
                    if (wet_mix_ < kFade) ++wet_mix_;
                    y = wet[i];
                } else if (wet_mix_) {
                    --wet_mix_;
                    y = tail_[tail_pos_++];
                }
                const float g = float(wet_mix_) / float(kFade);
                const float mix[WSG_BYPASS_MAX_MAIN_CHANNELS] = {dry * (1.f - g) + y * g};
                wsg_bypass_line_step(&line_, in + i, muted(), paused_ && !wet_mix_,
                                     wet_mix_ != 0, mix, out + i);
            }
            start += n;
        }
        if (frames <= kMaxBlock && first < frames) {
            std::copy_n(wet + frames, kFade, tail_);
            tail_pos_ = 0;
        }
        return submitted;
    }

private:
    struct Pin {
        WsgSlot* slot;
        explicit Pin(RtClient& c) noexcept
            : slot(c.valid() && wsg_enter(c.arena_, c.index, c.session, c.generation, c.epoch)
                   ? &c.arena_->slots[c.index] : nullptr) {}
        ~Pin() { leave(); }
        void leave() noexcept { if (slot) { wsg_leave(slot); slot = nullptr; } }
        bool active() const noexcept { return slot && wsg_state(&slot->ctrl) == WSG_ACTIVE; }
    };

    void sync_pause(WsgControl& c) const noexcept {
        if (paused_ || locked_) wsg_move(&c, WSG_ACTIVE, WSG_SUSPENDED);
        else if (wsg_state(&c) == WSG_SUSPENDED)
            wsg_move(&c, WSG_SUSPENDED, WSG_ACTIVE);
    }
    bool muted() const noexcept { return paused_ && pause_kind_ == Pause::Mute; }

    void freeze() noexcept {
        fault_ = true;
        pending_ = contiguous_ = false;
        last_good_ = left_ = 0;
    }

    void outage() noexcept {
        if (!outage_) timeout(now_);
        else freeze();
        outage_ = true;
    }

    bool exchange(const float* in, unsigned frames, uint64_t deadline_ns,
                  float* wet, unsigned& first) noexcept {
        using namespace wsg_ref_payload;
        Pin p(*this);
        if (!p.active() || deadline_ns < now_) return false;
        auto& s = p.slot->stream;
        const auto base = wsg_load(&s.in_cursor);
        const auto done = wsg_load(&s.wet_cursor);
        const auto processed = wsg_load(&s.consumed_cursor);
        const auto read = wsg_load(&s.read_cursor);
        if (base != input_ || read != read_ || done < ready_ || processed < processed_ ||
            read > done || done > processed || processed > base ||
            processed - read > WSG_RING || base - processed > WSG_RING - frames ||
            base > UINT64_MAX - frames) return false;
        const auto end = base + frames;
        const auto segment = contiguous_ ? segment_ : base;
        const auto elapsed = end - segment;
        auto next_read = std::min(done, segment);
        auto next_first = frames;
        if (elapsed > delay_frames_ + kFade) {
            const auto stop = end - delay_frames_;
            const auto count = unsigned(std::min<uint64_t>(frames, elapsed - delay_frames_ - kFade));
            const auto start = stop - count;
            if (read > start - kFade ||
                !wsg_copy_wet(s.wet_ring, base, processed, done, start, ready_, count,
                              kFade, wet + (frames - count))) return false;
            next_read = stop - kFade;
            const auto partial = (hop_frames_ - segment % hop_frames_) % hop_frames_;
            if ((!restarting_ && !fault_) || stop - segment >= partial + 2 * hop_frames_)
                next_first = frames - count;
        }
        if (next_read < read || next_read > done || !valid() || !p.active()) return false;
        if (!contiguous_) {
            if (!++segment_gen_) ++segment_gen_;
            wsg_store(&s.segment_gen, segment_gen_);
        }
        for (unsigned i = 0; i < frames; ++i)
            s.in_ring[(base + i) % WSG_RING] = clean(in[i]);
        for (auto hop = base / hop_frames_; hop < end / hop_frames_; ++hop)
            __atomic_store_n(&s.hop_deadlines[hop % 16], deadline_ns, __ATOMIC_RELAXED);
        wsg_store(&s.deadline_ns, deadline_ns);
        wsg_store(&s.read_cursor, next_read);
        wsg_store(&s.in_cursor, end);
        first = next_first;
        if (first < frames) restarting_ = fault_ = outage_ = false;
        contiguous_ = true;
        segment_ = segment;
        input_ = end;
        processed_ = processed;
        ready_ = done;
        read_ = next_read;
        return true;
    }

    static float clean(float x) noexcept { return wsg_bypass_sanitize_finite(x); }

    template<bool Ramp>
    void cascade(float* data, unsigned n) noexcept {
        for (auto& z : bank_) {
            float a = z.a, b = z.b, c = z.c, m = z.mix;
            float p = z.p, q = z.q;
            for (unsigned i = 0; i < n; ++i) {
                if constexpr (Ramp) {
                    a += z.da; b += z.db; c += z.dc; m += z.dm;
                }
                const float u = data[i] - q;
                const float v = std::fma(b, u, a * p);
                const float w = std::fma(c, u, std::fma(b, p, q));
                p = std::fma(2.f, v, -p);
                q = std::fma(2.f, w, -q);
                data[i] = std::fma(m, v, data[i]);
            }
            z.p = clean(p);
            z.q = clean(q);
            if constexpr (Ramp) {
                z.a = a; z.b = b; z.c = c; z.mix = m;
            }
        }
        for (unsigned i = 0; i < n; ++i) {
            if constexpr (Ramp) gain_ += gain_step_;
            data[i] = clean(data[i] * gain_);
        }
        if constexpr (Ramp) left_ -= n;
    }

    inline static std::atomic<uint64_t> next_epoch_{1};
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    WsgArena* const arena_;
    const uint32_t mode_, backend_;
    const uint64_t engine_hash_, model_prefix_;
    const uint32_t hop_frames_, delay_frames_;
    const pid_t pid_;
    const uint64_t owner_;
    uint64_t now_{}, timeouts_[2]{};
    unsigned timeout_count_{};
    bool healthy_{}, restarting_{}, released_{}, tried_{}, locked_{}, paused_{}, outage_{};
    bool rejected_{};
    uint32_t reject_reason_{WSG_OK};
    Pause pause_kind_ = Pause::Mute;

    struct Bell { float a, b, c, mix, da, db, dc, dm, p, q; };
    Bell bank_[wsg_ref_payload::kBands]{};
    uint64_t last_seq_{}, last_good_{}, posted_{}, deadline_{};
    bool fault_ = true, pending_{}, armed_{};
    unsigned left_{}, bypass_mix_ = wsg_ref_payload::kHop;
    float gain_ = 1.f, gain_step_{}, gr_{};

    WsgBypassLine line_{};
    float history_[WSG_RING]{}, tail_[wsg_ref_payload::kFade]{};
    unsigned wet_mix_{}, tail_pos_{};
    uint64_t segment_{}, segment_gen_{}, input_{}, processed_{}, ready_{}, read_{};
    bool contiguous_{};
};

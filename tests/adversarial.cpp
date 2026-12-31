#include "rt_client.hpp"
#include "edf_scheduler.hpp"
#include "shm_fixture.hpp"
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
using namespace wsg_ref_payload;
void check(bool ok, const char* msg) { if (!ok) throw std::runtime_error(msg); }
constexpr auto nan_value = std::numeric_limits<float>::quiet_NaN();
constexpr auto inf = std::numeric_limits<float>::infinity();

void replay() {
    struct Case {
        uint64_t input, processed, ready, first, previous;
        unsigned frames;
        bool expected;
        const char* name;
    };
    constexpr Case cases[] = {
        {192, 0, 320, 0, 0, 32, false, "ready ahead"},
        {192, 128, 128, 0, 64, 32, false, "NaN at 40"},
        {192, 128, 128, 0, 64, 32, true, "valid"},
        {2224, 2112, 2112, 2032, 2048, 32, true, "wrap"},
        {192, 193, 128, 0, 64, 32, false, "processed ahead"},
        {192, 128, 128, 0, 129, 32, false, "regression"},
        {192, 128, 63, 0, 32, 32, false, "short tail"},
        {4096, 128, 128, 0, 64, 32, false, "overrun"},
        {UINT64_MAX, 128, 128, 0, 64, 32, false, "overflow"},
        {192, 128, 128, 0, 64, 65536, false, "oversize"},
        {4096, 4096, 4096, 0, 0, 32, false, "retention"}
    };
    float ring[WSG_RING], copy[kMaxBlock + kFade];
    std::fill_n(ring, WSG_RING, .5f);
    for (unsigned i = 0; i < std::size(cases); ++i) {
        const auto& c = cases[i];
        ring[40] = i < 2 ? nan_value : .25f;
        check(wsg_wet_span(ring, c.input, c.processed, c.ready, c.first, c.previous,
                           c.frames, 32, copy) == c.expected, c.name);
        const uint64_t prefix = c.input == UINT64_MAX ? 0 : WSG_RING;
        check(wsg_copy_wet(ring, c.input + prefix, c.processed + prefix, c.ready + prefix,
                          c.first + prefix, c.previous + prefix, c.frames, 32, copy) == c.expected, c.name);
    }
    auto usable = [&](uint64_t base, uint64_t first, unsigned frames = 32) {
        return wsg_copy_wet(ring, base, base, base, first, 0, frames, kFade, copy);
    };
    check(!usable(192, 63) && !usable(192, 64, 0), "missing history or empty read");
    check(usable(4096, 2048 + kFade) && !usable(4096, 2048 + kFade - 1), "history overwritten");
    check(usable(UINT64_MAX - 32, UINT64_MAX - 160) &&
          !usable(UINT64_MAX - 31, UINT64_MAX - 160), "input addition overflow");
    check(!usable(UINT64_MAX - 32, UINT64_MAX - 80), "forward reserve overflow");
    for (float bad : {nan_value, inf, -inf, 17.f}) {
        for (int offset = -int(kFade); offset < 32 + int(kFade); ++offset) {
            const unsigned index = (WSG_RING + offset) % WSG_RING;
            ring[index] = bad;
            check(!usable(WSG_RING + 128, WSG_RING), "bad sample accepted across wrap");
            ring[index] = .5f;
        }
    }
}

struct Wave {
    std::unique_ptr<WsgArena> a = test::make_arena();
    RtClient client{a.get(), WSG_MODE_B, WSG_GPU};
    WsgStream& s = a->slots[0].stream;
    unsigned pos = 0, segment = 0;
    static float sample(unsigned n) { return float(n + 1) / 131072.f; }

    Wave() {
        auto& c = a->slots[0].ctrl;
        client.tick(1);
        check(wsg_move(&c, WSG_REQUESTED, WSG_RESERVED), "wave admission");
        client.tick(1);
        check(client.ready(), "wave activation");
    }
    void pump() {
        while (s.in_cursor - s.consumed_cursor >= kHop) {
            for (uint32_t k = 0; k < kHop; ++k) {
                auto j = (s.consumed_cursor + k) % WSG_RING;
                s.wet_ring[j] = s.in_ring[j] * .5f;
            }
            s.consumed_cursor += kHop;
            s.wet_cursor = s.consumed_cursor;
        }
    }
    void block(unsigned n, bool accept, bool falling = false) {
        std::vector<float> x(n);
        for (unsigned i = 0; i < n; ++i) x[i] = sample(pos + i);
        const auto before = s;
        client.tick(++a->header.heartbeat_mono_ns);
        check(client.stream(x.data(), x.data(), n, UINT64_MAX) == accept, "unexpected stream verdict");
        if (!accept) check(!std::memcmp(&s, &before, sizeof s), "rejection wrote to ring");
        for (unsigned i = 0; i < n; ++i) {
            const auto dry = pos + i < kDelay ? 0.f : sample(pos + i - kDelay);
            check(std::isfinite(x[i]), "nonfinite output");
            if (!accept) {
                const float expected = falling && i < kFade ?
                    dry * (.5f + .5f * float(i + 1) / float(kFade)) : dry;
                check(std::abs(x[i] - expected) < 1e-7f, "cached fade or D-alignment lost");
            } else if (pos + i - segment < kDelay + kFade) {
                check(x[i] == dry, "early wet");
            } else if (pos + i - segment >= kDelay + 3 * kHop + kFade) {
                check(x[i] == .5f * dry, "wet phase slip");
            }
        }
        pos += n;
        if (accept) pump();
        else segment = pos;
    }
    void prime() {
        for (int i = 0; i < 32; ++i) block(96, true);
        check(!client.dry(), "never armed");
    }
};

void wire_compatibility() {
    Wave w;
    auto& slot = w.a->slots[1];
    RtClient next(w.a.get());
    std::ranges::fill(w.a->page_padding, 0xa5);
    std::ranges::fill(slot.page_padding, 0x5a);
    next.tick(1);
    check(next.index == 1 && wsg_move(&slot.ctrl, WSG_REQUESTED, WSG_RESERVED), "slot stride");
    next.tick(1);
    check(next.ready() && w.client.ready(), "v3 page tails blocked activation");
    next.release();
    check(recycle(slot) && std::ranges::all_of(w.a->page_padding, [](auto x) { return x == 0xa5; }) &&
          std::ranges::all_of(slot.page_padding, [](auto x) { return x == 0x5a; }), "v3 page tails overwritten");
}

void mailbox_faults() {
    struct Sink final : wsg::Backend {
        std::vector<int> slots;
        uint32_t shm_backend() const noexcept override { return WSG_CPU; }
        uint32_t mode_mask() const noexcept override { return WSG_ACCEL_MODE_BIT_A; }
        uint32_t max_lanes() const noexcept override { return 64; }
        uint32_t cost_units() const noexcept override { return 1; }
        uint64_t engine_id_hash() const noexcept override { return 0; }
        uint64_t model_sha256_prefix() const noexcept override { return 0; }
        void reset(int) override {}
        bool busy(int) const override { return false; }
        void submit(WsgArena&, std::span<const wsg::Job> jobs) override {
            for (auto& j : jobs) slots.push_back(j.slot);
        }
    } cpu;
    auto a = test::make_arena({.units = 2});
    auto& h = a->header;
    wsg::EdfScheduler edf(*a, cpu);
    uint64_t now = 1;
    edf.step(now);
    RtClient bad(a.get()), peer(a.get());
    bad.tick(now);
    peer.tick(now);
    edf.step(now);
    bad.tick(now);
    peer.tick(now);
    float x[kHop]{};
    auto& slot = a->slots[0];
    auto& m = slot.mailbox;
    check(bad.post(x, 1, UINT64_MAX), "mailbox setup");
    m.req_front = 7;
    check(!edf.step(now) && !(m.req_middle & WSG_DIRTY) && !edf.step(now + 40000), "invalid front spun");
    check(bad.post(x, 2, UINT64_MAX) && peer.post(x, 1, UINT64_MAX), "mixed mailbox setup");
    check(edf.step(now + 40000) && cpu.slots == std::vector<int>{1}, "invalid front stalled peer");

    peer.release();
    now += WSG_LEASE_NS;
    edf.step(now);
    check(h.reaped == 1 && !h.reserved_slots && !bad.valid(), "invalid mailbox leaked lease");
    RtClient next(a.get());
    next.tick(now);
    edf.step(now);
    next.tick(now);
    check(next.index == 0 && next.generation == 2 && next.post(x, 1, UINT64_MAX) &&
          edf.step(now) && cpu.slots == std::vector<int>({1, 0}), "invalid mailbox not reusable");
    m.req_middle = WSG_DIRTY | 3u;
    check(!edf.step(now) && !edf.step(++now) && cpu.slots.size() == 2, "invalid middle spun");
}

void callback_faults() {
    for (int offset : {-int(kFade), -1, 0, 95, 96, 96 + int(kFade) - 1}) {
        for (float bad : {nan_value, inf}) {
            Wave w;
            w.prime();
            w.s.wet_ring[(w.pos - kDelay + offset) % WSG_RING] = bad;
            w.block(96, false, true);
            check(w.client.dry(), "failed to fade");
        }
    }
    for (int fault = 0; fault < 6; ++fault) {
        Wave w;
        w.prime();
        if (fault == 0) w.s.wet_cursor = w.s.in_cursor + 1;
        if (fault == 1) w.s.consumed_cursor = w.s.in_cursor + 1;
        if (fault == 2) w.s.wet_cursor -= 2 * kHop;
        if (fault == 3) --w.s.read_cursor;
        if (fault == 4) --w.s.in_cursor;
        if (fault == 5) w.s.consumed_cursor = w.s.in_cursor - WSG_RING;
        w.block(96, false, true);
    }
}
} // namespace

int main() try {
    replay();
    wire_compatibility();
    mailbox_faults();
    callback_faults();
    check(wsg_compute_causal_slack_samples(192, 64, 0, 32, 96) == 0 &&
          wsg_compute_causal_slack_samples(192, 64, 0, 32, 95) == 1 &&
          wsg_compute_causal_slack_samples(0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX)
            == -4 * int64_t(UINT32_MAX), "slack arithmetic");
    check(wsg_compute_phase_floor(192, 64, 0, 32, 80) <= 0 &&
          wsg_compute_phase_floor(kDelay, kHop, kLookahead, kFade, kMaxBlock) > 0 &&
          wsg_compute_phase_floor(kDelay, kHop, kLookahead, kFade, kMaxBlock + 1) <= 0,
          "zero worst-phase window admitted");
    Wave wave;
    wave.prime();
    wave.block(65536, false, true);
    wave.block(kMaxBlock + 1, false);
    for (int i = 0; i < 20; ++i)
        for (unsigned n : {8u, 32u, 16u, 64u, unsigned(kMaxBlock)}) wave.block(n, true);
    check(!wave.client.dry(), "failed to rearm after an oversized callback");
    float one = 1.f;
    check(!wave.client.stream(&one, &one, 65537, UINT64_MAX) && one == 1.f,
          "over-limit callback accessed audio");
    std::printf("{\"mode_b_cases\":11,\"expected_accepts\":[3,4],\"expected_rejects\":9,"
                "\"sweep_invalid_samples\":640,\"bad_tail_or_body_callbacks\":12,"
                "\"cursor_fault_callbacks\":6,\"unaltered_ring_on_fault\":true,"
                "\"in_place_dry_frames\":65536,\"fade_samples\":%u,\"delay_samples\":%u,"
                "\"variable_frame_limit\":%u,\"worst_phase_floor\":%lld,"
                "\"s04_80_and_96_excluded\":true,\"irregular_rearm\":true}\n",
                kFade, kDelay, kMaxBlock,
                (long long)wsg_compute_phase_floor(kDelay, kHop, kLookahead, kFade, kMaxBlock));
} catch (const std::exception& e) {
    std::fprintf(stderr, "adversarial: %s\n", e.what());
    return 1;
}

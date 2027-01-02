#include "edf_scheduler.hpp"
#include "rt_client.hpp"
#include "shm_fixture.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "control:%d: %s\n", __LINE__, #x); \
    std::exit(1); } } while (false)

constexpr uint64_t ms = 1'000'000;

struct StubBackend : wsg::Backend {
    uint32_t bk = WSG_CPU, mask = WSG_ACCEL_MODE_BIT_A, lanes = 64, units = 1;
    uint64_t hash = 0;
    uint32_t shm_backend() const noexcept override { return bk; }
    uint32_t mode_mask() const noexcept override { return mask; }
    uint32_t max_lanes() const noexcept override { return lanes; }
    uint32_t cost_units() const noexcept override { return units; }
    uint64_t engine_id_hash() const noexcept override { return hash; }
    uint64_t model_sha256_prefix() const noexcept override { return 0; }
    void reset(int) override {}
    bool busy(int) const override { return false; }
    void submit(WsgArena&, std::span<const wsg::Job>) override {}
};

void claim_fences() {
    using namespace wsg_claim_detail;
    std::atomic<uint64_t> serial{UINT32_MAX};
    const auto pid = getpid();
    CHECK(allocate_epoch(pid, serial) == ((uint64_t(pid) << 32) | UINT32_MAX));
    CHECK(!allocate_epoch(pid, serial) && !allocate_epoch(pid, serial));

    struct Idle final : StubBackend {
        void submit(WsgArena&, std::span<const wsg::Job>) override { CHECK(false); }
    } cpu;
    auto a = test::make_arena({.units = 1});
    wsg::EdfScheduler edf(*a, cpu);
    const auto owner = owner_token(pid);
    CHECK(owner);
    auto& stalled = a->slots[0].ctrl;
    auto& pinned = a->slots[1].ctrl;
    const auto claim = wsg_gate(1, WSG_CLAIMING);
    CHECK(wsg_gate_cas(&stalled, wsg_gate(1, WSG_FREE), claim));
    CHECK(wsg_gate_cas(&pinned, wsg_gate(1, WSG_FREE), claim) && pin_claim(pinned, 1, owner));
    edf.step(1);
    edf.step(WSG_LEASE_NS);
    CHECK(stalled.gate == claim && pinned.gate == (claim | WSG_PIN));
    edf.step(WSG_LEASE_NS + 1);
    CHECK(stalled.gate == wsg_gate(2, WSG_FREE) && !pin_claim(stalled, 1, owner));
    CHECK(pinned.gate == (wsg_gate(1, WSG_REVOKING) | WSG_PIN) && !drain_claim(pinned));
    CHECK(a->header.reaped == 2 && !a->header.reserved_slots);
    wsg_leave(&a->slots[1]);
    edf.step(WSG_LEASE_NS + 2);
    CHECK(pinned.gate == wsg_gate(2, WSG_FREE));

    RtClient current(a.get());
    current.tick(WSG_LEASE_NS + 2);
    edf.step(WSG_LEASE_NS + 3);
    current.tick(WSG_LEASE_NS + 3);
    CHECK(current.ready() && current.index == 0 && current.generation == 2 && stalled.lease_cursor == 2);
    CHECK(!pin_claim(stalled, 1, owner) && !wsg_gate_cas(&stalled, claim | WSG_PIN,
                                                      wsg_gate(1, WSG_REQUESTED)));
    CHECK(stalled.lease_cursor == 2 && current.ready());
}

void production_admission() {
    struct Cpu final : StubBackend {
        uint64_t sequence = 0;
        void submit(WsgArena&, std::span<const wsg::Job> jobs) override {
            CHECK(jobs.size() == 1 && jobs[0].mode == WSG_MODE_A && jobs[0].request);
            sequence = jobs[0].request->seq;
        }
    } cpu;
    auto arena = test::make_arena({.units = 1, .now = ms});
    auto& h = arena->header;
    wsg::EdfScheduler edf(*arena, cpu);
    CHECK(wsg_claim(arena.get(), 0, WSG_MODE_B, WSG_CPU, 1));
    CHECK(wsg_claim(arena.get(), 1, WSG_MODE_B, WSG_GPU, 2));
    CHECK(wsg_claim(arena.get(), 2, WSG_MODE_A, WSG_GPU, 3));
    RtClient client(arena.get());
    client.tick(ms);
    edf.step(ms);
    for (int i = 0; i < 3; ++i) {
        const auto& c = arena->slots[i].ctrl;
        CHECK(wsg_state(&c) == WSG_REJECTED && c.reject_reason == WSG_NO_BACKEND);
    }
    client.tick(ms);
    CHECK(client.ready() && h.reserved_slots == 1 && h.used_cost_units == 1);
    float audio[wsg_ref_payload::kHop]{};
    CHECK(client.post(audio, 1, 2 * ms));
    edf.step(ms);
    CHECK(cpu.sequence == 1);
}

int main() {
    using namespace wsg_ref_payload;
    claim_fences();
    production_admission();
    auto arena = test::make_arena({.now = ms, .session = (UINT64_C(1) << 33) + 1,
                                   .generation = (UINT64_C(1) << 34) + 2});
    auto& h = arena->header;
    RtClient c(arena.get());
    auto& s = arena->slots[0];
    auto tick = [&](uint64_t delta = ms) {
        h.heartbeat_mono_ns += delta;
        c.tick(h.heartbeat_mono_ns);
    };
    auto admit = [&] {
        CHECK(c.index == 0 && s.ctrl.mode == WSG_MODE_A && s.ctrl.backend == WSG_CPU);
        CHECK(wsg_move(&s.ctrl, WSG_REQUESTED, WSG_RESERVED));
        tick();
        CHECK(c.ready());
    };
    tick();
    admit();

    float audio[kHop]{1.f};
    WsgReply packet{}, reply{};
    ModeAReply body{};
    body.gr_db = -3.f;
    body.amplitude = .8f;
    for (auto& t : body.bands) t = {.5f, .25f, .125f, 0.f, 10.f};
    body.bands[0].mix = -.5f;
    auto pack = [&] {
        packet.status = WSG_REPLY_OK;
        packet.payload_bytes = uint32_t(sizeof(body));
        std::memcpy(packet.payload, &body, sizeof(body));
    };
    uint64_t seq = 0;
    auto request = [&] {
        tick();
        CHECK(c.post(audio, ++seq, h.heartbeat_mono_ns + ms));
        WsgRequest req{};
        CHECK(wsg_take(&s, &req) && req.seq == seq && req.payload_bytes == sizeof(ModeARequest));
        packet.seq = seq;
        packet.finished_ns = h.heartbeat_mono_ns;
        packet.session_id = c.session;
        packet.slot_generation = c.generation;
        packet.binding_epoch = c.epoch;
        pack();
    };
    auto good = [&] {
        request();
        wsg_reply(&s, &packet);
        CHECK(c.receive(reply) && reply.seq == seq);
    };
    good();
    CHECK(c.armed() && !c.held());
    CHECK(!c.post(audio, seq, UINT64_MAX));
    c.render(audio, 1);
    CHECK(audio[0] > 0.f && audio[0] < 1.f && c.gain() < 1.f);
    auto frozen = c.eq_fingerprint();
    float frozen_gr = c.gr_db();
    body.gr_db = -12.f;
    body.amplitude = .25f;
    body.bands[0].mix = -.875f;
    unsigned rejected = 0;
    auto reject = [&] {
        unsigned char before[sizeof reply];
        std::memcpy(before, &reply, sizeof reply);
        wsg_reply(&s, &packet);
        CHECK(!c.receive(reply) && std::memcmp(before, &reply, sizeof reply) == 0);
        CHECK(c.armed() && c.held() && !c.dry() && c.gr_db() == frozen_gr);
        CHECK(c.eq_fingerprint() == frozen);
        float y = 0.f;
        c.render(&y, 1);
        CHECK(wsg_finite(y) && c.eq_fingerprint() == frozen);
        if (!rejected) CHECK(y < 0.f);
        ++rejected;
    };
    auto poison = [&](float& field, float bad) {
        request();
        const float saved = field;
        field = bad;
        pack();
        reject();
        field = saved;
    };
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inf = std::numeric_limits<float>::infinity();
    poison(body.gr_db, nan);
    poison(body.amplitude, nan);
    for (auto& v : body.band_gr_db) poison(v, nan);
    for (auto& t : body.bands)
        for (float* member : {&t.a, &t.b, &t.c, &t.mix, &t.q}) poison(*member, nan);
    const unsigned nan_count = rejected;
    CHECK(nan_count == 34 + 5 * kBands);

    auto& last = body.bands[kBands - 1];
    poison(last.c, inf);
    poison(body.band_gr_db[31], -inf);
    poison(body.gr_db, 1.f);
    poison(body.amplitude, -1.f);
    poison(body.band_gr_db[31], -31.f);
    poison(last.q, 65.f);
    poison(last.mix, 513.f);
    request();
    last = {.75f, .75f, .75f, 0.f, 10.f};
    pack();
    reject();
    last = body.bands[1];

    request(); packet.status = WSG_REPLY_ERROR; reject();
    request(); packet.payload_bytes = sizeof(body) - 1; reject();
    request(); packet.session_id ^= UINT64_C(1) << 32; reject();
    request(); packet.slot_generation ^= UINT64_C(1) << 32; reject();
    request(); packet.binding_epoch ^= UINT64_C(1) << 32; reject();
    request(); --packet.seq; reject();
    request(); ++packet.seq; reject();
    request(); packet.seq = 1; reject();
    request(); --packet.finished_ns; reject();
    request(); packet.finished_ns += ms + 1; reject();
    request(); tick(ms + 1); reject();
    good();
    CHECK(c.held() && c.eq_fingerprint() == frozen);
    good();
    CHECK(!c.held() && c.gr_db() == body.gr_db);
    c.render(audio, kHop);
    CHECK(c.eq_fingerprint() != frozen);
    frozen = c.eq_fingerprint();
    frozen_gr = c.gr_db();

    for (int i = 0; i < 26; ++i) tick(40 * ms);
    for (int i = 1; i <= 3; ++i) {
        c.timeout(h.heartbeat_mono_ns);
        tick();
        CHECK(c.locked() == (i == 3));
    }
    CHECK(c.held() && !c.ready() && wsg_state(&s.ctrl) == WSG_SUSPENDED);
    CHECK(!c.post(audio, seq + 1, UINT64_MAX));

    const auto old_generation = c.generation, old_epoch = c.epoch;
    ++h.session_id;
    h.healthy_since_ns = h.heartbeat_mono_ns + ms;
    s.ctrl.gate = wsg_gate(old_generation + 1, WSG_FREE);
    wsg_mail_init(&s.mailbox);
    for (int age = 0; age <= 199; ++age) {
        tick();
        CHECK(c.index < 0 && h.reserve_doorbell == 1 && c.locked() && c.held());
    }
    tick();
    CHECK(h.heartbeat_mono_ns - h.healthy_since_ns == 200 * ms);
    CHECK(h.reserve_doorbell == 2 && !c.locked() && c.epoch != old_epoch);
    CHECK(c.generation == old_generation + 1 && c.session == h.session_id);
    admit();
    seq = 0;
    body.gr_db = -6.f;
    good();
    CHECK(c.held() && c.gr_db() == frozen_gr);
    poison(last.mix, nan);
    good();
    CHECK(c.held() && c.eq_fingerprint() == frozen);
    ++seq;
    good();
    CHECK(c.held() && c.gr_db() == frozen_gr);
    good();
    CHECK(!c.held() && c.gr_db() == -6.f);

    RtClient off(arena.get(), WSG_MODE_A, 0), denied(arena.get());
    denied.tick(h.heartbeat_mono_ns);
    auto& quota = arena->slots[1].ctrl;
    CHECK(denied.index == 1 && h.reserve_doorbell == 3);
    quota.reject_reason = WSG_NO_QUOTA;
    CHECK(wsg_move(&quota, WSG_REQUESTED, WSG_REJECTED));
    for (int i = 0; i < 30; ++i) {
        if (i == 1) {
            CHECK(denied.rejected() && denied.reject_reason() == WSG_NO_QUOTA &&
                  denied.index < 0 && wsg_state(&quota) == WSG_REVOKING);
            quota.gate = wsg_gate(wsg_generation(&quota) + 1, WSG_FREE);
        }
        tick(20 * ms);
        off.tick(h.heartbeat_mono_ns);
        denied.tick(h.heartbeat_mono_ns);
        CHECK(!denied.ready() && denied.rejected() && off.index < 0 && h.reserve_doorbell == 3);
    }
    RtClient cancelled(arena.get());
    cancelled.tick(h.heartbeat_mono_ns);
    CHECK(cancelled.index == 1 && wsg_state(&quota) == WSG_REQUESTED);
    cancelled.release();
    CHECK(wsg_state(&quota) == WSG_REVOKING);
    std::printf("{\"nan_fields\":%u,\"rejected_packets\":%u,\"whole_packet\":true,"
                "\"identity_and_freshness\":true,\"caller_untouched\":true,"
                "\"frozen_ramp_and_live_filter\":true,\"anti_flap\":true,"
                "\"no_claim_at_ms\":199,\"reclaim_ms\":200,\"consecutive_replies\":2,"
                "\"rejected_retries\":0,\"off_claims\":0,\"pending_cancel\":true,"
                "\"claim_fences\":true,\"epoch_exhaustion\":true}\n", nan_count, rejected);
}

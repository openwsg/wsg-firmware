#include "calibrate.hpp"
#include "edf_scheduler.hpp"
#include "engine_registry.hpp"
#include "model_fixture.hpp"
#include "rt_client.hpp"
#include "shm_fixture.hpp"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <optional>
#include <thread>
#include <vector>

namespace {
using namespace wsg_ref_payload;
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Recorder final : wsg::Backend {
    std::vector<int> order;
    unsigned batches = 0;
    uint32_t bk = WSG_CPU, mask = WSG_ACCEL_MODE_BIT_A | WSG_ACCEL_MODE_BIT_B, lanes = 64, units = 1;
    uint64_t hash = 0;
    uint32_t shm_backend() const noexcept override { return bk; }
    uint32_t mode_mask() const noexcept override { return mask; }
    uint32_t max_lanes() const noexcept override { return lanes; }
    uint32_t cost_units() const noexcept override { return units; }
    uint64_t engine_id_hash() const noexcept override { return hash; }
    uint64_t model_sha256_prefix() const noexcept override { return 0; }
    void reset(int) override {}
    bool busy(int) const override { return false; }
    void submit(WsgArena&, std::span<const wsg::Job> jobs) override {
        ++batches;
        for (const auto& job : jobs) {
            if (job.mode == WSG_MODE_A)
                check(job.request && job.request->deadline_ns == job.deadline, "stale EDF snapshot");
            order.push_back(job.slot);
        }
    }
};

void compare_reply(const WsgReply& r, const WsgReply& ref) {
    check(r.payload_bytes == sizeof(ModeAReply) && ref.payload_bytes == sizeof(ModeAReply), "payload size");
    ModeAReply a{}, b{};
    std::memcpy(&a, r.payload, sizeof(a));
    std::memcpy(&b, ref.payload, sizeof(b));
    auto same = [](float x, float y) { return std::abs(x - y) < 1.e-6f; };
    check(same(a.amplitude, b.amplitude) && same(a.gr_db, b.gr_db), "split gain");
    for (uint32_t i = 0; i < kMeters; ++i)
        check(same(a.band_gr_db[i], b.band_gr_db[i]), "split spectrum");
    for (uint32_t i = 0; i < kBands; ++i) {
        const auto& x = a.bands[i];
        const auto& y = b.bands[i];
        check(same(x.a, y.a) && same(x.b, y.b) && same(x.c, y.c) &&
              same(x.mix, y.mix) && same(x.q, y.q), "split EQ");
    }
}

void split_hops(const std::string& engine_path, const std::string& pack_path) {
    wsg::LockedModel m(pack_path);
    wsg::DynamicEngineBackend backend(engine_path, {}, m.view(), 1, {});
    wsg::EngineDispatch cpu(backend);
    std::vector<WsgReply> reference(8 * 8);
    enum Pattern { full, aab, aba, single, skew };
    for (auto pattern : {full, aab, aba, single, skew}) {
        auto a = test::make_arena({.units = 9});
        auto& h = a->header;
        wsg::EdfScheduler edf(*a, cpu);
        uint64_t now = 1;
        edf.step(now);
        std::optional<RtClient> c[9];
        for (int i = 0; i < 9; ++i) {
            c[i].emplace(a.get(), i == 8 ? WSG_MODE_B : WSG_MODE_A);
            c[i]->tick(now);
        }
        edf.step(++now);
        for (auto& client : c) client->tick(now);
        int hop[8]{};
        auto dispatch = [&](unsigned lanes) {
            float x[kHop]{}, y[kHop / 2];
            for (int i = 0; i < 8; ++i) if (lanes & (1u << i)) {
                for (uint32_t k = 0; k < kHop; ++k)
                    x[k] = i == 1 && !hop[i] ? 0.f : .1f * std::sin(.04f * (i + 1) * k);
                check(c[i]->post(x, hop[i] + 1, UINT64_MAX - 16 + 2 * i), "split post");
                if (pattern == skew && i == 1 && !hop[i]) {
                    auto& mb = a->slots[c[i]->index].mailbox;
                    auto* body = reinterpret_cast<ModeARequest*>(mb.requests[mb.req_middle & 3u].payload);
                    body->audio[0] = std::numeric_limits<float>::quiet_NaN();
                    body->audio[kHop / 2] = std::numeric_limits<float>::infinity();
                    body->audio[kHop - 1] = std::numeric_limits<float>::denorm_min();
                }
            }
            if (pattern == aab || pattern == aba)
                for (int k = 0; k < 2; ++k)
                    check(c[8]->stream(x, y, kHop / 2, pattern == aba ? UINT64_MAX - 15 : UINT64_MAX),
                          "split wave");
            edf.step(++now);
            edf.step(now += 50000);
            for (int i = 0; i < 8; ++i) if (lanes & (1u << i)) {
                WsgReply r;
                check(c[i]->receive(r), "split receive");
                auto& ref = reference[8 * i + hop[i]++];
                if (pattern == full) ref = r;
                else compare_reply(r, ref);
            }
        };
        if (pattern == skew) dispatch(1);
        for (int n = 0; n < 8; ++n) {
            if (pattern == single) { dispatch(1); dispatch(2); }
            else if (pattern == aab || pattern == aba) dispatch(3);
            else dispatch(pattern == skew && n == 7 ? 0xfe : 0xff);
        }
        const uint64_t expected_batches =
            pattern == aba ? 24u : (pattern == aab || pattern == single) ? 16u : pattern == skew ? 9u : 8u;
        check(h.batches == expected_batches, "wrong split geometry");
    }
    ModeAReply r0{}, r1{}, r2{};
    std::memcpy(&r0, reference[0].payload, sizeof(r0));
    std::memcpy(&r1, reference[1].payload, sizeof(r1));
    std::memcpy(&r2, reference[2].payload, sizeof(r2));
    check(std::abs(r1.amplitude - r0.amplitude) > .001f &&
          std::abs(r2.amplitude - r1.amplitude) > .001f, "frozen engine state");
}

void multi_engine_cost_units(const std::string& cpu_so, const std::string& gpu_so,
                             const std::string& pack_path) {
    wsg::LockedModel m(pack_path);
    wsg::DynamicEngineBackend cpu_eng(cpu_so, {}, m.view(), 1, {});
    wsg::DynamicEngineBackend gpu_eng(gpu_so, {}, m.view(), 1, {});
    wsg::EngineDispatch cpu(cpu_eng);
    wsg::EngineDispatch gpu(gpu_eng);
    // Shared 8-unit board budget: 1 GPU lane (4 units) + 4 CPU lanes (4 units) = 8/8.
    auto a = test::make_arena({.units = 8, .engines = 2, .caps = WSG_CPU | WSG_GPU});
    auto& h = a->header;
    wsg::EdfScheduler edf(*a, std::vector<wsg::Backend*>{&cpu, &gpu});
    uint64_t now = 1;
    edf.step(now);

    RtClient g0(a.get(), WSG_MODE_B, WSG_GPU, gpu_eng.engine_id_hash());
    std::optional<RtClient> cs[5];
    for (int i = 0; i < 5; ++i)
        cs[i].emplace(a.get(), WSG_MODE_A, WSG_CPU, cpu_eng.engine_id_hash());
    RtClient unknown(a.get(), WSG_MODE_A, WSG_CPU, wsg_fnv1a64("openwsg.missing"));
    RtClient bad_hop(a.get(), WSG_MODE_B, WSG_GPU, gpu_eng.engine_id_hash(), 0, 17u, kDelay);

    g0.tick(now);
    for (int i = 0; i < 4; ++i) cs[i]->tick(now);
    edf.step(++now);
    g0.tick(now);
    for (int i = 0; i < 4; ++i) cs[i]->tick(now);
    check(g0.ready() && h.used_cost_units == 8u && h.reserved_slots == 5u, "8-unit admission");

    cs[4]->tick(now);
    unknown.tick(now);
    bad_hop.tick(now);
    edf.step(++now);
    check(wsg_state(&a->slots[cs[4]->index].ctrl) == WSG_REJECTED &&
          a->slots[cs[4]->index].ctrl.reject_reason == WSG_NO_QUOTA, "unit over-budget");
    check(wsg_state(&a->slots[unknown.index].ctrl) == WSG_REJECTED &&
          a->slots[unknown.index].ctrl.reject_reason == WSG_NO_ENGINE, "unknown engine");
    check(wsg_state(&a->slots[bad_hop.index].ctrl) == WSG_REJECTED &&
          a->slots[bad_hop.index].ctrl.reject_reason == WSG_BAD_SPEC, "bad hop spec");

    g0.release();
    for (auto& c : cs) c->release();
    unknown.release();
    bad_hop.release();
    edf.step(++now);
    check(h.used_cost_units == 0u && h.reserved_slots == 0u, "unit refund leaked");
}

// Verify WSG_BACKEND_AUTO prioritizes GPU first, writes back real backend into WsgControl::backend,
// falls back to CPU when GPU lanes are full, and rejects with WSG_NO_QUOTA when total budget fills.
void backend_auto_gpu_priority() {
    const uint64_t shared_id = wsg_fnv1a64("openwsg.auto.mode_a");
    Recorder cpu, gpu;
    cpu.bk = WSG_CPU; cpu.mask = WSG_ACCEL_MODE_BIT_A; cpu.lanes = 4; cpu.units = 1; cpu.hash = shared_id;
    gpu.bk = WSG_GPU; gpu.mask = WSG_ACCEL_MODE_BIT_A; gpu.lanes = 1; gpu.units = 4; gpu.hash = shared_id;

    // Budget = 6 units: 1 GPU lane (4 units) + 2 CPU lanes (2 units) = 6/6.
    auto a = test::make_arena({.units = 6, .engines = 2, .caps = WSG_CPU | WSG_GPU});
    auto& h = a->header;
    wsg::EdfScheduler edf(*a, std::vector<wsg::Backend*>{&cpu, &gpu});
    uint64_t now = 1;
    edf.step(now);

    auto claim_auto = [&](int slot, uint64_t ep) {
        WsgSlotSpec sp{};
        sp.mode = WSG_MODE_A; sp.backend = WSG_BACKEND_AUTO;
        sp.sample_rate = 48000u; sp.channels = 1u; sp.hop_frames = kHop;
        sp.engine_id_hash = shared_id;
        check(wsg_claim_spec(a.get(), slot, &sp, ep, h.session_id, nullptr), "auto claim");
    };
    // Slot 0: GPU is free -> must get WSG_GPU written back into c.backend!
    claim_auto(0, 101);
    edf.step(++now);
    check(wsg_state(&a->slots[0].ctrl) == WSG_RESERVED &&
          a->slots[0].ctrl.backend == WSG_GPU && a->slots[0].ctrl.cost_units == 4u &&
          h.used_cost_units == 4u, "WSG_BACKEND_AUTO did not pick GPU first");

    // Slots 1 & 2: GPU lane full -> must automatically route to WSG_CPU and write back WSG_CPU!
    claim_auto(1, 102);
    claim_auto(2, 103);
    edf.step(++now);
    check(wsg_state(&a->slots[1].ctrl) == WSG_RESERVED && a->slots[1].ctrl.backend == WSG_CPU &&
          wsg_state(&a->slots[2].ctrl) == WSG_RESERVED && a->slots[2].ctrl.backend == WSG_CPU &&
          h.used_cost_units == 6u, "WSG_BACKEND_AUTO did not fall back to CPU when GPU full");

    // Slot 3: total board budget 6/6 exhausted -> WSG_NO_QUOTA.
    claim_auto(3, 104);
    edf.step(++now);
    check(wsg_state(&a->slots[3].ctrl) == WSG_REJECTED &&
          a->slots[3].ctrl.reject_reason == WSG_NO_QUOTA, "WSG_BACKEND_AUTO over-budget not NoQuota");
}

void mixed_claims() {
    auto a = test::make_arena({.units = 2});
    auto& h = a->header;
    Recorder cpu;
    wsg::EdfScheduler edf(*a, cpu);
    const auto pinned = wsg_gate(1, WSG_CLAIMING) | WSG_PIN;
    const auto owner = wsg_claim_detail::owner_token(getpid());
    check(owner != 0, "missing owner token");
    for (int i : {0, 1}) {
        auto& c = a->slots[i].ctrl;
        c.gate = pinned;
        c.lease_cursor = i ? owner : 1;
        c.session_id = h.session_id;
        c.binding_epoch = i + 1;
        c.backend = WSG_CPU;
        c.mode = WSG_MODE_A;
    }
    edf.step(1);
    for (int i : {0, 1})
        check(wsg_gate_cas(&a->slots[i].ctrl, pinned, wsg_gate(1, WSG_REQUESTED)), "resume claim");
    edf.step(WSG_LEASE_NS);
    check(h.reserved_slots == 2, "delayed requests not granted");
    edf.step(2 * WSG_LEASE_NS - 1);
    for (int i : {0, 1}) {
        auto& c = a->slots[i].ctrl;
        check(c.gate == wsg_gate(1, WSG_RESERVED) && c.lease_cursor == 1,
              "reservation inherited claim age");
    }
    edf.step(2 * WSG_LEASE_NS);
    check(!h.reserved_slots && h.reaped == 2, "reservation exceeded lease");

    RtClient tagged(a.get());
    tagged.tick(h.heartbeat_mono_ns);
    uint64_t gen{};
    check(tagged.index == 0 && tagged.generation == 2 && a->slots[0].ctrl.lease_cursor == owner &&
          wsg_claim_handle(a.get(), 1, WSG_MODE_A, WSG_CPU, tagged.epoch, h.session_id, &gen) &&
          gen == 2 && a->slots[1].ctrl.lease_cursor == 1, "mixed reclaim");
    edf.step(2 * WSG_LEASE_NS + 1);
    tagged.tick(h.heartbeat_mono_ns);
    auto& plain = a->slots[1];
    check(tagged.ready() && wsg_enter(a.get(), 1, h.session_id, gen, tagged.epoch) &&
          wsg_move(&plain.ctrl, WSG_RESERVED, WSG_ACTIVE), "mixed activation");
    tagged.release();
    edf.step(2 * WSG_LEASE_NS + 2);
    check(h.reserved_slots == 1 && plain.ctrl.gate == (wsg_gate(gen, WSG_ACTIVE) | WSG_PIN),
          "tagged release affected plain callback");
    check(wsg_revoke(&plain.ctrl), "plain release");
    wsg_leave(&plain);
    edf.step(2 * WSG_LEASE_NS + 3);
    check(!h.reserved_slots && wsg_generation(&plain.ctrl) == 3, "mixed quota leak");
}

void restart_quota() {
    auto a = test::make_arena({.units = 1});
    auto& h = a->header;
    auto& c = a->slots[0].ctrl;
    Recorder cpu;
    RtClient live(a.get());
    uint64_t now = 1;
    {
        wsg::EdfScheduler edf(*a, cpu);
        check(wsg_claim(a.get(), 1, WSG_MODE_A, WSG_CPU, 1), "initial quota claim");
        edf.step(++now);
        check(h.reserved_slots == 1 && wsg_revoke(&a->slots[1].ctrl), "release higher slot");
        live.tick(now);
        edf.step(++now);
        live.tick(now);
        check(live.index == 0 && live.ready() && h.reserved_slots == 1, "slot order blocked admission");

        for (int i = 0; i < 3; ++i) live.timeout(++now);
        live.suspend(true, RtClient::Pause::Standby);
        live.suspend(false);
        RtClient extra(a.get());
        extra.tick(now);
        const auto start = now;
        do {
            edf.step(now += WSG_STALE_NS);
            live.tick(now);
            extra.tick(now);
        } while (now - start <= WSG_LEASE_NS);
        check(live.locked() && wsg_state(&c) == WSG_SUSPENDED && !h.active_slots &&
              h.reserved_slots == 1 && !h.reaped && extra.rejected() &&
              extra.reject_reason() == WSG_NO_QUOTA && extra.index < 0,
              "timeout lock surrendered quota");
        extra.release();
        live.suspend(true, RtClient::Pause::Standby);
    }

    const auto generation = live.generation, attempts = h.reserve_doorbell;
    ++h.session_id;
    h.heartbeat_mono_ns = 0;
    wsg::EdfScheduler edf(*a, cpu);
    const auto restart = ++now;
    for (; now - restart < WSG_HEALTH_NS; now += WSG_STALE_NS) {
        edf.step(now);
        live.tick(now);
        check(live.locked() && live.index < 0 && !h.reserved_slots &&
              h.reserve_doorbell == attempts, "early post-restart claim");
    }
    edf.step(now);
    live.tick(now);
    edf.step(++now);
    live.tick(now);
    check(!live.locked() && live.generation == generation + 1 && live.index == 0 &&
          h.reserve_doorbell == attempts + 1 && h.reserved_slots == 1 &&
          wsg_state(&c) == WSG_SUSPENDED, "restart lost standby reservation");
    live.suspend(false);
    check(live.ready() && c.backend == WSG_CPU && c.mode == WSG_MODE_A, "restart changed binding");
    live.release();
    edf.step(++now);
    check(!h.reserved_slots, "restart leaked quota");
}

void concurrent_clients(const std::string& gpu_so, const std::string& pack_path) {
    constexpr int count = 8;
    wsg::LockedModel m(pack_path);
    wsg::DynamicEngineBackend gpu_eng(gpu_so, {}, m.view(), 1, {});
    wsg::EngineDispatch gpu(gpu_eng);
    auto a = test::make_arena({.units = count * 4u, .engines = 1, .caps = WSG_GPU, .now = 0});
    auto& h = a->header;
    wsg::EdfScheduler edf(*a, gpu);
    std::jthread dispatcher([&](std::stop_token stop) {
        wsg::serve(edf, *a, [&] { return stop.stop_requested(); });
    });
    auto wait = [](auto done) {
        const auto limit = mono_ns() + 3'000'000'000;
        while (!done()) {
            check(mono_ns() < limit, "concurrent dispatcher stalled");
            std::this_thread::yield();
        }
    };
    std::atomic<int> active{};
    std::future<void> clients[count];
    for (int i = 0; i < count; ++i) clients[i] = std::async(std::launch::async, [&, i] {
        RtClient c(a.get(), WSG_MODE_B, WSG_GPU, gpu_eng.engine_id_hash());
        wait([&] { c.tick(mono_ns()); return c.ready(); });
        ++active;
        wait([&] { return active == count; });
        auto& slot = a->slots[c.index];
        const auto epoch = c.epoch;
        float samples[kHop / 2]{}, out[kHop / 2];
        samples[0] = float(i + 1);
        for (unsigned n = 1; n <= 16; ++n) {
            c.tick(mono_ns());
            for (int j = 0; j < 2; ++j)
                check(c.stream(samples, out, kHop / 2, UINT64_MAX), "wave submission");
            wait([&] { return wsg_load(&slot.stream.wet_cursor) == n * kHop; });
            check(slot.stream.wet_ring[((n - 1) * kHop) % WSG_RING] == .5f * samples[0], "lane mixup");
            c.suspend(true, RtClient::Pause::Bypass);
            check(wsg_state(&slot.ctrl) == WSG_SUSPENDED, "pause lost");
            c.suspend(false);
            check(c.ready() && c.epoch == epoch && slot.ctrl.backend == WSG_GPU &&
                  slot.ctrl.mode == WSG_MODE_B, "Live Lock changed binding");
        }
        for (int j = 0; j < 3; ++j) c.timeout(mono_ns());
        c.tick(mono_ns());
        check(c.locked() && wsg_state(&slot.ctrl) == WSG_SUSPENDED, "timeout lock lost");
        c.release();
    });
    for (auto& client : clients) client.get();
    wait([&] { return !wsg_load(&h.reserved_slots); });
    check(wsg_load(&h.dispatched) == count * 16 && wsg_load(&h.reserve_doorbell) == count &&
          wsg_load(&h.used_cost_units) == 0u, "dropped or repeated request");
}

void rt_hardening_regressions(const std::string& cpu_so, const std::string& gpu_so,
                              const std::string& pack_path, const std::filesystem::path& dir) {
    // 1. [RT-P0-5] Multi-engine 1 ns interleaved deadlines must cluster into 2 batches (not 8).
    {
        Recorder e0, e1;
        e0.bk = WSG_CPU; e0.mask = WSG_ACCEL_MODE_BIT_A; e0.hash = 1001;
        e1.bk = WSG_GPU; e1.mask = WSG_ACCEL_MODE_BIT_A; e1.hash = 1002;
        auto a = test::make_arena({.units = 8, .engines = 2, .caps = WSG_CPU | WSG_GPU});
        wsg::EdfScheduler edf(*a, std::vector<wsg::Backend*>{&e0, &e1});
        uint64_t now = 10;
        edf.step(now);
        for (int i = 0; i < 8; ++i) {
            WsgSlotSpec sp{};
            sp.mode = WSG_MODE_A;
            sp.backend = (i & 1) ? WSG_GPU : WSG_CPU;
            sp.sample_rate = 48000u;
            sp.channels = 1u;
            sp.engine_id_hash = (i & 1) ? 1002u : 1001u;
            check(wsg_claim_spec(a.get(), i, &sp, uint64_t(i + 1), a->header.session_id, nullptr),
                  "cluster claim");
        }
        edf.step(++now);
        for (int i = 0; i < 8; ++i) {
            check(wsg_enter(a.get(), i, a->header.session_id, wsg_generation(&a->slots[i].ctrl), uint64_t(i + 1)),
                  "cluster enter");
            check(wsg_move(&a->slots[i].ctrl, WSG_RESERVED, WSG_ACTIVE), "cluster activate");
            WsgRequest req{};
            req.seq = 1;
            req.deadline_ns = 1'000'000ULL + uint64_t(i); // 1 ns interleaving across engines
            req.sample_rate = 48000u;
            req.channels = 1u;
            wsg_post(&a->slots[i], &req);
            wsg_leave(&a->slots[i]);
        }
        edf.step(++now);
        check(e0.batches == 1u && e1.batches == 1u &&
              e0.order == std::vector<int>({0, 2, 4, 6}) &&
              e1.order == std::vector<int>({1, 3, 5, 7}),
              "1ns interleaved multi-engine deadlines shattered SIMD/GPU batches");
    }

    // 2. [RT-P1-4] Sample-rate scaled cost_units (96 kHz -> 2x, 192 kHz -> 4x).
    {
        Recorder cpu;
        cpu.units = 2;
        auto a = test::make_arena({.units = 6});
        wsg::EdfScheduler edf(*a, cpu);
        uint64_t now = 10;
        edf.step(now);
        WsgSlotSpec sp96{};
        sp96.mode = WSG_MODE_A; sp96.backend = WSG_CPU; sp96.sample_rate = 96000u; sp96.channels = 1u;
        check(wsg_claim_spec(a.get(), 0, &sp96, 1, a->header.session_id, nullptr), "96k claim");
        edf.step(++now);
        check(wsg_state(&a->slots[0].ctrl) == WSG_RESERVED &&
              a->slots[0].ctrl.cost_units == 4u &&
              a->header.used_cost_units == 4u, "96k did not scale cost_units 2x");
        // Second 96 kHz slot needs 4 units, exceeding remaining 2 units -> WSG_NO_QUOTA.
        check(wsg_claim_spec(a.get(), 1, &sp96, 2, a->header.session_id, nullptr), "96k over claim");
        edf.step(++now);
        check(wsg_state(&a->slots[1].ctrl) == WSG_REJECTED &&
              a->slots[1].ctrl.reject_reason == WSG_NO_QUOTA, "96k over-budget admitted");
    }

    // 3. [RT-P1-6] Mode-B segment_gen discontinuity invokes reset(lane); Mode-A invalid payload delivers WSG_REPLY_INVALID.
    {
        wsg::LockedModel m(pack_path);
        wsg::DynamicEngineBackend cpu_eng(cpu_so, {}, m.view(), 1, {});
        wsg::EngineDispatch disp(cpu_eng);

        auto a = test::make_arena({.units = 4});
        wsg::EdfScheduler edf(*a, disp);
        uint64_t now = 10;
        edf.step(now);

        // Slot 0: Mode-A bad payload size -> engine returns WSG_REPLY_INVALID -> delivered to client mailbox!
        WsgSlotSpec spa{};
        spa.mode = WSG_MODE_A; spa.backend = WSG_CPU; spa.sample_rate = 48000u; spa.channels = 1u;
        check(wsg_claim_spec(a.get(), 0, &spa, 11, a->header.session_id, nullptr), "spy claim A");
        // Slot 1: Mode-B segment_gen jump -> reset(lane) called even with contiguous cursor!
        WsgSlotSpec spb{};
        spb.mode = WSG_MODE_B; spb.backend = WSG_CPU; spb.sample_rate = 48000u; spb.channels = 1u;
        spb.hop_frames = kHop; spb.delay_frames = kDelay;
        check(wsg_claim_spec(a.get(), 1, &spb, 12, a->header.session_id, nullptr), "spy claim B");
        edf.step(++now);
        const uint64_t resets_after_admit = disp.lane_resets(1);

        for (int i : {0, 1}) {
            check(wsg_enter(a.get(), i, a->header.session_id, wsg_generation(&a->slots[i].ctrl), uint64_t(11 + i)),
                  "spy enter");
            check(wsg_move(&a->slots[i].ctrl, WSG_RESERVED, WSG_ACTIVE), "spy active");
            wsg_leave(&a->slots[i]);
        }
        // Post invalid 16-byte Mode-A payload on slot 0 and hop 1 (segment_gen = 1) on slot 1.
        {
            check(wsg_enter(a.get(), 0, a->header.session_id, wsg_generation(&a->slots[0].ctrl), 11), "enter0");
            WsgRequest bad_req{};
            bad_req.seq = 1;
            bad_req.deadline_ns = 5000;
            bad_req.payload_bytes = 16; // test_engine expects sizeof(ModeARequest) == 776
            wsg_post(&a->slots[0], &bad_req);
            wsg_leave(&a->slots[0]);

            check(wsg_enter(a.get(), 1, a->header.session_id, wsg_generation(&a->slots[1].ctrl), 12), "enter1");
            wsg_store(&a->slots[1].stream.segment_gen, 1u);
            a->slots[1].stream.hop_deadlines[0] = 5000;
            wsg_store(&a->slots[1].stream.in_cursor, kHop);
            wsg_leave(&a->slots[1]);
        }
        edf.step(++now);
        edf.step(now += 50000);
        {
            check(wsg_enter(a.get(), 0, a->header.session_id, wsg_generation(&a->slots[0].ctrl), 11), "recv0");
            WsgReply rep{};
            check(wsg_receive(&a->slots[0], &rep) && rep.seq == 1 && rep.status == WSG_REPLY_INVALID,
                  "WSG_REPLY_INVALID was swallowed instead of delivered");
            wsg_leave(&a->slots[0]);
        }
        check(wsg_load(&a->slots[1].stream.wet_cursor) == kHop &&
              disp.lane_resets(1) == resets_after_admit,
              "unexpected reset on first segment");
        // Now bump segment_gen (simulating client ring recovery after dry fallback) while keeping cursor contiguous!
        {
            check(wsg_enter(a.get(), 1, a->header.session_id, wsg_generation(&a->slots[1].ctrl), 12), "enter1b");
            wsg_store(&a->slots[1].stream.segment_gen, 2u);
            a->slots[1].stream.hop_deadlines[1] = 6000;
            wsg_store(&a->slots[1].stream.in_cursor, 2 * kHop);
            wsg_leave(&a->slots[1]);
        }
        edf.step(++now);
        edf.step(now += 50000);
        check(wsg_load(&a->slots[1].stream.wet_cursor) == 2 * kHop &&
              disp.lane_resets(1) == resets_after_admit + 1u,
              "segment_gen discontinuity did not reset Mode-B lane");
    }

    // 4. [RT-P0-5] Async Mode-B error reply advances consumed_cursor (no infinite loop) & stuck flight times out cleanly.
    {
        wsg::LockedModel m(pack_path);
        wsg::DynamicEngineBackend gpu_eng(gpu_so, {}, m.view(), 1, {});
        wsg::EngineDispatch gpu(gpu_eng, 4, 4);
        gpu.set_flight_timeout_ns(2'000'000ULL); // 2 ms circuit-breaker timeout
        auto a = test::make_arena({.units = 8, .engines = 1, .caps = WSG_GPU});
        wsg::EdfScheduler edf(*a, gpu);
        uint64_t now = mono_ns();
        edf.step(now);
        WsgSlotSpec sp{};
        sp.mode = WSG_MODE_B; sp.backend = WSG_GPU; sp.sample_rate = 48000u; sp.channels = 1u;
        sp.hop_frames = kHop; sp.delay_frames = kDelay;
        check(wsg_claim_spec(a.get(), 0, &sp, 21, a->header.session_id, nullptr), "async err claim");
        edf.step(++now);
        check(wsg_enter(a.get(), 0, a->header.session_id, wsg_generation(&a->slots[0].ctrl), 21) &&
              wsg_move(&a->slots[0].ctrl, WSG_RESERVED, WSG_ACTIVE), "async err active");
        // Submit sentinel -777.0f -> async engine completes with WSG_REPLY_ERROR.
        a->slots[0].stream.in_ring[0] = -777.0f;
        a->slots[0].stream.hop_deadlines[0] = now + 1'000'000ULL;
        wsg_store(&a->slots[0].stream.in_cursor, kHop);
        wsg_leave(&a->slots[0]);
        edf.step(++now);
        check(gpu.busy(0), "async error hop not submitted");
        while (gpu.busy(0)) {
            usleep(50);
            edf.step(mono_ns());
        }
        check(wsg_load(&a->slots[0].stream.consumed_cursor) == kHop &&
              wsg_load(&a->slots[0].stream.wet_cursor) == 0u &&
              !edf.step(mono_ns()),
              "async Mode-B error failed to advance consumed_cursor or spun infinitely");

        // Submit sentinel -999.0f -> async flight never completes; revoke slot and verify timeout frees slot & quota!
        check(wsg_enter(a.get(), 0, a->header.session_id, wsg_generation(&a->slots[0].ctrl), 21), "hang enter");
        a->slots[0].stream.in_ring[kHop] = -999.0f;
        a->slots[0].stream.hop_deadlines[1] = mono_ns() + 1'000'000ULL;
        wsg_store(&a->slots[0].stream.in_cursor, 2 * kHop);
        wsg_leave(&a->slots[0]);
        edf.step(mono_ns());
        check(gpu.busy(0), "hang hop not submitted");
        check(wsg_enter(a.get(), 0, a->header.session_id, wsg_generation(&a->slots[0].ctrl), 21), "revoke enter");
        wsg_revoke(&a->slots[0].ctrl);
        wsg_leave(&a->slots[0]);
        usleep(3500);
        edf.step(mono_ns());
        edf.step(mono_ns() + 1);
        check(!gpu.busy(0) && wsg_state(&a->slots[0].ctrl) == WSG_FREE &&
              a->header.reserved_slots == 0u && a->header.used_cost_units == 0u,
              "hung async flight leaked slot or quota past timeout");
    }

    // 5. [RT-P1-3] EngineRegistry slices per-engine workers < default_cpus.size() without throwing or dropping affinity.
    {
        cpu_set_t allowed{};
        if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
            std::vector<int> avail;
            for (int c = 0; c < CPU_SETSIZE && avail.size() < 2; ++c)
                if (CPU_ISSET(c, &allowed)) avail.push_back(c);
            if (avail.size() >= 2) {
                wsg::EngineRegistryManifest man{};
                wsg::EngineManifestEntry e0{}, e1{};
                e0.id = "openwsg.test.generic_cpu";
                e0.engine_path = cpu_so;
                e0.model_path = pack_path;
                e0.workers = 0; // inherits default_workers == 2
                e1.id = "openwsg.test.async_gpu";
                e1.engine_path = gpu_so;
                e1.model_path = pack_path;
                e1.workers = 1; // slices 1 core from 2-core default_cpus!
                man.engines.push_back(e0);
                man.engines.push_back(e1);
                wsg::EngineRegistry reg(man, 2, avail);
                check(reg.count() == 2u &&
                      (reg.backend_caps_mask() == (WSG_BACKEND_CAP_BIT(WSG_CPU) | WSG_BACKEND_CAP_BIT(WSG_GPU))) &&
                      reg.items()[0].assigned_cpus.size() == 2u &&
                      reg.items()[1].assigned_cpus.size() == 1u,
                      "EngineRegistry dropped CPU slice for per-engine workers < default_cpus");
            }
        }
    }

    // 6. [RT-P0-1] ScopedTempArenaPath + custom build_calibration_request (1552B) + Mode-B-only calibration,
    //    never touching a sentinel live arena file!
    {
        const auto sentinel_path = (dir / "sentinel_live_arena").string();
        {
            std::ofstream s(sentinel_path, std::ios::binary);
            s << "LIVE_ARENA_DO_NOT_TOUCH";
        }
        wsg::LockedModel m(pack_path);
        wsg::DynamicEngineBackend gpu_eng(gpu_so, {}, m.view(), 1, {});
        check(gpu_eng.has_calibration_builder(), "missing custom build_calibration_request");
        WsgRequest probe{};
        check(gpu_eng.build_calibration_request(0, 1, 48000u, 192u, &probe) == 0 &&
              probe.payload_bytes == 1552u, "custom calibration request size mismatch");
        wsg::EngineDispatch gpu_disp(gpu_eng, 4, 4);
        {
            wsg::ScopedTempArenaPath temp(99u);
            check(temp.path != sentinel_path, "temp arena collided");
            auto trial = wsg::benchmark(temp.path, gpu_disp, 4, -1);
            check(!trial.infer.ns.empty(), "custom build_calibration_request benchmark failed");
        }
        std::ifstream verify_sentinel(sentinel_path, std::ios::binary);
        std::string content{std::istreambuf_iterator<char>(verify_sentinel), {}};
        check(content == "LIVE_ARENA_DO_NOT_TOUCH", "calibration corrupted sentinel arena");
    }
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 3, "usage: scheduler CPU_ENGINE_SO GPU_ENGINE_SO");
    char tmp[] = "/tmp/openwsg-sched-XXXXXX";
    check(::mkdtemp(tmp) != nullptr, "mkdtemp");
    const std::filesystem::path dir(tmp);
    const auto pack_path = model_fixture::install(dir, model_fixture::image(0.5f));
    struct Cleanup {
        std::filesystem::path d;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(d, ec); }
    } cleanup{dir};

    concurrent_clients(argv[2], pack_path);
    split_hops(argv[1], pack_path);
    multi_engine_cost_units(argv[1], argv[2], pack_path);
    backend_auto_gpu_priority();
    mixed_claims();
    restart_quota();
    rt_hardening_regressions(argv[1], argv[2], pack_path, dir);

    // Device flight fence + EDF ordering + lease reap + claiming pin + quarantine.
    wsg::LockedModel m(pack_path);
    wsg::DynamicEngineBackend gpu_eng(argv[2], {}, m.view(), 1, {});
    wsg::EngineDispatch gpu(gpu_eng, 1, 4);
    Recorder cpu;
    auto a = test::make_arena({.units = 4, .engines = 2, .caps = WSG_CPU | WSG_GPU});
    auto& h = a->header;
    wsg::EdfScheduler edf(*a, std::vector<wsg::Backend*>{&cpu, &gpu});
    uint64_t t = 1;
    edf.step(t);
    auto* s = a->slots;
    auto claim = [&](int i, unsigned mode, unsigned backend) {
        WsgSlotSpec sp{};
        sp.mode = mode; sp.backend = backend; sp.sample_rate = 48000u; sp.channels = 1u;
        sp.hop_frames = (mode == WSG_MODE_B) ? kHop : 0u;
        sp.delay_frames = (mode == WSG_MODE_B) ? kDelay : 0u;
        check(wsg_claim_spec(a.get(), i, &sp, i + 1, h.session_id, nullptr), "claim failed");
    };
    auto pin = [&](int i) {
        check(wsg_enter(a.get(), i, h.session_id, wsg_generation(&s[i].ctrl), i + 1), "pin failed");
    };
    auto move = [&](int i, unsigned from, unsigned to) {
        pin(i);
        check(wsg_move(&s[i].ctrl, from, to), "invalid transition");
        wsg_leave(&s[i]);
    };
    auto wave = [&](int i, uint64_t deadline) {
        pin(i);
        auto& b = s[i].stream;
        b.in_ring[0] = 1.f;
        b.hop_deadlines[0] = deadline;
        wsg_store(&b.in_cursor, kHop);
        wsg_leave(&s[i]);
    };

    auto& c = s[0].ctrl;
    claim(0, WSG_MODE_B, WSG_GPU);
    check(!wsg_move(&c, WSG_REQUESTED, WSG_ACTIVE), "bypassed admission");
    edf.step(++t);
    check(!wsg_move(&c, WSG_RESERVED, WSG_ACTIVE), "activation without pin");
    move(0, WSG_RESERVED, WSG_ACTIVE);
    wave(0, 1000);
    edf.step(++t);
    check(gpu.busy(0), "missing GPU flight");
    move(0, WSG_ACTIVE, WSG_REVOKING);
    check(!wsg_move(&c, WSG_REVOKING, WSG_FREE), "unfenced reuse");
    claim(1, WSG_MODE_B, WSG_GPU);
    edf.step(++t);
    check(wsg_state(&c) == WSG_REVOKING && wsg_generation(&c) == 1 &&
          h.reserved_slots == 1 && wsg_state(&s[1].ctrl) == WSG_REJECTED &&
          s[1].ctrl.reject_reason == WSG_NO_QUOTA, "flight released GPU quota early");
    move(1, WSG_REJECTED, WSG_REVOKING);
    while (gpu.busy(0)) {
        usleep(50);
        gpu.poll(*a, mono_ns());
    }
    check(!gpu.busy(0) && !h.dispatched && !s[0].stream.wet_cursor, "published revoked work");
    edf.step(++t);
    check(wsg_state(&c) == WSG_FREE && wsg_generation(&c) == 2 &&
          !s[0].stream.in_ring[0] && !h.reserved_slots && !h.used_cost_units, "GPU page not scrubbed");

    // EDF ordering + suspended quota + lease reap + claiming pin + final generation quarantine.
    auto a2 = test::make_arena({.units = 3});
    auto& h2 = a2->header;
    Recorder cpu2;
    wsg::EdfScheduler edf2(*a2, cpu2);
    auto* s2 = a2->slots;
    auto claim2 = [&](int i, unsigned mode) {
        WsgSlotSpec sp{};
        sp.mode = mode; sp.backend = WSG_CPU; sp.sample_rate = 48000u; sp.channels = 1u;
        sp.hop_frames = (mode == WSG_MODE_B) ? kHop : 0u;
        check(wsg_claim_spec(a2.get(), i, &sp, i + 1, h2.session_id, nullptr), "claim2");
    };
    auto pin2 = [&](int i) {
        check(wsg_enter(a2.get(), i, h2.session_id, wsg_generation(&s2[i].ctrl), i + 1), "pin2");
    };
    auto move2 = [&](int i, unsigned from, unsigned to) {
        pin2(i); check(wsg_move(&s2[i].ctrl, from, to), "move2"); wsg_leave(&s2[i]);
    };
    auto post2 = [&](int i, uint64_t seq, uint64_t deadline) {
        pin2(i); WsgRequest r{}; r.seq = seq; r.deadline_ns = deadline; wsg_post(&s2[i], &r); wsg_leave(&s2[i]);
    };
    auto wave2 = [&](int i, uint64_t deadline) {
        pin2(i); s2[i].stream.in_ring[0] = 1.f; s2[i].stream.hop_deadlines[0] = deadline;
        wsg_store(&s2[i].stream.in_cursor, kHop); wsg_leave(&s2[i]);
    };
    t = 1;
    edf2.step(t);
    claim2(0, WSG_MODE_A); claim2(1, WSG_MODE_B); claim2(2, WSG_MODE_A);
    edf2.step(++t);
    for (int i = 0; i < 3; ++i) move2(i, WSG_RESERVED, WSG_ACTIVE);
    post2(0, 1, 3000); wave2(1, 2000); post2(2, 1, 5000); post2(2, 2, 1000);
    edf2.step(++t);
    check(cpu2.batches == 3 && cpu2.order == std::vector<int>({2, 1, 0}), "latest-window EDF");
    post2(0, 2, 4000); post2(2, 3, 500);
    move2(1, WSG_ACTIVE, WSG_SUSPENDED);
    move2(2, WSG_ACTIVE, WSG_SUSPENDED);
    claim2(3, WSG_MODE_A);
    edf2.step(++t);
    check(cpu2.order.size() == 4 && cpu2.order.back() == 0 && h2.active_slots == 1 &&
          h2.reserved_slots == 3 && wsg_state(&s2[3].ctrl) == WSG_REJECTED &&
          s2[3].ctrl.reject_reason == WSG_NO_QUOTA, "suspended work or quota lost");
    move2(3, WSG_REJECTED, WSG_REVOKING);
    move2(2, WSG_SUSPENDED, WSG_REVOKING);
    move2(1, WSG_SUSPENDED, WSG_REVOKING);

    auto& c2 = s2[0].ctrl;
    pin2(0);
    wsg_store(&c2.lease_cursor, 2);
    edf2.step(++t);
    t += WSG_LEASE_NS;
    edf2.step(t - 1);
    check(wsg_state(&c2) == WSG_ACTIVE && !h2.reaped && h2.healthy_since_ns == t - 1,
          "premature reap or stale heartbeat window");
    edf2.step(t);
    check(c2.gate == wsg_gate(1, unsigned(WSG_REVOKING) | WSG_PIN) && h2.reaped == 1 &&
          h2.reserved_slots == 1 && !recycle(s2[0]), "reap ignored live callback");
    wsg_leave(&s2[0]);
    edf2.step(++t);
    check(c2.gate == wsg_gate(2, WSG_FREE) && !h2.reserved_slots, "callback fence leaked");

    const auto claim_gate = wsg_gate(2, unsigned(WSG_CLAIMING) | WSG_PIN);
    check(wsg_gate_cas(&c2, wsg_gate(2, WSG_FREE), claim_gate), "claim preemption");
    edf2.step(++t);
    t += WSG_LEASE_NS;
    edf2.step(t);
    check(c2.gate == wsg_gate(2, unsigned(WSG_REVOKING) | WSG_PIN) && !c2.binding_epoch &&
          !wsg_gate_cas(&c2, claim_gate, wsg_gate(2, WSG_REQUESTED)), "claiming pin lost");
    wsg_leave(&s2[0]);
    edf2.step(++t);
    check(c2.gate == wsg_gate(3, WSG_FREE), "claimant fence leaked");
    c2.gate = wsg_gate(WSG_GEN_MAX, WSG_FREE);
    claim2(0, WSG_MODE_A);
    edf2.step(++t);
    pin2(0);
    check(wsg_revoke(&c2), "final generation revoke");
    edf2.step(++t);
    check(h2.reserved_slots == 1, "final generation lost pin fence");
    wsg_leave(&s2[0]);
    edf2.step(++t);
    check(c2.gate == wsg_gate(WSG_GEN_MAX, WSG_REVOKING) && !recycle(s2[0]) &&
          !h2.reserved_slots, "final generation wrapped or leaked quota");

    std::puts("{\"split_hops\":8,\"corrupt_shm_recovery\":true,\"concurrent_clients\":8,"
              "\"multi_engine_cost_units\":true,\"edf_order\":[2,1,0],\"latest_only\":true,"
              "\"async_gpu_fence\":true,\"suspended_quota\":true,\"restart_quota\":true,"
              "\"lease_ns\":500000000,\"claiming_pin\":true,\"mixed_claims\":true,"
              "\"generation_quarantine\":true,\"heartbeat_gap_reset\":true}");
} catch (const std::exception& e) {
    std::fprintf(stderr, "scheduler: %s\n", e.what());
    return 1;
}

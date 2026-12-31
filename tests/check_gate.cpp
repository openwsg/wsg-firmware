#include "rt_client.hpp"
#include "shm_fixture.hpp"
#include <array>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace {
uint64_t now() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

bool incompatible_client() {
    auto map = test::make_arena({.now = now()});
    auto snapshot = std::make_unique<WsgArena>();
    auto& h = map->header;
    auto& active = map->slots[1].ctrl;
    active.gate = wsg_gate(1, WSG_ACTIVE);
    active.session_id = active.binding_epoch = 1;
    auto reject = [&] {
        std::memcpy(snapshot.get(), map.get(), sizeof(WsgArena));
        RtClient c(map.get());
        c.tick(h.heartbeat_mono_ns);
        return c.index < 0 && !wsg_compatible(&h) &&
               !wsg_claim(map.get(), 0, WSG_MODE_A, WSG_CPU, 1) &&
               !wsg_enter(map.get(), 1, 1, 1, 1) &&
               !std::memcmp(snapshot.get(), map.get(), sizeof(WsgArena));
    };
    for (auto version : {1u, 2u, 4u}) {
        h.abi_version = version;
        if (!reject()) return false;
    }
    h.abi_version = WSG_ABI_VERSION;
    for (auto bytes : {sizeof(WsgArena) - 1, sizeof(WsgArena) + 1}) {
        h.arena_bytes = bytes;
        if (!reject()) return false;
    }
    h.arena_bytes = sizeof(WsgArena);
    h.magic ^= 1;
    if (!reject()) return false;
    h.magic = WSG_MAGIC;
    RtClient c(map.get());
    c.tick(h.heartbeat_mono_ns);
    return c.index == 0 && wsg_state(&map->slots[0].ctrl) == WSG_REQUESTED;
}
} // namespace

// Exercise multi-engine unified cost-unit quota admission (CPU=1 unit, GPU=4 units).
// Usage: check_gate ARENA_PATH TOTAL_COST_UNITS EXPECTED_ENGINES
int main(int argc, char** argv) {
    if (argc != 4) return 2;
    const uint32_t total_units = uint32_t(std::stoi(argv[2]));
    const uint32_t expected_engines = uint32_t(std::stoi(argv[3]));
    if (total_units < 8 || total_units > 64 || expected_engines < 1 || expected_engines > WSG_MAX_ENGINES)
        return 2;
    if (!incompatible_client()) return 3;
    const auto end = now() + 3'000'000'000;
    int fd = -1;
    struct stat st{};
    do {
        if (fd < 0) fd = open(argv[1], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0 && !fstat(fd, &st) && st.st_size == sizeof(WsgArena)) break;
        usleep(500);
    } while (now() < end);
    if (st.st_size != sizeof(WsgArena)) return 4;
    auto* arena = static_cast<WsgArena*>(
        mmap(nullptr, sizeof(WsgArena), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    if (arena == MAP_FAILED) return 5;
    const auto& h = arena->header;
    while (!wsg_load(&h.heartbeat_mono_ns) && now() < end) usleep(500);
    if (!wsg_load(&h.heartbeat_mono_ns) || !wsg_compatible(&h) ||
        wsg_load(&h.total_cost_units) != total_units ||
        wsg_load(&h.engine_count) != expected_engines) return 6;

    // Admit 4 GPU lanes (4 * 4 = 16 units) + remaining CPU lanes (1 unit each), then verify N+1 gets NoQuota.
    const uint32_t gpu_lanes = expected_engines >= 2 ? 4u : 0u;
    const uint32_t cpu_lanes = total_units - gpu_lanes * 4u;
    std::array<std::optional<RtClient>, WSG_SLOTS> clients;
    int n = 0;
    auto wait_decision = [&](RtClient& c) {
        do {
            const auto t = now();
            for (int j = 0; j < n; ++j) clients[j]->tick(t);
            if (c.ready() || (c.valid() && wsg_state(&arena->slots[c.index].ctrl) == WSG_REJECTED))
                return true;
            usleep(100);
        } while (now() < end);
        return false;
    };
    const uint64_t gpu_hash = wsg_fnv1a64("openwsg.test.async_gpu");
    const uint64_t cpu_hash = wsg_fnv1a64("openwsg.test.generic_cpu");
    for (uint32_t i = 0; i < gpu_lanes; ++i) {
        auto& c = clients[n++].emplace(arena, WSG_MODE_B, WSG_GPU, gpu_hash);
        if (!wait_decision(c) || !c.ready() || arena->slots[c.index].ctrl.cost_units != 4u) return 7;
    }
    for (uint32_t i = 0; i < cpu_lanes; ++i) {
        auto& c = clients[n++].emplace(arena, WSG_MODE_A, WSG_CPU, cpu_hash);
        if (!wait_decision(c) || !c.ready() || arena->slots[c.index].ctrl.cost_units != 1u) return 8;
    }
    if (wsg_load(&h.used_cost_units) != total_units) return 9;
    {
        auto& over = clients[n++].emplace(arena, WSG_MODE_A, WSG_CPU, cpu_hash);
        if (!wait_decision(over) || !over.valid() ||
            wsg_state(&arena->slots[over.index].ctrl) != WSG_REJECTED ||
            arena->slots[over.index].ctrl.reject_reason != WSG_NO_QUOTA) return 10;
    }
    {
        auto& bad_eng = clients[n++].emplace(arena, WSG_MODE_A, WSG_CPU, wsg_fnv1a64("openwsg.nonexistent"));
        if (!wait_decision(bad_eng) || !bad_eng.valid() ||
            wsg_state(&arena->slots[bad_eng.index].ctrl) != WSG_REJECTED ||
            arena->slots[bad_eng.index].ctrl.reject_reason != WSG_NO_ENGINE) return 11;
    }
    for (int i = 0; i < n; ++i) clients[i]->release();
    munmap(arena, sizeof(*arena));
    std::printf("{\"total_cost_units\":%u,\"admitted_gpu_4u\":%u,\"admitted_cpu_1u\":%u,"
                "\"over_budget\":\"NoQuota\",\"unknown_engine\":\"NoEngine\","
                "\"client_rejects_v1_v2_v4_size_magic\":true}\n",
                total_units, gpu_lanes, cpu_lanes);
}

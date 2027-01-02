#pragma once
#include "rt_claim.hpp"
#include <memory>

namespace test {
struct ArenaConfig {
    uint32_t units = 64, engines = 1, caps = WSG_CPU;
    uint64_t now = 1, session = 1, generation = 1;
};

inline std::unique_ptr<WsgArena> make_arena(ArenaConfig config = {}) {
    auto arena = std::make_unique<WsgArena>();
    auto& h = arena->header;
    h.magic = WSG_MAGIC;
    h.abi_version = WSG_ABI_VERSION;
    h.arena_bytes = sizeof(WsgArena);
    h.session_id = config.session;
    h.healthy_since_ns = h.heartbeat_mono_ns = config.now;
    h.total_cost_units = config.units;
    h.used_cost_units = 0;
    h.engine_count = config.engines;
    h.backend_caps_mask = config.caps;
    for (auto& slot : arena->slots) {
        slot.ctrl.gate = wsg_gate(config.generation, WSG_FREE);
        slot.ctrl.owner_token = wsg_claim_detail::free_cursor(config.generation);
        slot.ctrl.lease_cursor = wsg_claim_detail::free_cursor(config.generation);
        wsg_mail_init(&slot.mailbox);
    }
    return arena;
}
} // namespace test

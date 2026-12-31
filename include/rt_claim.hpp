#pragma once

#include "wsg_compute_abi.h"
#include <atomic>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace wsg_claim_detail {
// A v3 lease cursor is not live until admission. The daemon seeds it with
// the FREE generation. An interrupted claimant can then publish its owner
// with a single CAS, even before taking a pin, without writing into a later
// tenant. Untagged arenas continue to use the original ABI helper.
constexpr uint64_t free_cursor(uint64_t generation) noexcept {
    return (UINT64_C(0xf1) << 56) | generation;
}

constexpr uint64_t owner_tag = UINT64_C(0xc1) << 56;
constexpr uint64_t pid_mask = (UINT64_C(1) << 24) - 1;
inline bool is_claim_owner(uint64_t cursor) noexcept {
    return (cursor >> 56) == (owner_tag >> 56) && (cursor & pid_mask);
}

// Called only at client construction or by the daemon after expiry. A PID
// from a different namespace cannot establish that a writer has exited.
inline uint64_t owner_token(pid_t pid) noexcept {
    struct stat ns{};
    // The Linux x86-64 syscall keeps the client free of stat@GLIBC_2.33.
    if (pid <= 0 || uint64_t(pid) > pid_mask || syscall(SYS_stat, "/proc/self/ns/pid", &ns) ||
        !ns.st_ino || ns.st_ino > UINT32_MAX) return 0;
    return owner_tag | (uint64_t(ns.st_ino) << 24) | uint64_t(pid);
}

// Keep PID:serial intact. Exhaustion must not restart the process serial at
// one or carry into the PID. A wider counter keeps the RT path retry-free.
inline uint64_t allocate_epoch(pid_t pid, std::atomic<uint64_t>& next) noexcept {
    const auto serial = next.fetch_add(1, std::memory_order_relaxed);
    if (!serial || serial > UINT32_MAX) {
        next.store(UINT64_C(1) << 32, std::memory_order_relaxed);
        return 0;
    }
    return (uint64_t(pid) << 32) | serial;
}

inline bool pin_claim(WsgControl& c, uint64_t generation, uint64_t owner) noexcept {
    auto expected = free_cursor(generation);
    const auto claim = wsg_gate(generation, WSG_CLAIMING);
    return __atomic_compare_exchange_n(&c.lease_cursor, &expected, owner, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
           wsg_gate_cas(&c, claim, claim | WSG_PIN);
}

inline bool claim_slot(WsgArena& a, int i, const WsgSlotSpec& spec, uint64_t owner,
                       uint64_t epoch, uint64_t session, uint64_t& generation) noexcept {
    auto& c = a.slots[i].ctrl;
    const auto gate = wsg_load(&c.gate);
    const auto gen = gate >> WSG_GEN_SHIFT;
    if (!gen || gate != wsg_gate(gen, WSG_FREE)) return false;
    if (!owner || wsg_load(&c.lease_cursor) != free_cursor(gen)) {
        return wsg_load(&c.gate) == gate &&
               wsg_claim_spec(&a, i, &spec, epoch, session, &generation);
    }
    auto live = [&] {
        return wsg_load(&a.header.heartbeat_mono_ns) && wsg_load(&a.header.session_id) == session;
    };
    if (!live() || !wsg_gate_cas(&c, gate, gate | WSG_CLAIMING) || !pin_claim(c, gen, owner))
        return false;
    wsg_store(&c.session_id, session);
    wsg_store(&c.binding_epoch, epoch);
    c.mode = spec.mode;
    c.backend = spec.backend;
    c.reject_reason = WSG_OK;
    c.cost_units = 0;
    c.engine_id_hash = spec.engine_id_hash;
    c.model_sha256_prefix = spec.model_sha256_prefix;
    c.sample_rate = spec.sample_rate;
    c.channels = spec.channels;
    c.hop_frames = spec.hop_frames;
    c.delay_frames = spec.delay_frames;
    c.engine_slot = 0;
    const auto pinned = wsg_gate(gen, WSG_CLAIMING) | WSG_PIN;
    if (!live() || !wsg_gate_cas(&c, pinned, wsg_gate(gen, WSG_REQUESTED))) {
        const auto revoked = wsg_gate(gen, WSG_REVOKING);
        if (!wsg_gate_cas(&c, pinned, revoked))
            wsg_gate_cas(&c, revoked | WSG_PIN, revoked);
        return false;
    }
    generation = gen;
    __atomic_fetch_add(&a.header.reserve_doorbell, 1, __ATOMIC_RELEASE);
    return true;
}

inline bool claim_slot(WsgArena& a, int i, uint32_t mode, uint32_t backend, uint64_t owner,
                       uint64_t epoch, uint64_t session, uint64_t& generation) noexcept {
    WsgSlotSpec spec{};
    spec.mode = mode;
    spec.backend = backend;
    spec.sample_rate = 48000u;
    spec.channels = 1u;
    spec.hop_frames = (mode == WSG_MODE_B) ? 192u : 0u;
    spec.delay_frames = (mode == WSG_MODE_B) ? 512u : 0u;
    return claim_slot(a, i, spec, owner, epoch, session, generation);
}
} // namespace wsg_claim_detail

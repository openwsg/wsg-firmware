#pragma once

#include "wsg_compute_abi.h"
#include <atomic>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace wsg_claim_detail {
// A v3 owner_token & lease cursor are seeded with the FREE generation.
// An interrupted claimant publishes its owner_token with a single CAS even
// before taking a pin; owner_token remains write-once for the entire slot
// generation so the daemon can safely reclaim crashed pinned processes.
constexpr uint64_t free_cursor(uint64_t generation) noexcept {
    return (UINT64_C(0xf1) << 56) | (generation & ((UINT64_C(1) << 56) - 1u));
}

constexpr uint64_t owner_tag = WSG_OWNER_TOKEN_TAG;
constexpr uint64_t pid_mask = WSG_OWNER_PID_MASK;
inline bool is_claim_owner(uint64_t cursor) noexcept {
    return wsg_is_owner_token(cursor);
}

// Called only at client construction or by the daemon after expiry. A PID
// from a different namespace cannot establish that a writer has exited.
inline uint64_t owner_token(pid_t pid) noexcept {
    return wsg_probe_owner_token_for_pid(static_cast<int64_t>(pid));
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
    const auto free_tok = free_cursor(generation);
    auto expected_tok = free_tok;
    auto expected_cur = free_tok;
    const auto claim = wsg_gate(generation, WSG_CLAIMING);
    if (wsg_load(&c.owner_token) == free_tok &&
        !__atomic_compare_exchange_n(&c.owner_token, &expected_tok, owner, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
    if (!__atomic_compare_exchange_n(&c.lease_cursor, &expected_cur, owner, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
    if (!wsg_gate_cas(&c, claim, claim | WSG_PIN))
        return false;
    if (!is_claim_owner(wsg_load(&c.owner_token))) wsg_store(&c.owner_token, owner);
    return true;
}

inline bool claim_slot(WsgArena& a, int i, const WsgSlotSpec& spec, uint64_t owner,
                       uint64_t epoch, uint64_t session, uint64_t& generation) noexcept {
    return wsg_claim_spec_ex(&a, i, &spec, owner, true, epoch, session, &generation);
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

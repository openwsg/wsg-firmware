#include <wsg_compute_abi.h>
#include <native/wsg_accel_engine_abi.h>
#include <native/wsg_backend_route.h>
#include <native/wsg_bypass.h>
#include <cstddef>

// Independent Pure-SHM v3 & Engine ABI v2 layout pins.
static_assert(WSG_MAGIC == 0x41475357 && WSG_ABI_VERSION == 3 && WSG_BACKEND_AUTO == 0);
static_assert(WSG_ACCEL_ENGINE_ABI_VERSION == 2);
static_assert(sizeof(WsgHeader) == 128 && offsetof(WsgHeader, magic) == 0 &&
              offsetof(WsgHeader, abi_version) == 4 && offsetof(WsgHeader, arena_bytes) == 8 &&
              offsetof(WsgHeader, session_id) == 16 && offsetof(WsgHeader, total_cost_units) == 48 &&
              offsetof(WsgHeader, used_cost_units) == 52 && offsetof(WsgHeader, engine_count) == 60 &&
              offsetof(WsgHeader, healthy_since_ns) == 120);
static_assert(sizeof(WsgArena) == 6557696 && offsetof(WsgArena, slots) == 4096);
static_assert(sizeof(WsgSlot) == 81920 && offsetof(WsgSlot, ctrl) == 0 &&
              offsetof(WsgSlot, mailbox) == 128 && offsetof(WsgSlot, stream) == 62016);
static_assert(sizeof(WsgControl) == 128 && offsetof(WsgControl, gate) == 0 &&
              offsetof(WsgControl, mode) == 8 && offsetof(WsgControl, backend) == 12 &&
              offsetof(WsgControl, cost_units) == 20 && offsetof(WsgControl, session_id) == 24 &&
              offsetof(WsgControl, binding_epoch) == 32 && offsetof(WsgControl, engine_id_hash) == 48 &&
              offsetof(WsgControl, model_sha256_prefix) == 56 && offsetof(WsgControl, hop_frames) == 88);
static_assert(sizeof(WsgRequest) == 4160 && offsetof(WsgRequest, payload_bytes) == 28 &&
              offsetof(WsgRequest, payload) == 64);
static_assert(sizeof(WsgReply) == 16448 && offsetof(WsgReply, status) == 40 &&
              offsetof(WsgReply, payload_bytes) == 44 && offsetof(WsgReply, payload) == 64);
static_assert(sizeof(WsgBypassLine) == 128 && offsetof(WsgBypassLine, ring_storage) == 0 &&
              offsetof(WsgBypassLine, delay_samples) == 20 && offsetof(WsgBypassLine, cursor) == 24 &&
              offsetof(WsgBypassLine, last_reason) == 32 && offsetof(WsgBypassLine, ramp) == 80);

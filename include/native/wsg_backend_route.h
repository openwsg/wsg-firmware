#ifndef WSG_BACKEND_ROUTE_H
#define WSG_BACKEND_ROUTE_H

/* OpenWSG load-time backend routing state machine (Pure C11 / C++17 / C++20).
 *
 * Enforces the live-sound invariant: a plugin instance binds its compute route
 * ONCE at load/prepare time and NEVER hot-switches across backends during a
 * show (no ACCELD -> LOCAL fallback, no LOCAL -> ACCELD upgrade).
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum WsgRouteKind {
    WSG_ROUTE_UNBOUND        = 0u,
    WSG_ROUTE_ACCELD         = 1u, /* Locked to openwsg-acceld (GPU or CPU via WsgControl::backend) */
    WSG_ROUTE_LOCAL          = 2u, /* Locked to plugin-private local engine */
    WSG_ROUTE_BYPASS_OFFLINE = 3u, /* No acceld and no local engine: locked safe bypass */
    WSG_ROUTE_NO_QUOTA       = 4u  /* Load-time acceld quota refusal: locked safe bypass + warning */
} WsgRouteKind;

typedef struct WsgRouteState {
    uint32_t kind;   /* WsgRouteKind */
    uint32_t locked; /* 0 = unbound, 1 = permanently locked until explicit destroy/reset */
} WsgRouteState;

static inline void wsg_route_reset(WsgRouteState* r) {
    if (!r) return;
    r->kind = (uint32_t)WSG_ROUTE_UNBOUND;
    r->locked = 0u;
}

/* Bind exactly once. Subsequent calls while locked return the immutable route. */
static inline WsgRouteKind wsg_route_bind_once(WsgRouteState* r, bool arena_alive,
                                               bool has_local_engine) {
    if (!r) return WSG_ROUTE_BYPASS_OFFLINE;
    if (r->locked) return (WsgRouteKind)r->kind;
    if (arena_alive) {
        r->kind = (uint32_t)WSG_ROUTE_ACCELD;
    } else if (has_local_engine) {
        r->kind = (uint32_t)WSG_ROUTE_LOCAL;
    } else {
        r->kind = (uint32_t)WSG_ROUTE_BYPASS_OFFLINE;
    }
    r->locked = 1u;
    return (WsgRouteKind)r->kind;
}

/* Record an initial load-time quota refusal from acceld (never falls back to LOCAL). */
static inline void wsg_route_mark_no_quota(WsgRouteState* r) {
    if (!r || !r->locked || r->kind != (uint32_t)WSG_ROUTE_ACCELD) return;
    r->kind = (uint32_t)WSG_ROUTE_NO_QUOTA;
}

static inline WsgRouteKind wsg_route_kind(const WsgRouteState* r) {
    return r ? (WsgRouteKind)r->kind : WSG_ROUTE_UNBOUND;
}

static inline bool wsg_route_is_locked(const WsgRouteState* r) {
    return r && r->locked != 0u;
}

#ifdef __cplusplus
}
#endif

#endif

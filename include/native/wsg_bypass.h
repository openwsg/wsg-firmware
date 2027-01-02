#ifndef OPENWSG_WSG_BYPASS_H
#define OPENWSG_WSG_BYPASS_H

/* OpenWSG L2: equal-latency bypass, mute and fault policy.
 *
 * Legacy selectors and line_init keep the immediate, mute-first dry fallback.
 * Opt in to smoothing with line_init_smooth/ex. Decide faults once per result
 * hop with fault_controller_hop; render its action once per audio frame with
 * line_step_action. No per-channel clocks or implicit changes to latency.
 *
 * Pure C11 / C++17 / C++20, caller-owned storage, zero heap, zero locks, zero threads.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Support both an installed SDK and a single-header include overlay. */
#if defined(__has_include)
#  if __has_include("wsg_buffer_checks.h")
#    include "wsg_buffer_checks.h"
#  else
#    include "native/wsg_buffer_checks.h"
#  endif
#else
#  include "wsg_buffer_checks.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define WSG_BYPASS_MAX_MAIN_CHANNELS 2u

typedef enum WsgBypassReason {
    WSG_BYPASS_NONE                = 0, /* Normal wet DSP output delivered */
    WSG_BYPASS_USER                = 1, /* Active user soft-bypass */
    WSG_BYPASS_COMPUTE_UNAVAILABLE = 2, /* Compute service offline / late / expired */
    WSG_BYPASS_MUTED               = 3  /* Final mute (highest priority) */
} WsgBypassReason;

static inline const char *wsg_bypass_status_text(WsgBypassReason reason) {
    switch (reason) {
        case WSG_BYPASS_MUTED:
            return "Muted";
        case WSG_BYPASS_USER:
            return "Bypassed";
        case WSG_BYPASS_COMPUTE_UNAVAILABLE:
            /* UTF-8: "算力不可用 · 已旁通" (DESIGN.md §07) */
            return "\xE7\xAE\x97\xE5\x8A\x9B\xE4\xB8\x8D\xE5\x8F\xAF\xE7\x94\xA8 \xC2\xB7 \xE5\xB7\xB2\xE6\x97\x81\xE9\x80\x9A";
        case WSG_BYPASS_NONE:
        default:
            return "Active";
    }
}

static inline int wsg_bypass_float_is_finite(float v) {
    uint32_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    return ((bits >> 23) & 0xFFu) != 0xFFu;
}

static inline float wsg_bypass_sanitize_finite(float v) {
    uint32_t bits, exponent;
    memcpy(&bits, &v, sizeof(bits));
    exponent = (bits >> 23) & 0xFFu;
    /* Unsigned wrap rejects exponent 0 as well as 255. No FP comparison,
     * even for signalling NaNs, negative zero or DAZ/fast-math builds. */
    bits &= 0u - (uint32_t)(exponent - 1u < 254u);
    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* Mode A (coefficient-type async compute) freshness predicate (DESIGN.md §05, §07):
 * Valid only while service is online, session/owner matches, at least one valid reply
 * has armed this session, and request-to-reply hop lag has not exceeded max_hop_age.
 * A false result triggers the selected policy (legacy default: bypass). */
static inline int wsg_coeff_is_fresh64(int service_online,
                                       int armed,
                                       uint64_t current_session_id,
                                       uint64_t reply_session_id,
                                       uint64_t current_req_seq,
                                       uint64_t last_reply_seq,
                                       uint64_t max_hop_age) {
    uint64_t age;
    if (!service_online || !armed || current_session_id == 0u) {
        return 0;
    }
    if (reply_session_id != current_session_id) {
        return 0;
    }
    age = current_req_seq - last_reply_seq - (uint64_t)(current_req_seq == 0u ? 0u : 0u);
    return (age <= max_hop_age) ? 1 : 0;
}

static inline int wsg_coeff_is_fresh(int service_online,
                                     int armed,
                                     uint32_t current_session_id,
                                     uint32_t reply_session_id,
                                     uint32_t current_req_seq,
                                     uint32_t last_reply_seq,
                                     uint32_t max_hop_age) {
    uint32_t age;
    if (!service_online || !armed || current_session_id == 0u) {
        return 0;
    }
    if (reply_session_id != current_session_id) {
        return 0;
    }
    age = current_req_seq - last_reply_seq;
    return (age <= max_hop_age) ? 1 : 0;
}

static inline int wsg_bypass_frame_is_finite(uint32_t main_channels, const float *frame) {
    uint32_t c;
    if (!frame || !main_channels || main_channels > WSG_BYPASS_MAX_MAIN_CHANNELS) return 0;
    for (c = 0u; c < main_channels; ++c) {
        if (!wsg_bypass_float_is_finite(frame[c])) return 0;
    }
    return 1;
}

/* Single unified per-frame output selector for 1..2 linked main channels.
 * Active user soft-bypass and compute-unavailable auto-bypass execute the exact same
 * dry output loop across all main_channels together (stereo-linked, mute-first). */
static inline WsgBypassReason wsg_bypass_select_frame(uint32_t main_channels,
                                                      int muted,
                                                      int user_bypass,
                                                      int compute_valid,
                                                      const float *aligned_dry,
                                                      const float *wet,
                                                      float *out) {
    uint32_t c;
    if (!out || !aligned_dry || main_channels == 0u || main_channels > WSG_BYPASS_MAX_MAIN_CHANNELS) {
        return WSG_BYPASS_COMPUTE_UNAVAILABLE;
    }
    if (muted) {
        for (c = 0u; c < main_channels; ++c) {
            out[c] = 0.0f;
        }
        return WSG_BYPASS_MUTED;
    }
    if (user_bypass || !compute_valid || !wsg_bypass_frame_is_finite(main_channels, wet)) {
        for (c = 0u; c < main_channels; ++c) {
            out[c] = wsg_bypass_sanitize_finite(aligned_dry[c]);
        }
        return user_bypass ? WSG_BYPASS_USER : WSG_BYPASS_COMPUTE_UNAVAILABLE;
    }
    for (c = 0u; c < main_channels; ++c) {
        out[c] = wsg_bypass_sanitize_finite(wet[c]);
    }
    return WSG_BYPASS_NONE;
}

/* Shared block-level bypass reason accumulator for low-frequency DSP -> UI telemetry.
 * Products record the returned WsgBypassReason once per block without maintaining
 * custom monitoring logic; control/UI planes distinguish Active, Manual Bypass,
 * Compute-Unavailable Auto-Bypass, and Mute. */
typedef struct WsgBypassSummary {
    uint32_t last_reason;          /* WsgBypassReason (0..3) */
    uint32_t wet_blocks;
    uint32_t user_bypass_blocks;
    uint32_t auto_bypass_blocks;
    uint32_t muted_blocks;
} WsgBypassSummary;

static inline void wsg_bypass_note_block(WsgBypassSummary *summary, WsgBypassReason reason) {
    if (!summary) return;
    summary->last_reason = (uint32_t)reason;
    switch (reason) {
        case WSG_BYPASS_MUTED:
            if (summary->muted_blocks < 0xFFFFFFFFu) ++summary->muted_blocks;
            break;
        case WSG_BYPASS_USER:
            if (summary->user_bypass_blocks < 0xFFFFFFFFu) ++summary->user_bypass_blocks;
            break;
        case WSG_BYPASS_COMPUTE_UNAVAILABLE:
            if (summary->auto_bypass_blocks < 0xFFFFFFFFu) ++summary->auto_bypass_blocks;
            break;
        case WSG_BYPASS_NONE:
        default:
            if (summary->wet_blocks < 0xFFFFFFFFu) ++summary->wet_blocks;
            break;
    }
}

/* Convenience scalar D = 0 selector for single-channel / already-linked frames. */
static inline float wsg_bypass_select_sample_d0(int muted,
                                                int user_bypass,
                                                int compute_valid,
                                                float dry_sample,
                                                float wet_sample,
                                                WsgBypassReason *out_reason) {
    float dst = 0.0f;
    const WsgBypassReason r = wsg_bypass_select_frame(
        1u, muted, user_bypass, compute_valid, &dry_sample, &wet_sample, &dst
    );
    if (out_reason) {
        *out_reason = r;
    }
    return dst;
}

/* Direct WsgAudioBuffer D = 0 block passthrough helper for user-bypass / mute / service-offline.
 * Only reads and writes main_channels (1..2); any sidechain buffers at in + main_channels are ignored. */
static inline WsgBypassReason wsg_bypass_passthrough_d0_buffers(const WsgAudioBuffer *in,
                                                                WsgAudioBuffer *out,
                                                                uint32_t main_channels,
                                                                uint32_t frames,
                                                                int muted,
                                                                int user_bypass) {
    uint32_t i, c;
    WsgBypassReason reason = muted
        ? WSG_BYPASS_MUTED
        : (user_bypass ? WSG_BYPASS_USER : WSG_BYPASS_COMPUTE_UNAVAILABLE);
    if (!in || !out || main_channels == 0u || main_channels > WSG_BYPASS_MAX_MAIN_CHANNELS) {
        return WSG_BYPASS_COMPUTE_UNAVAILABLE;
    }
    for (c = 0u; c < main_channels; ++c) {
        if (frames > 0u && (!wsg_lane_valid(in + c, frames) || !wsg_lane_valid(out + c, frames))) {
            return WSG_BYPASS_COMPUTE_UNAVAILABLE;
        }
    }
    for (i = 0u; i < frames; ++i) {
        float dry[WSG_BYPASS_MAX_MAIN_CHANNELS];
        float dst[WSG_BYPASS_MAX_MAIN_CHANNELS];
        for (c = 0u; c < main_channels; ++c) {
            dry[c] = wsg_load_sample(in + c, i);
        }
        reason = wsg_bypass_select_frame(main_channels, muted, user_bypass, 0, dry, NULL, dst);
        for (c = 0u; c < main_channels; ++c) {
            wsg_store_sample(out + c, i, dst[c]);
        }
    }
    return reason;
}

typedef enum WsgFaultPolicy {
    WSG_FAULT_BYPASS_DRY       = 0,
    WSG_FAULT_HOLD_SAFE_COEFFS = 1,
    WSG_FAULT_MUTE_SMOOTH      = 2
} WsgFaultPolicy;

typedef enum WsgFaultAction {
    WSG_FAULT_ACTION_WET        = 0, /* normal current result */
    WSG_FAULT_ACTION_BYPASS_DRY = 1,
    WSG_FAULT_ACTION_HOLD_WET   = 2, /* freeze updates, run bank on NEW input */
    WSG_FAULT_ACTION_MUTE       = 3
} WsgFaultAction;

/* One controller per binding, shared by the main channels. The three newest
 * edges suffice for an exact sliding threshold, independent of hop length. */
typedef struct WsgFaultController {
    WsgFaultPolicy policy;
    uint32_t sample_rate;
    uint64_t binding_epoch;
    uint64_t session_id;
    uint64_t locked_session_id;
    uint32_t armed;
    uint32_t flap_locked;
    uint32_t valid_hops;       /* consecutive, saturates at two */
    uint32_t fault_count;      /* in (now - sample_rate, now], saturates at three */
    uint64_t fault_samples[3]; /* newest first */
} WsgFaultController;

static inline int wsg_fault_controller_init(WsgFaultController *ctrl,
                                             WsgFaultPolicy policy,
                                             uint32_t sample_rate) {
    if (!ctrl || !sample_rate || (unsigned)policy > (unsigned)WSG_FAULT_MUTE_SMOOTH) {
        return 0;
    }
    memset(ctrl, 0, sizeof(*ctrl));
    ctrl->policy = policy;
    ctrl->sample_rate = sample_rate;
    return 1;
}

static inline int wsg_fault_controller_set_rate(WsgFaultController *ctrl,
                                                uint32_t sample_rate) {
    if (!ctrl || !sample_rate) return 0;
    if (ctrl->sample_rate != sample_rate) {
        ctrl->sample_rate = sample_rate;
        ctrl->fault_count = 0u;
        ctrl->valid_hops = 0u;
    }
    return 1;
}

static inline int wsg_session_is_stale_(uint64_t prev, uint64_t next) {
    if (!prev || next == prev) return 0;
    if (prev <= UINT32_MAX && next <= UINT32_MAX) {
        return ((uint32_t)((uint32_t)next - (uint32_t)prev) >= 0x80000000u) ? 1 : 0;
    }
    return ((uint64_t)(next - prev) >= (UINT64_C(1) << 63)) ? 1 : 0;
}

/* Call exactly once per expected result hop, including missing hops, with
 * the local audio sample cursor (not ms or a block count). Pause observations
 * during deliberate suspension. binding_epoch is the current host binding,
 * not a tag supplied by a reply. valid means a new, linked, validated result
 * for this hop, never just a repeated poll of the previous reply. For T3,
 * commit the first such bank before rendering; never overwrite a held bank
 * while the action is HOLD_WET. Manual controls are applied downstream. */
static inline WsgFaultAction wsg_fault_controller_hop_at_rate(WsgFaultController *ctrl,
                                                              uint32_t sample_rate,
                                                              uint64_t binding_epoch,
                                                              uint64_t session_id,
                                                              uint64_t sample_index,
                                                              int valid) {
    if (!ctrl || !sample_rate) return WSG_FAULT_ACTION_BYPASS_DRY;
    if (ctrl->binding_epoch != binding_epoch) {
        wsg_fault_controller_init(ctrl, ctrl->policy, sample_rate);
        ctrl->binding_epoch = binding_epoch;
    } else if (ctrl->sample_rate != sample_rate) {
        wsg_fault_controller_set_rate(ctrl, sample_rate);
    }

    /* Zero denotes disconnection. Support full 64-bit Pure-SHM v3 session IDs
     * (including low-32-bit zero values) as well as 32-bit wrapping counters. */
    if (!session_id) {
        valid = 0;
    } else if (session_id != ctrl->session_id) {
        if (wsg_session_is_stale_(ctrl->session_id, session_id)) {
            valid = 0;
        } else {
            ctrl->session_id = session_id;
            ctrl->fault_count = 0u;
            ctrl->valid_hops = 0u;
        }
    }

    while (ctrl->fault_count &&
           sample_index - ctrl->fault_samples[ctrl->fault_count - 1u] >= ctrl->sample_rate) {
        --ctrl->fault_count;
    }
    if (!valid) {
        /* Only healthy -> failed edges count. A cold start and a sustained
         * outage are not repeated faults, even if the callback is tiny. */
        if (ctrl->valid_hops) {
            ctrl->fault_samples[2] = ctrl->fault_samples[1];
            ctrl->fault_samples[1] = ctrl->fault_samples[0];
            ctrl->fault_samples[0] = sample_index;
            if (ctrl->fault_count < 3u) ++ctrl->fault_count;
            if (ctrl->fault_count == 3u) {
                ctrl->flap_locked = 1u;
                ctrl->locked_session_id = ctrl->session_id;
            }
        }
        ctrl->valid_hops = 0u;
    } else {
        if (ctrl->valid_hops < 2u) ++ctrl->valid_hops;
        if (ctrl->flap_locked && ctrl->session_id != ctrl->locked_session_id &&
            ctrl->valid_hops == 2u) {
            ctrl->flap_locked = 0u;
        }
        if (!ctrl->flap_locked) {
            ctrl->armed = 1u;
            if (ctrl->policy != WSG_FAULT_BYPASS_DRY || ctrl->valid_hops == 2u) {
                return WSG_FAULT_ACTION_WET;
            }
        }
    }
    if (ctrl->policy == WSG_FAULT_MUTE_SMOOTH) return WSG_FAULT_ACTION_MUTE;
    if (ctrl->policy == WSG_FAULT_HOLD_SAFE_COEFFS && ctrl->armed) {
        return WSG_FAULT_ACTION_HOLD_WET;
    }
    return WSG_FAULT_ACTION_BYPASS_DRY;
}

static inline WsgFaultAction wsg_fault_controller_hop(WsgFaultController *ctrl,
                                                      uint64_t binding_epoch,
                                                      uint64_t session_id,
                                                      uint64_t sample_index,
                                                      int valid) {
    if (!ctrl || !ctrl->sample_rate) return WSG_FAULT_ACTION_BYPASS_DRY;
    return wsg_fault_controller_hop_at_rate(ctrl, ctrl->sample_rate, binding_epoch,
                                            session_id, sample_index, valid);
}

/* One clock for both channels. Interpolate towards (wet,dry) = (1,0),
 * (0,1) or (0,0). Mute thus fades the current mix without opening dry. */
typedef struct WsgBypassRamp {
    uint32_t xfade_frames;
    int hard_mute;   /* force immediate silence for both manual and policy mute */
    uint32_t remaining, duration;
    float wet_gain, dry_gain;
    float start_wet, start_dry;
    float previous[WSG_BYPASS_MAX_MAIN_CHANNELS];
    float residual[WSG_BYPASS_MAX_MAIN_CHANNELS];
} WsgBypassRamp;

/* Single per-instance dry alignment line & unified selector supporting D == 0 and D > 0.
 * When delay_samples > 0, ring_storage must hold main_channels * ring_frames_cap floats,
 * where ring_frames_cap is a power of two strictly greater than delay_samples.
 * When delay_samples == 0, ring_storage may be NULL and ring_frames_cap may be 0. */
typedef struct WsgBypassLine {
    float *ring_storage;
    uint32_t ring_frames_cap;
    uint32_t ring_mask;
    uint32_t main_channels;
    uint32_t delay_samples;
    uint64_t cursor;
    WsgBypassReason last_reason;
    uint64_t wet_frames;
    uint64_t user_bypass_frames;
    uint64_t auto_bypass_frames;
    uint64_t muted_frames;
    uint64_t prefill_frames;
    WsgBypassRamp ramp;
} WsgBypassLine;

static inline int wsg_bypass_line_init_ex(WsgBypassLine *line,
                                          uint32_t main_channels,
                                          uint32_t delay_samples,
                                          float *ring_storage,
                                          uint32_t ring_frames_cap,
                                          uint32_t xfade_frames,
                                          int hard_mute) {
    if (!line || main_channels == 0u || main_channels > WSG_BYPASS_MAX_MAIN_CHANNELS) {
        return 0;
    }
    if (delay_samples > 0u) {
        if (!ring_storage || ring_frames_cap <= delay_samples ||
            (ring_frames_cap & (ring_frames_cap - 1u)) != 0u) {
            return 0;
        }
        memset(ring_storage, 0, (size_t)main_channels * (size_t)ring_frames_cap * sizeof(float));
    }
    memset(line, 0, sizeof(*line));
    line->ring_storage = (delay_samples > 0u) ? ring_storage : NULL;
    line->ring_frames_cap = (delay_samples > 0u) ? ring_frames_cap : 0u;
    line->ring_mask = (delay_samples > 0u) ? (ring_frames_cap - 1u) : 0u;
    line->main_channels = main_channels;
    line->delay_samples = delay_samples;
    line->last_reason = WSG_BYPASS_NONE;
    line->ramp.xfade_frames = xfade_frames;
    line->ramp.hard_mute = hard_mute != 0;
    return 1;
}

static inline int wsg_bypass_line_init(WsgBypassLine *line,
                                       uint32_t main_channels,
                                       uint32_t delay_samples,
                                       float *ring_storage,
                                       uint32_t ring_frames_cap) {
    return wsg_bypass_line_init_ex(line, main_channels, delay_samples,
                                   ring_storage, ring_frames_cap, 0u, 1);
}

static inline int wsg_bypass_line_init_smooth(WsgBypassLine *line,
                                              uint32_t main_channels,
                                              uint32_t delay_samples,
                                              float *ring_storage,
                                              uint32_t ring_frames_cap,
                                              uint32_t xfade_frames) {
    return wsg_bypass_line_init_ex(line, main_channels, delay_samples,
                                   ring_storage, ring_frames_cap, xfade_frames, 0);
}

/* Reserve this much of D in the producer's deadline, never add it to D. */
static inline uint32_t wsg_bypass_line_tail_margin(const WsgBypassLine *line) {
    return line && line->delay_samples ? line->ramp.xfade_frames : 0u;
}

static inline int wsg_bypass_line_reconfigure(WsgBypassLine *line,
                                              uint32_t delay_samples,
                                              float *ring_storage,
                                              uint32_t ring_frames_cap,
                                              uint32_t xfade_frames) {
    if (!line || line->main_channels == 0u || line->main_channels > WSG_BYPASS_MAX_MAIN_CHANNELS) {
        return 0;
    }
    if (delay_samples > 0u) {
        if (!ring_storage || ring_frames_cap <= delay_samples ||
            (ring_frames_cap & (ring_frames_cap - 1u)) != 0u) {
            return 0;
        }
        memset(ring_storage, 0,
               (size_t)line->main_channels * (size_t)ring_frames_cap * sizeof(float));
    }
    line->ring_storage = (delay_samples > 0u) ? ring_storage : NULL;
    line->ring_frames_cap = (delay_samples > 0u) ? ring_frames_cap : 0u;
    line->ring_mask = (delay_samples > 0u) ? (ring_frames_cap - 1u) : 0u;
    line->delay_samples = delay_samples;
    line->cursor = 0u;
    line->last_reason = WSG_BYPASS_NONE;
    {
        const int hard = line->ramp.hard_mute;
        memset(&line->ramp, 0, sizeof(line->ramp));
        line->ramp.xfade_frames = xfade_frames;
        line->ramp.hard_mute = hard;
    }
    return 1;
}

static inline void wsg_bypass_line_reset(WsgBypassLine *line) {
    if (!line) return;
    if (line->delay_samples > 0u && line->ring_storage) {
        memset(
            line->ring_storage,
            0,
            (size_t)line->main_channels * (size_t)line->ring_frames_cap * sizeof(float)
        );
    }
    line->cursor = 0u;
    line->last_reason = WSG_BYPASS_NONE;
    {
        const uint32_t frames = line->ramp.xfade_frames;
        const int hard = line->ramp.hard_mute;
        memset(&line->ramp, 0, sizeof(line->ramp));
        line->ramp.xfade_frames = frames;
        line->ramp.hard_mute = hard;
    }
}

/* Called once per frame, never once per lane. Retarget from the current gains
 * even when interrupted. Switching between manual and automatic dry is not a
 * change of destination and must not restart the clock. */
static inline void wsg_bypass_ramp_mix(WsgBypassLine *line, WsgBypassReason reason,
                                        const float *dry, const float *wet, float *out) {
    WsgBypassRamp *r = &line->ramp;
    const float to_wet = reason == WSG_BYPASS_NONE ? 1.0f : 0.0f;
    const float to_dry = (reason == WSG_BYPASS_USER ||
                          reason == WSG_BYPASS_COMPUTE_UNAVAILABLE) ? 1.0f : 0.0f;
    const int changed = (reason == WSG_BYPASS_NONE) != (line->last_reason == WSG_BYPASS_NONE) ||
                        (reason == WSG_BYPASS_MUTED) != (line->last_reason == WSG_BYPASS_MUTED);
    uint32_t c;
    float left = 0.0f;

    if (line->cursor == line->delay_samples || (r->hard_mute && reason == WSG_BYPASS_MUTED)) {
        /* Start directly in the requested state; never fade in from a
         * fictitious wet frame, and never leak audio through a hard mute. */
        r->remaining = 0u;
    } else if (!wet && r->wet_gain > 0.0f) {
        /* No committed wet tail: preserve live phase-aligned dry_gain uninterrupted
         * and decay only the previous wet/residual contribution towards 0. */
        for (c = 0u; c < line->main_channels; ++c) r->residual[c] = r->previous[c];
        r->start_wet = 0.0f;
        r->start_dry = r->dry_gain;
        /* A truncated tail does not move an existing fade's deadline. */
        if (changed) r->remaining = r->xfade_frames;
        r->duration = r->remaining;
    } else if (changed) {
        const float fraction = r->remaining ? (float)r->remaining / (float)r->duration : 0.0f;
        for (c = 0u; c < line->main_channels; ++c) {
            r->residual[c] = wsg_bypass_sanitize_finite(r->residual[c] * fraction);
        }
        r->start_wet = r->wet_gain;
        r->start_dry = r->dry_gain;
        r->duration = r->remaining = r->xfade_frames;
    }

    if (r->remaining && --r->remaining) {
        left = (float)r->remaining / (float)r->duration;
        r->wet_gain = left * r->start_wet + (1.0f - left) * to_wet;
        r->dry_gain = left * r->start_dry + (1.0f - left) * to_dry;
    } else {
        r->wet_gain = to_wet;
        r->dry_gain = to_dry;
    }
    for (c = 0u; c < line->main_channels; ++c) {
        const float y = wet && r->wet_gain > 0.0f ? wsg_bypass_sanitize_finite(wet[c]) : 0.0f;
        const float wet_part = wsg_bypass_sanitize_finite(r->wet_gain * y + left * r->residual[c]);
        out[c] = wsg_bypass_sanitize_finite(wet_part + r->dry_gain * dry[c]);
        r->previous[c] = wet_part;
    }
}

/* Advance the dry line even when muted or wet. wet_frame, if supplied, must
 * be a safe frame for THIS output index. For D > 0 decide at first_missing-K,
 * K = tail_margin, then supply the remaining K committed frames with the DRY
 * action. Pass NULL for missing/rejected audio. HOLD_WET needs newly filtered
 * samples, not the last sample or a coefficient buffer. Mute overrides user
 * bypass; both are independent of controller arming and fault accounting. */
static inline WsgBypassReason wsg_bypass_line_step_action(WsgBypassLine *line,
                                                          const float *main_in,
                                                          int muted,
                                                          int user_bypass,
                                                          WsgFaultAction action,
                                                          const float *wet_frame,
                                                          float *main_out) {
    uint32_t c;
    uint64_t n;
    float aligned_dry[WSG_BYPASS_MAX_MAIN_CHANNELS];
    WsgBypassReason reason;

    if (!line || !main_in || !main_out ||
        line->main_channels == 0u || line->main_channels > WSG_BYPASS_MAX_MAIN_CHANNELS) {
        return WSG_BYPASS_COMPUTE_UNAVAILABLE;
    }

    if (action == WSG_FAULT_ACTION_MUTE) muted = 1;
    n = line->cursor;
    for (c = 0u; c < line->main_channels; ++c) {
        const float clean_x = wsg_bypass_sanitize_finite(main_in[c]);
        if (line->delay_samples == 0u) {
            aligned_dry[c] = clean_x;
        } else {
            float *ch_ring = line->ring_storage + (size_t)c * (size_t)line->ring_frames_cap;
            ch_ring[(uint32_t)(n & (uint64_t)line->ring_mask)] = clean_x;
            if (n < (uint64_t)line->delay_samples) {
                aligned_dry[c] = 0.0f;
            } else {
                const uint32_t rd = (uint32_t)((n - (uint64_t)line->delay_samples) & (uint64_t)line->ring_mask);
                aligned_dry[c] = ch_ring[rd];
            }
        }
    }

    if (line->delay_samples > 0u && n < (uint64_t)line->delay_samples) {
        for (c = 0u; c < line->main_channels; ++c) {
            main_out[c] = 0.0f;
        }
        ++line->cursor;
        if (muted) {
            reason = WSG_BYPASS_MUTED;
            ++line->muted_frames;
        } else {
            reason = user_bypass ? WSG_BYPASS_USER : WSG_BYPASS_NONE;
            ++line->prefill_frames;
        }
        line->last_reason = reason;
        return reason;
    }

    if (line->ramp.xfade_frames || action == WSG_FAULT_ACTION_HOLD_WET) {
        /* Reject both lanes together. A missing/faulty held bank must not
         * silently open the unprotected dry path. */
        if ((muted && line->ramp.hard_mute) ||
            !wsg_bypass_frame_is_finite(line->main_channels, wet_frame)) wet_frame = NULL;
        if (action == WSG_FAULT_ACTION_HOLD_WET && !wet_frame && !user_bypass) muted = 1;
    }
    if (!line->ramp.xfade_frames) {
        reason = wsg_bypass_select_frame(line->main_channels, muted, user_bypass,
            action == WSG_FAULT_ACTION_WET || action == WSG_FAULT_ACTION_HOLD_WET,
            aligned_dry, wet_frame, main_out);
    } else {
        if (muted) reason = WSG_BYPASS_MUTED;
        else if (user_bypass) reason = WSG_BYPASS_USER;
        else if (wet_frame && (action == WSG_FAULT_ACTION_WET ||
                               action == WSG_FAULT_ACTION_HOLD_WET)) reason = WSG_BYPASS_NONE;
        else reason = WSG_BYPASS_COMPUTE_UNAVAILABLE;
        wsg_bypass_ramp_mix(line, reason, aligned_dry, wet_frame, main_out);
    }
    ++line->cursor;
    line->last_reason = reason;
    switch (reason) {
        case WSG_BYPASS_MUTED:
            ++line->muted_frames;
            break;
        case WSG_BYPASS_USER:
            ++line->user_bypass_frames;
            break;
        case WSG_BYPASS_COMPUTE_UNAVAILABLE:
            ++line->auto_bypass_frames;
            break;
        case WSG_BYPASS_NONE:
        default:
            ++line->wet_frames;
            break;
    }
    return reason;
}

/* Legacy contract: a rejected candidate is never read, even while fading.
 * Use step_action to pass a separately validated, still playable wet tail. */
static inline WsgBypassReason wsg_bypass_line_step(WsgBypassLine *line,
                                                   const float *main_in,
                                                   int muted,
                                                   int user_bypass,
                                                   int compute_valid,
                                                   const float *wet_candidate,
                                                   float *main_out) {
    return wsg_bypass_line_step_action(line, main_in, muted, user_bypass,
        compute_valid ? WSG_FAULT_ACTION_WET : WSG_FAULT_ACTION_BYPASS_DRY,
        compute_valid ? wet_candidate : NULL, main_out);
}

#ifdef __cplusplus
}
#endif

#endif /* OPENWSG_WSG_BYPASS_H */

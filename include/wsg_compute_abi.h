#ifndef WSG_COMPUTE_ABI_H
#define WSG_COMPUTE_ABI_H
/* Pure SHM v3: plugin-agnostic transparent payload & multi-engine compute ABI.
 * Little-endian, IEEE binary32, GCC/Clang lock-free words.
 * All times CLOCK_MONOTONIC ns; all cursors absolute mono sample counts.
 * One callback per binding, one daemon dispatcher. No OS calls in this ABI. */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#ifdef __cplusplus
#define WSG_ALIGN alignas(64)
#define WSG_ASSERT static_assert
#define WSG_ALIGNOF alignof
#else
#define WSG_ALIGN _Alignas(64)
#define WSG_ASSERT _Static_assert
#define WSG_ALIGNOF _Alignof
#endif
#define WSG_MAGIC UINT32_C(0x41475357)
#define WSG_GEN_MAX (UINT64_MAX >> WSG_GEN_SHIFT)
#define WSG_LEASE_NS UINT64_C(500000000)
#define WSG_HEALTH_NS UINT64_C(200000000)
#define WSG_STALE_NS UINT64_C(50000000)
#define WSG_DEFAULT_ARENA_PATH "/dev/shm/openwsg_accel_v3"
enum { WSG_ABI_VERSION=3, WSG_SLOTS=80, WSG_MAX_ENGINES=16,
       WSG_REQ_MAX_BYTES=4096, WSG_REP_MAX_BYTES=16384,
       WSG_RING=2048, WSG_K_MAX=64, WSG_MAX_FRAMES=65536, WSG_DIRTY=4,
       WSG_STATE_MASK=127, WSG_PIN=128, WSG_GEN_SHIFT=8 };
enum WsgState { WSG_FREE=0, WSG_CLAIMING=1, WSG_REQUESTED=2, WSG_RESERVED=3,
                WSG_REJECTED=4, WSG_ACTIVE=5, WSG_SUSPENDED=6, WSG_REVOKING=7 };
enum WsgMode { WSG_MODE_A=3, WSG_MODE_B=4 };
enum WsgBackend { WSG_BACKEND_AUTO=0, WSG_CPU=1, WSG_GPU=2 };
#define WSG_BACKEND_CAP_BIT(b) \
    ((uint32_t)(b) == (uint32_t)WSG_CPU ? UINT32_C(1) : \
    ((uint32_t)(b) == (uint32_t)WSG_GPU ? UINT32_C(2) : UINT32_C(0)))
#define WSG_FREE_CURSOR_TAG (UINT64_C(0xf1) << 56)
#define WSG_OWNER_TOKEN_TAG (UINT64_C(0xc1) << 56)
#define WSG_OWNER_PID_MASK  ((UINT64_C(1) << 24) - 1u)
enum WsgReject { WSG_OK=0, WSG_NO_QUOTA=1, WSG_NO_BACKEND=2, WSG_NO_ENGINE=3, WSG_BAD_SPEC=4 };
enum WsgReplyStatus { WSG_REPLY_OK=0, WSG_REPLY_ERROR=1, WSG_REPLY_INVALID=2 };

typedef struct {
    WSG_ALIGN uint32_t magic;
    uint32_t abi_version;
    uint64_t arena_bytes, session_id, heartbeat_mono_ns;
    uint32_t active_slots, backend_caps_mask;
    uint64_t reserve_doorbell;
    uint32_t total_cost_units, used_cost_units, reserved_slots, engine_count;
    WSG_ALIGN uint64_t batches;
    uint64_t dispatched, expired, reaped, last_inference_ns, last_compute_ns, last_batch_width;
    uint64_t healthy_since_ns;
} WsgHeader;
typedef struct {
    WSG_ALIGN uint64_t gate; /* slot_generation:56 | rt_callback_pin:1 | state:7 */
    uint32_t mode, backend, reject_reason, cost_units;
    uint64_t session_id, binding_epoch, lease_cursor;
    uint64_t engine_id_hash, model_sha256_prefix;
    WSG_ALIGN uint64_t completed;
    uint64_t expired;
    uint32_t sample_rate, channels, hop_frames, delay_frames;
    uint32_t engine_slot, reserved_u32;
    uint64_t owner_token;
    uint64_t reserved[2];
} WsgControl;
typedef struct {
    uint32_t mode, backend;
    uint32_t sample_rate, channels, hop_frames, delay_frames;
    uint64_t engine_id_hash, model_sha256_prefix;
} WsgSlotSpec;
typedef struct {
    WSG_ALIGN uint64_t seq;
    uint64_t deadline_ns;
    uint32_t sample_rate, channels, hop_frames, payload_bytes, flags;
    uint32_t reserved[7];
    WSG_ALIGN uint8_t payload[WSG_REQ_MAX_BYTES];
} WsgRequest;
typedef struct {
    WSG_ALIGN uint64_t seq;
    uint64_t finished_ns, session_id, slot_generation, binding_epoch;
    uint32_t status, payload_bytes, flags;
    uint32_t reserved[3];
    WSG_ALIGN uint8_t payload[WSG_REP_MAX_BYTES];
} WsgReply;
typedef struct {
    WSG_ALIGN uint32_t req_front;
    uint32_t req_back, req_middle, rep_front, rep_back, rep_middle;
    WsgRequest requests[3];
    WsgReply replies[3];
} WsgMailbox;
typedef struct {
    WSG_ALIGN uint64_t in_cursor; /* client publishes input, earliest retained wet and deadlines */
    uint64_t read_cursor, deadline_ns, hop_deadlines[16];
    uint64_t segment_gen; /* client bumps on discontinuous waveform segments to reset lane state */
    WSG_ALIGN uint64_t consumed_cursor; /* daemon publishes processed, then wet-ready */
    uint64_t wet_cursor;
    WSG_ALIGN float in_ring[WSG_RING];
    float wet_ring[WSG_RING];
} WsgStream;
typedef struct {
    WsgControl ctrl;
    WsgMailbox mailbox;
    WsgStream stream;
    uint8_t page_padding[3264];
} WsgSlot;
typedef struct {
    WsgHeader header;
    uint8_t page_padding[3968];
    WsgSlot slots[WSG_SLOTS];
} WsgArena;

WSG_ASSERT(__BYTE_ORDER__==__ORDER_LITTLE_ENDIAN__ && sizeof(float)==4 &&
           __FLT_MANT_DIG__==24 && __FLT_MAX_EXP__==128 && __GCC_ATOMIC_INT_LOCK_FREE==2 &&
           __GCC_ATOMIC_LONG_LOCK_FREE==2 && __GCC_ATOMIC_LLONG_LOCK_FREE==2, "unsupported host");
#define WSG_SIZE(T,N) WSG_ASSERT(sizeof(T)==(N) && WSG_ALIGNOF(T)==64,#T " layout")
#define WSG_AT(T,F,N) WSG_ASSERT(offsetof(T,F)==(N),#T "." #F)
WSG_SIZE(WsgHeader,128); WSG_AT(WsgHeader,magic,0); WSG_AT(WsgHeader,abi_version,4);
WSG_AT(WsgHeader,arena_bytes,8); WSG_AT(WsgHeader,session_id,16); WSG_AT(WsgHeader,heartbeat_mono_ns,24);
WSG_AT(WsgHeader,active_slots,32); WSG_AT(WsgHeader,backend_caps_mask,36); WSG_AT(WsgHeader,reserve_doorbell,40);
WSG_AT(WsgHeader,total_cost_units,48); WSG_AT(WsgHeader,used_cost_units,52);
WSG_AT(WsgHeader,reserved_slots,56); WSG_AT(WsgHeader,engine_count,60);
WSG_AT(WsgHeader,batches,64); WSG_AT(WsgHeader,dispatched,72); WSG_AT(WsgHeader,expired,80);
WSG_AT(WsgHeader,reaped,88); WSG_AT(WsgHeader,last_inference_ns,96); WSG_AT(WsgHeader,last_compute_ns,104);
WSG_AT(WsgHeader,last_batch_width,112); WSG_AT(WsgHeader,healthy_since_ns,120);
WSG_SIZE(WsgControl,128); WSG_AT(WsgControl,gate,0); WSG_AT(WsgControl,mode,8);
WSG_AT(WsgControl,backend,12); WSG_AT(WsgControl,reject_reason,16); WSG_AT(WsgControl,cost_units,20);
WSG_AT(WsgControl,session_id,24); WSG_AT(WsgControl,binding_epoch,32); WSG_AT(WsgControl,lease_cursor,40);
WSG_AT(WsgControl,engine_id_hash,48); WSG_AT(WsgControl,model_sha256_prefix,56);
WSG_AT(WsgControl,completed,64); WSG_AT(WsgControl,expired,72);
WSG_AT(WsgControl,sample_rate,80); WSG_AT(WsgControl,channels,84);
WSG_AT(WsgControl,hop_frames,88); WSG_AT(WsgControl,delay_frames,92); WSG_AT(WsgControl,engine_slot,96);
WSG_AT(WsgControl,owner_token,104);
WSG_SIZE(WsgRequest,4160); WSG_AT(WsgRequest,seq,0); WSG_AT(WsgRequest,deadline_ns,8);
WSG_AT(WsgRequest,sample_rate,16); WSG_AT(WsgRequest,channels,20); WSG_AT(WsgRequest,hop_frames,24);
WSG_AT(WsgRequest,payload_bytes,28); WSG_AT(WsgRequest,flags,32); WSG_AT(WsgRequest,payload,64);
WSG_SIZE(WsgReply,16448); WSG_AT(WsgReply,seq,0); WSG_AT(WsgReply,finished_ns,8);
WSG_AT(WsgReply,session_id,16); WSG_AT(WsgReply,slot_generation,24); WSG_AT(WsgReply,binding_epoch,32);
WSG_AT(WsgReply,status,40); WSG_AT(WsgReply,payload_bytes,44); WSG_AT(WsgReply,flags,48); WSG_AT(WsgReply,payload,64);
WSG_SIZE(WsgMailbox,61888); WSG_AT(WsgMailbox,req_front,0); WSG_AT(WsgMailbox,req_back,4);
WSG_AT(WsgMailbox,req_middle,8); WSG_AT(WsgMailbox,rep_front,12); WSG_AT(WsgMailbox,rep_back,16);
WSG_AT(WsgMailbox,rep_middle,20); WSG_AT(WsgMailbox,requests,64); WSG_AT(WsgMailbox,replies,12544);
WSG_SIZE(WsgStream,16640); WSG_AT(WsgStream,in_cursor,0); WSG_AT(WsgStream,read_cursor,8);
WSG_AT(WsgStream,deadline_ns,16); WSG_AT(WsgStream,hop_deadlines,24); WSG_AT(WsgStream,segment_gen,152);
WSG_AT(WsgStream,consumed_cursor,192);
WSG_AT(WsgStream,wet_cursor,200); WSG_AT(WsgStream,in_ring,256); WSG_AT(WsgStream,wet_ring,8448);
WSG_SIZE(WsgSlot,81920); WSG_AT(WsgSlot,ctrl,0); WSG_AT(WsgSlot,mailbox,128);
WSG_AT(WsgSlot,stream,62016); WSG_AT(WsgSlot,page_padding,78656);
WSG_SIZE(WsgArena,6557696); WSG_AT(WsgArena,header,0); WSG_AT(WsgArena,page_padding,128); WSG_AT(WsgArena,slots,4096);
#undef WSG_SIZE
#undef WSG_AT
#undef WSG_ASSERT
#undef WSG_ALIGN
#undef WSG_ALIGNOF

#define wsg_load(p) __atomic_load_n((p),__ATOMIC_ACQUIRE)
#define wsg_store(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)
static inline uint64_t wsg_fnv1a64(const char *s) {
    if (!s || !*s) return 0;
    uint64_t h = UINT64_C(14695981039346656037);
    for (; *s; ++s) {
        h ^= (uint8_t)*s;
        h *= UINT64_C(1099511628211);
    }
    return h ? h : 1u;
}
static inline uint64_t wsg_sha256_prefix_hex(const char *hex) {
    if (!hex) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 16; ++i) {
        char ch = hex[i];
        uint64_t d;
        if (ch >= '0' && ch <= '9') d = (uint64_t)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = (uint64_t)(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') d = (uint64_t)(ch - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    return v;
}
static inline bool wsg_compatible(const WsgHeader *h) {
    return h && wsg_load(&h->magic)==WSG_MAGIC && h->abi_version==WSG_ABI_VERSION &&
           h->arena_bytes==sizeof(WsgArena);
}
static inline bool wsg_arena_alive(const WsgArena *a) {
    if (!a || !wsg_compatible(&a->header)) return false;
    uint64_t sid = wsg_load(&a->header.session_id);
    uint64_t beat = wsg_load(&a->header.heartbeat_mono_ns);
    uint64_t since = wsg_load(&a->header.healthy_since_ns);
    return sid != 0u && since != 0u && beat >= since;
}
static inline uint64_t wsg_gate(uint64_t gen,uint32_t state) {
    return (gen<<WSG_GEN_SHIFT)|state;
}
static inline uint64_t wsg_generation(const WsgControl *c) {
    return wsg_load(&c->gate)>>WSG_GEN_SHIFT;
}
static inline uint32_t wsg_state(const WsgControl *c) {
    return wsg_load(&c->gate)&WSG_STATE_MASK;
}
/* UI telemetry only; never use the low 32 bits for ownership checks. */
static inline uint32_t wsg_telemetry_epoch(uint64_t epoch) { return (uint32_t)epoch; }
static inline bool wsg_gate_cas(WsgControl *c,uint64_t old,uint64_t next) {
    return __atomic_compare_exchange_n(&c->gate,&old,next,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
/* Single daemon or holder of the current pin. Revoke closes entry, preserving
 * any outstanding pin. Only the daemon may reclaim, after pin AND device fence. */
static inline bool wsg_move(WsgControl *c,uint32_t from,uint32_t to) {
    uint64_t g=wsg_load(&c->gate);
    if ((g&WSG_STATE_MASK)!=from || from<=WSG_FREE || from>=WSG_REVOKING) return false;
    bool decide=from==WSG_REQUESTED && (to==WSG_RESERVED || to==WSG_REJECTED);
    bool toggle=(from==WSG_ACTIVE && to==WSG_SUSPENDED) ||
                ((from==WSG_RESERVED || from==WSG_SUSPENDED) && to==WSG_ACTIVE);
    if (to!=WSG_REVOKING && !decide && !(toggle && (g&WSG_PIN))) return false;
    return wsg_gate_cas(c,g,(g^from)|to);
}
static inline bool wsg_revoke(WsgControl *c) {
    uint32_t st=wsg_state(c);
    return st!=WSG_FREE && st!=WSG_REVOKING && wsg_move(c,st,WSG_REVOKING);
}
static inline void wsg_leave(WsgSlot *s) {
    __atomic_fetch_and(&s->ctrl.gate,~(uint64_t)WSG_PIN,__ATOMIC_RELEASE);
}
static inline bool wsg_matches(const WsgArena *a,const WsgControl *c,uint64_t sid,uint64_t epoch) {
    return wsg_load(&a->header.session_id)==sid && wsg_load(&c->session_id)==sid &&
           wsg_load(&c->binding_epoch)==epoch;
}
/* A delayed CAS includes the generation, so not even a transient pin can land
 * in a new tenant. Recheck identity before touching payload; no retry on RT. */
static inline bool wsg_enter(WsgArena *a,int i,uint64_t sid,uint64_t gen,uint64_t epoch) {
    if (!a || (unsigned)i>=WSG_SLOTS || !sid || !gen || !epoch || !wsg_compatible(&a->header)) return false;
    WsgSlot *s=&a->slots[i];
    WsgControl *c=&s->ctrl;
    uint64_t g=wsg_load(&c->gate);
    uint32_t st=g&WSG_STATE_MASK;
    if (st<WSG_RESERVED || st>WSG_SUSPENDED || (g&WSG_PIN) || (g>>WSG_GEN_SHIFT)!=gen ||
        !wsg_matches(a,c,sid,epoch) || !wsg_gate_cas(c,g,g|WSG_PIN)) return false;
    if (wsg_matches(a,c,sid,epoch) && wsg_load(&c->gate)==(g|WSG_PIN)) return true;
    wsg_leave(s);
    return false;
}
static inline uint64_t wsg_free_cursor(uint64_t generation) {
    return WSG_FREE_CURSOR_TAG | (generation & ((UINT64_C(1) << 56) - 1u));
}
static inline bool wsg_is_owner_token(uint64_t token) {
    return (token >> 56) == UINT64_C(0xc1) && (token & WSG_OWNER_PID_MASK) != 0u;
}
static inline uint64_t wsg_make_owner_token(uint32_t pidns_ino, uint32_t pid) {
    if (!pid || pid > WSG_OWNER_PID_MASK || !pidns_ino) return 0u;
    return WSG_OWNER_TOKEN_TAG | ((uint64_t)pidns_ino << 24) | (uint64_t)pid;
}
#if defined(__linux__) && defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
static inline uint64_t wsg_probe_owner_token_for_pid(int64_t pid) {
    uint64_t kstat[18];
    int64_t rc;
    const char *ns_path = "/proc/self/ns/pid";
    if (pid <= 0 || (uint64_t)pid > WSG_OWNER_PID_MASK) return 0u;
    memset(kstat, 0, sizeof(kstat));
    __asm__ volatile ("syscall"
                      : "=a"(rc)
                      : "0"(4L), "D"(ns_path), "S"(kstat)
                      : "rcx", "r11", "memory");
    if (rc != 0 || !kstat[1] || kstat[1] > UINT32_MAX) return 0u;
    return wsg_make_owner_token((uint32_t)kstat[1], (uint32_t)pid);
}
static inline uint64_t wsg_probe_owner_token(void) {
    int64_t pid = 0;
    __asm__ volatile ("syscall" : "=a"(pid) : "0"(39L) : "rcx", "r11", "memory");
    return wsg_probe_owner_token_for_pid(pid);
}
static uint64_t wsg_cached_owner_token_;
__attribute__((constructor)) static void wsg_init_cached_owner_token_(void) {
    wsg_cached_owner_token_ = wsg_probe_owner_token();
}
static inline uint64_t wsg_default_owner_token(void) {
    return __atomic_load_n(&wsg_cached_owner_token_, __ATOMIC_RELAXED);
}
#else
static inline uint64_t wsg_probe_owner_token_for_pid(int64_t pid) { (void)pid; return 0u; }
static inline uint64_t wsg_probe_owner_token(void) { return 0u; }
static inline uint64_t wsg_default_owner_token(void) { return 0u; }
#endif

static inline bool wsg_claim_spec_ex(WsgArena *a,int i,const WsgSlotSpec *spec,
                                     uint64_t owner_token,bool keep_owner_cursor,
                                     uint64_t epoch,uint64_t sid,uint64_t *generation) {
    if (!a || !spec || (unsigned)i>=WSG_SLOTS || !sid || !epoch || !wsg_compatible(&a->header)) return false;
    WsgControl *c=&a->slots[i].ctrl;
    uint64_t g=wsg_load(&c->gate);
    uint64_t gen=g>>WSG_GEN_SHIFT;
    uint64_t free_tok=wsg_free_cursor(gen);
    if (!gen || (g&(WSG_PIN|WSG_STATE_MASK)) || !wsg_load(&a->header.heartbeat_mono_ns) ||
        wsg_load(&a->header.session_id)!=sid) return false;
    if (wsg_is_owner_token(owner_token) &&
        (wsg_load(&c->owner_token)==free_tok || wsg_load(&c->lease_cursor)==free_tok)) {
        uint64_t claiming=wsg_gate(gen,WSG_CLAIMING);
        uint64_t exp_tok=free_tok, exp_cur=free_tok;
        if (!wsg_gate_cas(c,g,claiming)) return false;
        if (wsg_load(&c->owner_token)==free_tok &&
            !__atomic_compare_exchange_n(&c->owner_token,&exp_tok,owner_token,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
        if (wsg_load(&c->lease_cursor)==free_tok &&
            !__atomic_compare_exchange_n(&c->lease_cursor,&exp_cur,owner_token,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
        if (!wsg_gate_cas(c,claiming,claiming|WSG_PIN)) return false;
        if (!wsg_is_owner_token(wsg_load(&c->owner_token))) wsg_store(&c->owner_token,owner_token);
    } else {
        if (!wsg_gate_cas(c,g,g|WSG_CLAIMING|WSG_PIN)) return false;
        if (wsg_is_owner_token(owner_token)) wsg_store(&c->owner_token,owner_token);
    }
    uint64_t claim=wsg_gate(gen,WSG_CLAIMING)|WSG_PIN;
    wsg_store(&c->session_id,sid);
    wsg_store(&c->binding_epoch,epoch);
    c->mode=spec->mode; c->backend=spec->backend; c->reject_reason=WSG_OK; c->cost_units=0;
    c->engine_id_hash=spec->engine_id_hash; c->model_sha256_prefix=spec->model_sha256_prefix;
    c->sample_rate=spec->sample_rate; c->channels=spec->channels;
    c->hop_frames=spec->hop_frames; c->delay_frames=spec->delay_frames;
    c->engine_slot=0;
    wsg_store(&c->lease_cursor,(keep_owner_cursor && wsg_is_owner_token(owner_token)) ? owner_token : UINT64_C(1));
    if (!wsg_load(&a->header.heartbeat_mono_ns) || wsg_load(&a->header.session_id)!=sid ||
        !wsg_gate_cas(c,claim,wsg_gate(gen,WSG_REQUESTED))) {
        uint64_t revoked=wsg_gate(gen,WSG_REVOKING);
        if (!wsg_gate_cas(c,claim,revoked))
            (void)wsg_gate_cas(c,revoked|WSG_PIN,revoked);
        return false;
    }
    if (generation) *generation=gen;
    __atomic_fetch_add(&a->header.reserve_doorbell,1,__ATOMIC_RELEASE);
    return true;
}
static inline bool wsg_claim_spec(WsgArena *a,int i,const WsgSlotSpec *spec,
                                  uint64_t epoch,uint64_t sid,uint64_t *generation) {
    return wsg_claim_spec_ex(a,i,spec,wsg_default_owner_token(),false,epoch,sid,generation);
}
static inline bool wsg_claim_handle(WsgArena *a,int i,uint32_t mode,uint32_t backend,
                                    uint64_t epoch,uint64_t sid,uint64_t *generation) {
    WsgSlotSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.mode = mode; spec.backend = backend;
    spec.sample_rate = 48000u; spec.channels = 1u;
    spec.hop_frames = (mode == WSG_MODE_B) ? 192u : 0u;
    spec.delay_frames = (mode == WSG_MODE_B) ? 512u : 0u;
    return wsg_claim_spec(a,i,&spec,epoch,sid,generation);
}
static inline bool wsg_claim_session(WsgArena *a,int i,uint32_t mode,uint32_t backend,
                                     uint64_t epoch,uint64_t sid) {
    return wsg_claim_handle(a,i,mode,backend,epoch,sid,NULL);
}
static inline bool wsg_claim(WsgArena *a,int i,uint32_t mode,uint32_t backend,uint64_t epoch) {
    return a && wsg_claim_session(a,i,mode,backend,epoch,wsg_load(&a->header.session_id));
}

/* SPSC latest-only mailboxes. Client must hold a pin. Only the middle bank
 * changes ownership by exchange; never index a malformed bank selector. */
static inline void wsg_mail_init(WsgMailbox *m) {
    m->req_front=m->rep_front=0;
    m->req_middle=m->rep_middle=1;
    m->req_back=m->rep_back=2;
}
static inline uint32_t wsg_swap_bank(uint32_t *middle,uint32_t bank) {
    return __atomic_exchange_n(middle,bank,__ATOMIC_ACQ_REL)&3u;
}
static inline void wsg_post(WsgSlot *s,const WsgRequest *r) {
    WsgMailbox *m=&s->mailbox;
    uint32_t b=m->req_back;
    if (b>=3) return;
    m->requests[b]=*r;
    m->req_back=wsg_swap_bank(&m->req_middle,b|WSG_DIRTY);
}
static inline const WsgRequest *wsg_acquire_request(WsgSlot *s) {
    WsgMailbox *m=&s->mailbox;
    if (!(wsg_load(&m->req_middle)&WSG_DIRTY) || m->req_front>=3) return NULL;
    uint32_t b=wsg_swap_bank(&m->req_middle,m->req_front);
    m->req_front=b;
    return b<3 ? &m->requests[b] : NULL;
}
static inline bool wsg_take(WsgSlot *s,WsgRequest *r) {
    const WsgRequest *v=wsg_acquire_request(s);
    if (!v) return false;
    *r=*v;
    return true;
}
static inline void wsg_reply(WsgSlot *s,const WsgReply *r) {
    WsgMailbox *m=&s->mailbox;
    uint32_t b=m->rep_back;
    if (b>=3) return;
    m->replies[b]=*r;
    m->rep_back=wsg_swap_bank(&m->rep_middle,b|WSG_DIRTY);
}
static inline bool wsg_receive(WsgSlot *s,WsgReply *r) {
    WsgMailbox *m=&s->mailbox;
    if (!(wsg_load(&m->rep_middle)&WSG_DIRTY) || m->rep_front>=3) return false;
    uint32_t b=wsg_swap_bank(&m->rep_middle,m->rep_front);
    m->rep_front=b;
    if (b>=3) return false;
    *r=m->replies[b];
    return true;
}

/* Positive slack is required. Widen before adding or subtracting. */
static inline int64_t wsg_compute_causal_slack_samples(uint32_t d,uint32_t h,uint32_t l,
                                                        uint32_t k,uint32_t f) {
    return (int64_t)d-h-l-k-f;
}
/* A variable block can delay submission by F-1 AND advance the read by F-1.
 * Charge both edges, never K twice. F is the bound for the entire sequence. */
static inline int64_t wsg_compute_phase_floor(uint32_t d,uint32_t h,uint32_t l,
                                             uint32_t k,uint32_t f) {
    int64_t slack=wsg_compute_causal_slack_samples(d,h,l,k,f);
    if (!f || !h) return -1;
    return f>2 ? slack+2-f : slack;
}
static inline bool wsg_finite(float x) {
    uint32_t bits;
    memcpy(&bits,&x,sizeof bits);
    return (bits&UINT32_C(0x7f800000))!=UINT32_C(0x7f800000);
}
static inline bool wsg_between(float x,float low,float high) {
    return wsg_finite(x) && x>=low && x<=high;
}
/* Generic envelope validation: identity, sequence, completion deadline, status,
 * and opaque payload size bound. Plugin decoders validate domain payloads. */
static inline bool wsg_reply_envelope_valid(const WsgReply *r,uint64_t sid,uint64_t gen,uint64_t epoch,
                                            uint64_t seq,uint64_t deadline,uint32_t expected_max_bytes) {
    uint32_t cap = (expected_max_bytes && expected_max_bytes <= (uint32_t)WSG_REP_MAX_BYTES)
                   ? expected_max_bytes : (uint32_t)WSG_REP_MAX_BYTES;
    return r && sid && gen && epoch && seq &&
           r->session_id==sid && r->slot_generation==gen &&
           r->binding_epoch==epoch && r->seq==seq &&
           r->finished_ns && r->finished_ns<=deadline &&
           r->status==WSG_REPLY_OK && r->payload_bytes<=cap;
}

/* Forward window using input BEFORE this callback's commit. Scratch only; do
 * not arm the fade without the retained history check in wsg_copy_wet. */
static inline bool wsg_wet_span(const float *ring,uint64_t input,uint64_t processed,
                                uint64_t ready,uint64_t first,uint64_t prev_ready,
                                uint32_t frames,uint32_t k,float *scratch) {
    if (!ring || !scratch || !frames || frames>WSG_RING/2 || k>WSG_K_MAX || input>UINT64_MAX-frames ||
        processed>input || input-processed>WSG_RING-frames || ready>processed || ready<prev_ready ||
        first>ready || input-first>WSG_RING || ready-first<frames+k) return false;
    for (uint32_t i=0;i<frames+k;i++) {
        float x=ring[(first+i)%WSG_RING];
        if (!wsg_between(x,-16,16)) return false;
        scratch[i]=x;
    }
    return true;
}
/* first = client wet-consumption cursor. Protect [first-k,first+frames+k)
 * with read_cursor until this call completes. Discard scratch on failure. */
static inline bool wsg_copy_wet(const float *ring,uint64_t input,uint64_t processed,
                                uint64_t ready,uint64_t first,uint64_t prev_ready,
                                uint32_t frames,uint32_t k,float *scratch) {
    if (!k || k>WSG_K_MAX || first<k || first>input || input-(first-k)>WSG_RING ||
        !wsg_wet_span(ring,input,processed,ready,first,prev_ready,frames,k,scratch)) return false;
    for (uint32_t i=0;i<k;i++) if (!wsg_between(ring[(first-k+i)%WSG_RING],-16,16)) return false;
    return true;
}
#endif

#pragma once
#include "rt_claim.hpp"
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

inline uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return uint64_t(ts.tv_sec)*1000000000+ts.tv_nsec;
}

// Only an expired, explicitly identified claimant or crashed callback holder
// can be unpinned by the daemon. A stopped process, a reused PID, an unknown
// owner or an ambiguous kernel result must leave the pin intact.
inline bool drain_claim(WsgControl& c) {
    using namespace wsg_claim_detail;
    const auto gate=wsg_load(&c.gate);
    if ((gate & (WSG_STATE_MASK|WSG_PIN)) != (unsigned(WSG_REVOKING)|WSG_PIN)) return false;
    auto token=wsg_load(&c.owner_token);
    if (!is_claim_owner(token)) token=wsg_load(&c.lease_cursor);
    if (!is_claim_owner(token)) return false;
    const auto pid=pid_t(token & pid_mask);
    if (token!=owner_token(pid) || kill(pid,0)==0 || errno!=ESRCH) return false;
    return wsg_gate_cas(&c,gate,gate & ~uint64_t(WSG_PIN));
}

// Only the owner of the exclusive file lock may retire a page. The dispatcher
// also checks the device fence before calling recycle.
inline bool recycle(WsgSlot& s) {
    auto& c=s.ctrl;
    const auto gen=wsg_generation(&c);
    if (gen==WSG_GEN_MAX || wsg_load(&c.gate)!=wsg_gate(gen,WSG_REVOKING)) return false;
    wsg_store(&c.session_id,0);
    wsg_store(&c.binding_epoch,0);
    wsg_store(&c.owner_token,wsg_claim_detail::free_cursor(gen+1));
    wsg_store(&c.lease_cursor,wsg_claim_detail::free_cursor(gen+1));
    wsg_store(&c.completed,0); wsg_store(&c.expired,0);
    c.mode=c.backend=c.reject_reason=c.cost_units=0;
    c.engine_id_hash=c.model_sha256_prefix=0;
    c.sample_rate=c.channels=c.hop_frames=c.delay_frames=c.engine_slot=0;
    std::memset(&s.mailbox,0,sizeof s.mailbox);
    std::memset(&s.stream,0,sizeof s.stream);
    wsg_mail_init(&s.mailbox);
    // A stale callback's gate CAS cannot even pin the new generation.
    wsg_store(&c.gate,wsg_gate(gen+1,WSG_FREE));
    return true;
}

inline void heartbeat(WsgHeader& h, uint64_t now) {
    const auto previous=wsg_load(&h.heartbeat_mono_ns);
    if (!previous || now<previous || now-previous>WSG_STALE_NS)
        wsg_store(&h.healthy_since_ns,now);
    wsg_store(&h.heartbeat_mono_ns,now);
}

class ArenaOwner {
    int fd=-1;
    WsgArena* a=nullptr;
    void close_all() {
        if (a) munmap(a,sizeof(*a));
        if (fd>=0) close(fd);
    }
public:
    ArenaOwner(const ArenaOwner&)=delete;
    WsgArena& get() const { return *a; }
    explicit ArenaOwner(const std::string& path, uint32_t total_cost_units,
                        uint32_t backend_caps_mask, uint32_t engine_count = 1u,
                        mode_t arena_mode = 0660) {
        try {
            fd=open(path.c_str(),O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,arena_mode);
            if (fd<0 || flock(fd,LOCK_EX|LOCK_NB)) throw std::runtime_error("arena open or lock failed");
            struct stat st{};
            if (fstat(fd,&st) || !S_ISREG(st.st_mode)) throw std::runtime_error("invalid arena file");
            (void)fchmod(fd, arena_mode & 0777);
            bool fresh=st.st_size==0;
            if (fresh ? ftruncate(fd,sizeof(WsgArena))!=0 : size_t(st.st_size)!=sizeof(WsgArena))
                throw std::runtime_error("wrong arena size");
            auto p=mmap(nullptr,sizeof(WsgArena),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
            if (p==MAP_FAILED) throw std::runtime_error("arena mmap");
            a=static_cast<WsgArena*>(p);
            auto& h=a->header;
            if (!fresh && !h.magic && !h.session_id && !h.heartbeat_mono_ns &&
                (!h.abi_version || h.abi_version==WSG_ABI_VERSION) &&
                (!h.arena_bytes || h.arena_bytes==sizeof(*a)))
                fresh=true; // first creator died before publishing any header
            if (!fresh && (!wsg_compatible(&h) || wsg_load(&h.session_id)==UINT64_MAX))
                throw std::runtime_error("incompatible arena");
            if (mlock(a,sizeof(*a))) throw std::runtime_error("arena mlock");
            wsg_store(&h.heartbeat_mono_ns,0);
            if (fresh) {
                h.abi_version=WSG_ABI_VERSION;
                h.arena_bytes=sizeof(*a);
                wsg_store(&h.magic,WSG_MAGIC);
            }
            // Neither the inode nor its size changes on restart. No client
            // can use this session until the final heartbeat publication.
            __atomic_fetch_add(&h.session_id,1,__ATOMIC_SEQ_CST);
            for (auto& s:a->slots) {
                // Revoke even FREE generations to close in-progress claim
                // attempts. Do not exchange away a concurrent callback pin.
                auto& c=s.ctrl;
                uint64_t gate;
                do {
                    gate=wsg_load(&c.gate);
                } while (!wsg_gate_cas(&c,gate,wsg_gate(gate>>WSG_GEN_SHIFT,WSG_REVOKING|(gate&WSG_PIN))));
                recycle(s); // the scheduler will drain remaining pinned slots
            }
            wsg_store(&h.total_cost_units,total_cost_units);
            wsg_store(&h.used_cost_units,0);
            wsg_store(&h.active_slots,0);
            wsg_store(&h.reserved_slots,0);
            wsg_store(&h.engine_count,engine_count);
            wsg_store(&h.backend_caps_mask,backend_caps_mask);
            heartbeat(h,mono_ns());
        } catch (...) { close_all(); throw; }
    }
    ~ArenaOwner() { wsg_store(&a->header.heartbeat_mono_ns,0); close_all(); }
};

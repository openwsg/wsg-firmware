#include "rt_client.hpp"
#include "model_fixture.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <new>
#include <optional>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xmmintrin.h>

namespace {
using namespace wsg_ref_payload;
constexpr unsigned rounds = 16;
constexpr uint64_t second = 1'000'000'000;

uint64_t now() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) _exit(9);
    return uint64_t(ts.tv_sec) * second + ts.tv_nsec;
}

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class F>
void await(F done, const char* why, uint64_t limit = 3 * second) {
    const auto start = now();
    while (!done()) {
        check(now() - start < limit, why);
        usleep(200);
    }
}

struct Process {
    pid_t pid = -1;
    Process() = default;
    Process(const Process&) = delete;
    ~Process() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
    template<class F>
    void start(F run) {
        const auto parent = getpid();
        pid = fork();
        check(pid >= 0, "fork");
        if (!pid) {
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent) _exit(8);
            run();
            _exit(0);
        }
    }
    bool finished(int expected = 0) {
        int status{};
        auto rc = waitpid(pid, &status, WNOHANG | WUNTRACED);
        if (!rc || (rc < 0 && errno == EINTR)) return false;
        check(rc == pid, "waitpid");
        if (!WIFSTOPPED(status)) pid = -1;
        if (expected == SIGSTOP && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP) return true;
        if (expected == SIGKILL && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) return true;
        if (!expected && WIFEXITED(status) && !WEXITSTATUS(status)) return true;
        if (WIFEXITED(status))
            throw std::runtime_error("unexpected child exit " + std::to_string(WEXITSTATUS(status)));
        throw std::runtime_error("unexpected child signal " +
                                 std::to_string(WIFSTOPPED(status) ? WSTOPSIG(status) : WTERMSIG(status)));
    }
    void wait(int expected = 0) {
        await([&]{ return finished(expected); }, "waiting for child");
    }
    void signal(int sig) { check(pid > 0 && kill(pid, sig) == 0, "kill"); }
};

struct Fixture {
    std::string arena, model, manifest, directory;
    void prepare(const char* cpu_so, const char* gpu_so) {
        char temp[] = "/tmp/openwsg-test-XXXXXX";
        check(mkdtemp(temp), "model directory");
        directory = temp;
        model = model_fixture::install(directory, model_fixture::image(0.5f));
        const auto cpu_abs = std::filesystem::canonical(cpu_so).string();
        const auto gpu_abs = std::filesystem::canonical(gpu_so).string();
        const auto cpu_sha = wsg::model_detail::digest_file(cpu_abs);
        const auto gpu_sha = wsg::model_detail::digest_file(gpu_abs);
        const auto mod_sha = wsg::model_detail::digest_file(model);
        manifest = directory + "/engines.json";
        std::ofstream out(manifest, std::ios::binary);
        out << "{\n"
            << "  \"schema\": 1,\n"
            << "  \"total_cost_units\": 64,\n"
            << "  \"engines\": [\n"
            << "    {\"id\":\"openwsg.test.generic_cpu\",\"engine_path\":\"" << cpu_abs
            << "\",\"engine_sha256\":\"" << cpu_sha << "\",\"model_path\":\"" << model
            << "\",\"model_sha256\":\"" << mod_sha << "\",\"cost_units\":1,\"max_lanes\":64},\n"
            << "    {\"id\":\"openwsg.test.async_gpu\",\"engine_path\":\"" << gpu_abs
            << "\",\"engine_sha256\":\"" << gpu_sha << "\",\"model_path\":\"" << model
            << "\",\"model_sha256\":\"" << mod_sha << "\",\"cost_units\":4,\"max_lanes\":16}\n"
            << "  ]\n"
            << "}\n";
        check(bool(out.flush()), "write engines.json");
        std::string path = "/dev/shm/openwsg_test_" + std::to_string(getpid());
        int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        check(fd >= 0, "exclusive test arena");
        close(fd);
        arena.swap(path);
    }
    ~Fixture() {
        if (!arena.empty()) unlink(arena.c_str());
        if (!manifest.empty()) unlink(manifest.c_str());
        if (!model.empty()) unlink(model.c_str());
        if (!directory.empty()) rmdir(directory.c_str());
    }
};

struct Service {
    const char *program, *manifest, *path;
    Process daemon{};
    cpu_set_t pinned{};
    WsgArena* arena{};
    ino_t inode{};

    void launch() {
        cpu_set_t allowed;
        check(!sched_getaffinity(0, sizeof allowed, &allowed), "available CPUs");
        CPU_ZERO(&pinned);
        std::string list;
        for (int i = 0; i < CPU_SETSIZE && CPU_COUNT(&pinned) < 2; ++i) {
            if (!CPU_ISSET(i, &allowed)) continue;
            CPU_SET(i, &pinned);
            if (!list.empty()) list += ',';
            list += std::to_string(i);
        }
        const auto count = std::to_string(CPU_COUNT(&pinned));
        daemon.start([&] {
            execl(program, program, "--engines", manifest, "--arena", path,
                  "--workers", count.c_str(), "--cpu-affinity", list.c_str(), "--test-capacity-64",
                  static_cast<char*>(nullptr));
            _exit(127);
        });
    }
    void open_arena() {
        struct stat st{};
        await([&] {
            check(!daemon.finished(), "daemon exited before startup");
            return !stat(path, &st) && st.st_size == sizeof(WsgArena);
        }, "daemon did not create arena");
        check((st.st_mode & 0777) == 0660, "arena default mode is not 0660");
        inode = st.st_ino;
        const int fd = open(path, O_RDWR | O_CLOEXEC);
        check(fd >= 0, "arena open");
        auto p = mmap(nullptr, sizeof(WsgArena), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        check(p != MAP_FAILED, "arena mmap");
        arena = static_cast<WsgArena*>(p);
        await([&] { return wsg_load(&arena->header.heartbeat_mono_ns) &&
                           wsg_compatible(&arena->header); }, "invalid arena");
    }
    void check_workers() const {
        cpu_set_t seen{};
        const auto tasks = "/proc/" + std::to_string(daemon.pid) + "/task";
        for (const auto& task : std::filesystem::directory_iterator(tasks)) {
            int tid = std::stoi(task.path().filename());
            check(sched_getscheduler(tid) == SCHED_OTHER, "daemon scheduling policy");
            if (tid == daemon.pid) continue;
            cpu_set_t mask;
            check(!sched_getaffinity(tid, sizeof mask, &mask), "worker affinity");
            if (CPU_COUNT(&mask) == 1) CPU_OR(&seen, &seen, &mask);
        }
        check(CPU_EQUAL(&seen, &pinned), "missing pinned worker");
    }
    void crash() {
        daemon.signal(SIGKILL);
        daemon.wait(SIGKILL);
    }
    void check_inode() const {
        struct stat st{};
        check(!stat(path, &st) && st.st_ino == inode, "daemon replaced arena");
    }
    void drain() const {
        await([&] {
            for (auto& slot : arena->slots)
                if (wsg_state(&slot.ctrl) != WSG_FREE) return false;
            return !wsg_load(&arena->header.reserved_slots) &&
                   !wsg_load(&arena->header.used_cost_units);
        }, "reservation leaked");
    }
    ~Service() { if (arena) munmap(arena, sizeof(WsgArena)); }
};

struct Score {
    uint32_t crash, offline;
    uint64_t before, after, age_ns, paused_ns, accepted;
};

#ifdef WSG_SANITIZED
constexpr char syscall_report[] = R"("seccomp":"disabled for sanitizer runtime","rt_syscalls":null)";
#else
constexpr char syscall_report[] = R"("seccomp":"exit/exit_group only","rt_syscalls":0)";
void seal() {
    sock_filter rules[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_exit_group, 2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_exit, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    };
    sock_fprog program{5, rules};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program)) _exit(10);
}
#endif

template<class F>
void poll_host(int code, F done) {
    const auto start = now();
    while (!done()) {
        if (now() - start > 3 * second) _exit(code);
        _mm_pause();
    }
}

void host(WsgArena* arena, Score& score) {
    const uint64_t cpu_hash = wsg_fnv1a64("openwsg.test.generic_cpu");
    const uint64_t gpu_hash = wsg_fnv1a64("openwsg.test.async_gpu");
    std::optional<RtClient> lanes[64];
    for (auto& x : lanes) x.emplace(arena, WSG_MODE_A, WSG_CPU, cpu_hash);
    RtClient extra(arena, WSG_MODE_A, WSG_CPU, cpu_hash);
    RtClient a(arena, WSG_MODE_A, WSG_CPU, cpu_hash);
    RtClient b(arena, WSG_MODE_B, WSG_GPU, gpu_hash);
    float tone[kHop], audio[kHop], wet[kHop];
    for (uint32_t i = 0; i < kHop; ++i) tone[i] = .1f * std::sin(.13f * i);
    WsgReply reply{};
    auto& h = arena->header;
#ifndef WSG_SANITIZED
    seal();
#endif
    poll_host(11, [&] {
        bool all = true;
        const auto t = now();
        for (auto& c : lanes) { c->tick(t); all &= c->ready(); }
        return all;
    });
    for (unsigned seq = 1; seq <= rounds; ++seq) {
        const auto t = now();
        for (auto& c : lanes) {
            c->tick(t);
            if (!c->post(tone, seq, t + second)) _exit(12);
        }
        for (auto& c : lanes) {
            poll_host(13, [&] { return c->receive(reply); });
            if (reply.seq != seq || !c->armed() || c->held()) _exit(14);
            std::memcpy(audio, tone, sizeof tone);
            c->render(audio, kHop);
            for (float x : audio) if (!std::isfinite(x)) _exit(15);
            ++score.accepted;
        }
    }
    auto& muted = arena->slots[lanes[0]->index].ctrl;
    auto& bypass = arena->slots[lanes[1]->index].ctrl;
    const auto gen = lanes[0]->generation;
    lanes[0]->suspend(true);
    lanes[1]->suspend(true, RtClient::Pause::Bypass);
    extra.tick(now());
    poll_host(16, [&] { extra.tick(now()); return extra.rejected(); });
    if (extra.reject_reason() != WSG_NO_QUOTA || extra.index >= 0) _exit(17);
    extra.release();
    const auto start = now();
    do {
        const auto t = now();
        for (auto& c : lanes) c->tick(t);
        if (wsg_state(&muted) != WSG_SUSPENDED || wsg_state(&bypass) != WSG_SUSPENDED ||
            wsg_load(&h.reserved_slots) != 64 || wsg_load(&h.used_cost_units) != 64 ||
            wsg_load(&muted.completed) != rounds ||
            wsg_load(&bypass.completed) != rounds || lanes[0]->post(tone, 100, t + second))
            _exit(18);
        while (now() - t < 2'000'000) _mm_pause();
        score.paused_ns = now() - start;
    } while (score.paused_ns <= WSG_LEASE_NS + 10'000'000);
    lanes[0]->suspend(false);
    if (!lanes[0]->ready() || lanes[0]->generation != gen) _exit(19);
    for (auto& c : lanes) c->release();
    poll_host(20, [&] { return !wsg_load(&h.reserved_slots) && !wsg_load(&h.used_cost_units); });

    poll_host(21, [&] {
        auto t = now();
        a.tick(t); b.tick(t);
        return a.ready() && b.ready();
    });
    if (wsg_load(&h.used_cost_units) != 5u) _exit(21);
    auto wave = [&](uint64_t deadline, bool online) {
        constexpr uint32_t block = kHop / 2;
        static_assert(block <= kMaxBlock);
        for (uint32_t j = 0; j < kHop; j += block)
            if (b.stream(tone + j, wet + j, block, deadline) != online) _exit(36);
    };
    auto hop = [&](unsigned seq) {
        auto t = now();
        a.tick(t); b.tick(t);
        if (!a.ready() || !b.ready()) _exit(22);
        auto& stream = arena->slots[b.index].stream;
        if (!a.post(tone, seq, t + second)) _exit(22);
        wave(t + second, true);
        poll_host(23, [&] { return a.receive(reply); });
        poll_host(24, [&] { return wsg_load(&stream.wet_cursor) == wsg_load(&stream.in_cursor); });
        std::memcpy(audio, tone, sizeof tone);
        a.render(audio, kHop);
    };
    for (unsigned n = 1; n <= 16; ++n) hop(n);
    if (a.held() || !a.armed() || b.dry()) _exit(25);
    score.before = a.session;
    const auto fingerprint = a.eq_fingerprint(), generation = a.generation;
    const int index = a.index;
    wsg_store(&score.crash, 1);
    poll_host(26, [&] {
        auto t = now();
        a.tick(t); b.tick(t);
        return !a.ready() && !b.ready();
    });
    wave(now() + second, false);
    if (!b.dry()) _exit(27);
    for (uint32_t i = kFade; i < kHop; ++i)
        if (wet[i] != tone[(kHop + i - kDelay % kHop) % kHop]) _exit(28);
    wsg_store(&score.offline, 1);
    poll_host(29, [&] {
        auto t = now();
        a.tick(t); b.tick(t);
        std::memcpy(audio, tone, sizeof tone);
        a.render(audio, kHop);
        if (!a.held() || a.eq_fingerprint() != fingerprint || !b.dry()) _exit(30);
        if (a.session != score.before && (a.index >= 0 || b.index >= 0) && !score.age_ns) {
            const auto since = wsg_load(&h.healthy_since_ns);
            const auto beat = wsg_load(&h.heartbeat_mono_ns);
            if (!since || beat < since || beat - since < WSG_HEALTH_NS) _exit(31);
            score.age_ns = beat - since;
        }
        return a.ready() && b.ready();
    });
    score.after = a.session;
    if (score.after != score.before + 1 || b.session != a.session || !score.age_ns ||
        a.index != index || a.generation != generation + 1 ||
        arena->slots[a.index].ctrl.mode != WSG_MODE_A || arena->slots[a.index].ctrl.backend != WSG_CPU ||
        arena->slots[b.index].ctrl.mode != WSG_MODE_B || arena->slots[b.index].ctrl.backend != WSG_GPU)
        _exit(32);
    hop(1);
    if (!a.held() || a.eq_fingerprint() != fingerprint || !b.dry()) _exit(33);
    hop(2);
    if (a.held() || !b.dry()) _exit(34);
    static_assert(kDelay + kFade == 3 * kHop);
    hop(3); hop(4);
    if (!b.dry()) _exit(35);
    hop(5);
    if (b.dry()) _exit(37);
    for (unsigned n = 6; n <= 8; ++n) hop(n);
    if (a.held() || b.dry() || b.locked() || a.locked()) _exit(35);
    for (uint32_t i = 0; i < kHop; ++i)
        if (wet[i] != .5f * tone[(kHop + i - kDelay % kHop) % kHop]) _exit(36);
    a.release(); b.release();
}

void run_host(Service& svc, Score& score) {
    Process rt;
    rt.start([&] { host(svc.arena, score); });
    bool killed = false, restarted = false;
    await([&] {
        if (!killed && wsg_load(&score.crash)) { svc.crash(); killed = true; }
        if (killed && !restarted && wsg_load(&score.offline)) { svc.launch(); restarted = true; }
        return rt.finished();
    }, "RT process timed out", 15 * second);
    check(restarted && score.accepted == 64 * rounds, "incomplete host test");
    svc.check_inode();
    svc.drain();
}

void crashed_active_pin(Service& svc) {
    auto& a = *svc.arena;
    auto& h = a.header;
    const auto reaped_before = wsg_load(&h.reaped);
    const auto sid = wsg_load(&h.session_id);
    const uint64_t g0 = wsg_generation(&a.slots[0].ctrl);
    const uint64_t g1 = wsg_generation(&a.slots[1].ctrl);
    Process victims[2];
    const auto start = now();

    // Victim 0: RtClient activates slot 0, pins WSG_ACTIVE | WSG_PIN, then crashes via SIGKILL.
    victims[0].start([&] {
        RtClient c(&a);
        poll_host(50, [&] { c.tick(now()); return c.ready(); });
        if (c.index != 0) _exit(51);
        if (!wsg_enter(&a, 0, c.session, c.generation, c.epoch)) _exit(52);
        raise(SIGSTOP);
    });
    victims[0].wait(SIGSTOP);

    // Victim 1: Pure C ABI wsg_claim_spec_ex (with keep_owner_cursor=false so lease_cursor=5)
    // activates slot 1, pins WSG_ACTIVE | WSG_PIN, then crashes via SIGKILL.
    victims[1].start([&] {
        WsgSlotSpec sp{};
        sp.mode = WSG_MODE_A;
        sp.backend = WSG_CPU;
        sp.sample_rate = 48000u;
        sp.channels = 1u;
        sp.hop_frames = kHop;
        uint64_t gen = 0;
        const uint64_t tok = wsg_probe_owner_token();
        if (!tok || !wsg_claim_spec_ex(&a, 1, &sp, tok, false, 99u, sid, &gen)) _exit(53);
        poll_host(54, [&] { return wsg_state(&a.slots[1].ctrl) == WSG_RESERVED; });
        if (!wsg_enter(&a, 1, sid, gen, 99u)) _exit(55);
        if (!wsg_move(&a.slots[1].ctrl, WSG_RESERVED, WSG_ACTIVE)) _exit(56);
        wsg_store(&a.slots[1].ctrl.lease_cursor, 5u);
        raise(SIGSTOP);
    });
    victims[1].wait(SIGSTOP);

    check(wsg_state(&a.slots[0].ctrl) == WSG_ACTIVE && (wsg_load(&a.slots[0].ctrl.gate) & WSG_PIN) &&
          wsg_state(&a.slots[1].ctrl) == WSG_ACTIVE && (wsg_load(&a.slots[1].ctrl.gate) & WSG_PIN) &&
          wsg_load(&h.reserved_slots) == 2u && wsg_load(&h.used_cost_units) == 2u,
          "victims not pinned in WSG_ACTIVE");

    for (auto& v : victims) {
        v.signal(SIGKILL);
        v.wait(SIGKILL);
    }

    await([&] {
        return wsg_state(&a.slots[0].ctrl) == WSG_FREE &&
               wsg_state(&a.slots[1].ctrl) == WSG_FREE &&
               wsg_load(&h.reserved_slots) == 0u &&
               wsg_load(&h.used_cost_units) == 0u;
    }, "crashed WSG_ACTIVE|WSG_PIN leaked slot or quota");

    check(now() - start >= WSG_LEASE_NS &&
          wsg_load(&h.reaped) >= reaped_before + 2 &&
          wsg_generation(&a.slots[0].ctrl) == g0 + 1 &&
          wsg_generation(&a.slots[1].ctrl) == g1 + 1,
          "crashed pin reclamation bypassed lease or generation increment");
    svc.drain();
}

void abandoned_claims(Service& svc) {
    auto& a = *svc.arena;
    auto& h = a.header;
    const auto reaped = wsg_load(&h.reaped);
    const auto start = now();
    Process owners[2];
    uint64_t gen[2];
    for (int i = 0; i < 2; ++i) {
        auto& c = a.slots[i].ctrl;
        gen[i] = wsg_generation(&c);
        owners[i].start([&] {
            const auto token = wsg_claim_detail::owner_token(getpid());
            if (!token || !wsg_gate_cas(&c, wsg_gate(gen[i], WSG_FREE),
                                         wsg_gate(gen[i], WSG_CLAIMING))) _exit(46);
            if (i == 0) raise(SIGSTOP);
            if (wsg_claim_detail::pin_claim(c, gen[i], token) != (i == 1)) _exit(47);
            if (i == 1) raise(SIGSTOP);
        });
        owners[i].wait(SIGSTOP);
    }
    owners[1].signal(SIGKILL);
    owners[1].wait(SIGKILL);
    await([&] {
        return wsg_load(&h.reaped) == reaped + 2 && wsg_state(&a.slots[0].ctrl) == WSG_FREE &&
               wsg_state(&a.slots[1].ctrl) == WSG_FREE;
    }, "abandoned CLAIMING leaked");
    check(now() - start >= WSG_LEASE_NS && !wsg_load(&h.reserved_slots), "claim lease bypassed");
    RtClient first(&a), second(&a);
    await([&] {
        first.tick(now());
        second.tick(now());
        return first.ready() && second.ready();
    }, "cannot reuse abandoned claims");
    check(first.index == 0 && second.index == 1 && first.generation == gen[0] + 1 &&
          second.generation == gen[1] + 1, "wrong claim generation");
    const auto before = a.slots[0];
    owners[0].signal(SIGCONT);
    owners[0].wait();
    check(!std::memcmp(&before, &a.slots[0], sizeof before), "delayed claimant wrote to new slot");
    first.release();
    second.release();
    svc.drain();
}

void stop_owner(WsgArena* arena, int index) {
    RtClient c(arena);
    poll_host(40, [&] { c.tick(now()); return c.ready(); });
    if (c.index != index) _exit(41);
    auto& slot = arena->slots[index];
    auto gate = wsg_load(&slot.ctrl.gate);
    auto enter = [&] { return wsg_enter(arena, index, c.session, c.generation, c.epoch); };
    if (index == 1 && !enter()) _exit(42);
    raise(SIGSTOP);
    if (index == 1) {
        if (wsg_state(&slot.ctrl) != WSG_REVOKING) _exit(43);
        wsg_leave(&slot);
        raise(SIGSTOP);
    }
    if (wsg_gate_cas(&slot.ctrl, gate, gate | WSG_PIN) || enter()) _exit(44);
    float tone[kHop]{1.f};
    if (c.post(tone, 77, now() + second)) _exit(45);
    c.suspend(true);
    c.release();
}

uint64_t fence(Service& svc, bool restart) {
    auto* arena = svc.arena;
    auto& first = arena->slots[0].ctrl;
    auto& held = arena->slots[1].ctrl;
    auto& h = arena->header;
    const auto session = wsg_load(&h.session_id), reaped = wsg_load(&h.reaped);
    Process owners[2];
    const auto start = now();
    for (int i = 0; i < 2; ++i) {
        owners[i].start([&] { stop_owner(arena, i); });
        owners[i].wait(SIGSTOP);
    }
    const auto g0 = wsg_generation(&first), g1 = wsg_generation(&held);
    check(wsg_state(&first) == WSG_ACTIVE && wsg_state(&held) == WSG_ACTIVE &&
          (wsg_load(&held.gate) & WSG_PIN), "owners were not stopped in the expected states");
    if (restart) { svc.crash(); svc.launch(); }
    await([&] { return wsg_state(&first) == WSG_FREE && wsg_state(&held) == WSG_REVOKING &&
                        wsg_load(&h.heartbeat_mono_ns) && (restart || wsg_load(&h.reaped) >= reaped + 2);
          }, "reap while pinned");
    const auto elapsed = now() - start;
    if (restart) {
        svc.check_inode();
        check(wsg_load(&h.session_id) == session + 1, "stale session");
    } else {
        check(elapsed >= WSG_LEASE_NS, "early lease reap");
    }
    check(wsg_generation(&first) == g0 + 1 && wsg_generation(&held) == g1 &&
          (wsg_load(&held.gate) & WSG_PIN), "premature recycling");
    RtClient a(arena), b(arena);
    auto claim = [&](RtClient& c, int i) {
        await([&] { c.tick(now()); return c.ready(); }, "new tenant");
        check(c.index == i, "wrong slot reused");
    };
    claim(a, 0);
    owners[1].signal(SIGCONT);
    owners[1].wait(SIGSTOP);
    await([&] { return wsg_state(&held) == WSG_FREE; }, "released pin still blocked");
    claim(b, 1);
    check(b.generation == g1 + 1, "generation fence");
    WsgSlot before[2];
    std::memcpy(before, arena->slots, sizeof before);
    for (auto& child : owners) { child.signal(SIGCONT); child.wait(); }
    check(!std::memcmp(before, arena->slots, sizeof before), "zombie changed new tenant");
    a.release(); b.release();
    svc.drain();
    return elapsed;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 5) return 2;
    Fixture fixture;
    fixture.prepare(argv[2], argv[3]);
    Service svc{argv[1], fixture.manifest.c_str(), fixture.arena.c_str()};
    svc.launch();
    svc.open_arena();
    svc.check_workers();
    {
        Process gate;
        gate.start([&] {
            execl(argv[4], argv[4], svc.path, "64", "2", static_cast<char*>(nullptr));
            _exit(127);
        });
        gate.wait();
        svc.drain();
    }
    auto page = mmap(nullptr, sizeof(Score), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(page != MAP_FAILED, "test scoreboard");
    auto& score = *new(page) Score{};
    run_host(svc, score);
    crashed_active_pin(svc);
    abandoned_claims(svc);
    auto lease = fence(svc, false);
    fence(svc, true);
    svc.daemon.signal(SIGTERM);
    svc.daemon.wait();
    std::printf("{%s,\"engines\":2,\"total_cost_units\":64,\"lanes\":64,"
                "\"rounds\":%u,\"replies\":%llu,\"no_quota_65\":true,"
                "\"mute_bypass_retained_ns\":%llu,\"session\":[%llu,%llu],\"same_inode\":true,"
                "\"sigkill\":true,\"healthy_at_claim_ns\":%llu,\"hold_after_one\":true,"
                "\"resume_after_two\":true,\"wave_rearm_after_two_full_hops\":true,"
                "\"delayed_dry\":true,\"same_tier\":true,"
                "\"lease_test_elapsed_ns\":%llu,\"lease_fence\":true,\"restart_fence\":true,"
                "\"sigstop_before_and_during_pin\":true,\"new_slots_byte_identical\":true,"
                "\"abandoned_claims_recycled\":2,\"stale_claim_fenced\":true}\n",
                syscall_report, rounds, (unsigned long long)score.accepted, (unsigned long long)score.paused_ns,
                (unsigned long long)score.before, (unsigned long long)score.after,
                (unsigned long long)score.age_ns, (unsigned long long)lease);
    munmap(page, sizeof(Score));
} catch (const std::exception& e) {
    std::fprintf(stderr, "integration: %s\n", e.what());
    return 1;
}

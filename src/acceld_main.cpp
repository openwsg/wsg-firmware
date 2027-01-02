#include "calibrate.hpp"
#include "engine_registry.hpp"
#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <system_error>

namespace {
using namespace wsg;
volatile sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

int number(std::string_view s) {
    int n;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc{} || p != s.data() + s.size() || n < 0)
        throw std::runtime_error("invalid nonnegative integer");
    return n;
}
mode_t parse_arena_mode(std::string_view s) {
    unsigned m = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), m, 8);
    if (ec != std::errc{} || p != s.data() + s.size() || m > 0777u || (m & 0600u) != 0600u || (m & 0111u) != 0u)
        throw std::runtime_error("invalid octal --arena-mode (require rw owner, no execute bits)");
    return mode_t(m);
}
std::vector<int> affinity(std::string_view text) {
    std::vector<int> cores;
    if (text.starts_with("0x")) {
        uint64_t mask;
        const auto end = text.data() + text.size();
        auto [p, ec] = std::from_chars(text.data() + 2, end, mask, 16);
        if (ec != std::errc{} || p != end || !mask) throw std::runtime_error("invalid CPU mask");
        for (; mask; mask &= mask - 1) cores.push_back(std::countr_zero(mask));
    } else {
        for (;;) {
            auto comma = text.find(',');
            int id = number(text.substr(0, comma));
            if (id >= CPU_SETSIZE || std::find(cores.begin(), cores.end(), id) != cores.end())
                throw std::runtime_error("invalid CPU list");
            cores.push_back(id);
            if (comma == text.npos) break;
            text.remove_prefix(comma + 1);
        }
    }
    return cores;
}

struct Config {
    bool calibrate = false, verify = false;
#ifdef WSG_TEST_CAPACITY
    bool fixture = false;
#endif
    std::map<std::string, std::string> args{
        {"--engines", ""}, {"--engine", ""}, {"--engine-sha256", ""}, {"--model", ""},
        {"--cost-units", "0"}, {"--arena", WSG_DEFAULT_ARENA_PATH}, {"--arena-mode", "0660"},
        {"--quota", "board_quota.json"}, {"--private-key", ""},
        {"--public-key", "board_quota.pub"}, {"--dispatch-cpu", ""}};
    int workers, dispatcher = -1;
    uint32_t cost_units = 0;
    mode_t arena_mode = 0660;
    std::vector<int> cores;
    Config(int argc, char** argv) {
        const char* count = nullptr;
        const char* cpus = std::getenv("OPENWSG_CPU_AFFINITY");
        for (int i = 1; i < argc; ++i) {
            std::string option = argv[i];
            if (option == "--calibrate") calibrate = true;
            else if (option == "--verify") verify = true;
#ifdef WSG_TEST_CAPACITY
            else if (option == "--test-capacity-64") fixture = true;
#endif
            else if (option == "--workers" && i + 1 < argc) count = argv[++i];
            else if ((option == "--cpu-affinity" || option == "--cpu-list") && i + 1 < argc) cpus = argv[++i];
            else if (args.contains(option) && i + 1 < argc) args[option] = argv[++i];
            else throw std::runtime_error("invalid option: " + option);
        }
        if (calibrate && verify) throw std::runtime_error("choose calibration or verification");
        const bool has_manifest = !args["--engines"].empty();
        const bool has_single = !args["--engine"].empty();
        if (has_manifest == has_single)
            throw std::runtime_error("specify either --engines MANIFEST or --engine SO --model WSGM");
        if (has_single && args["--model"].empty())
            throw std::runtime_error("single-engine mode requires --model PATH");
        cost_units = uint32_t(number(args["--cost-units"]));
        arena_mode = parse_arena_mode(args["--arena-mode"]);
        if (cpus) cores = affinity(cpus);
        workers = count ? number(count) : (cores.empty() ? 4 : int(cores.size()));
        if (!args["--dispatch-cpu"].empty()) dispatcher = number(args["--dispatch-cpu"]);
        if (dispatcher >= CPU_SETSIZE || std::find(cores.begin(), cores.end(), dispatcher) != cores.end())
            throw std::runtime_error("need separate dispatcher CPU");
        if (workers < 1 || workers > 8 || (!cores.empty() && int(cores.size()) != workers))
            throw std::runtime_error("need 1..8 workers, one unique CPU per worker");
#ifdef WSG_TEST_CAPACITY
        if (fixture) {
            constexpr std::string_view prefix = "/dev/shm/openwsg_test_";
            auto path = std::string_view(args["--arena"]);
            if (!path.starts_with(prefix) || number(path.substr(prefix.size())) < 1 || calibrate || verify)
                throw std::runtime_error("test capacity requires PID-scoped test arena");
        }
#endif
    }

    EngineRegistryManifest build_manifest() const {
        if (!args.at("--engines").empty())
            return parse_engines_manifest(args.at("--engines"));
        EngineRegistryManifest m{};
        EngineManifestEntry e{};
        e.engine_path = args.at("--engine");
        e.engine_sha256 = args.at("--engine-sha256");
        e.model_path = args.at("--model");
        e.cost_units = cost_units;
        m.engines.push_back(std::move(e));
        return m;
    }

    std::string prefix(const EngineRegistry& reg) const {
        std::string list;
        for (int cpu : cores) {
            if (!list.empty()) list += ',';
            list += std::to_string(cpu);
        }
        return "{\"abi\":" + std::to_string(WSG_ABI_VERSION) +
               ",\"registry\":\"" + reg.fingerprint_sha256() +
               "\",\"engine_count\":" + std::to_string(reg.count()) +
               ",\"workers\":" + std::to_string(workers) +
               ",\"cpu_list\":\"" + list + "\",\"dispatcher\":" + std::to_string(dispatcher) +
               ",\"sample_rate\":48000,\"window_ns\":" + std::to_string(window_ns) +
               ",\"hops\":" + std::to_string(hops) + ",\"total_cost_units\":";
    }
};

uint32_t service_budget(const Config& c, const EngineRegistry& reg, uint32_t manifest_units) {
    if (c.calibrate) return 0u;
#ifdef WSG_TEST_CAPACITY
    if (c.fixture) return manifest_units ? manifest_units : 64u;
#else
    (void)manifest_units;
#endif
    std::ifstream in(c.args.at("--quota"), std::ios::binary);
    std::string doc{std::istreambuf_iterator<char>(in), {}};
    auto payload = verify_quota(doc, c.args.at("--public-key"));
    auto prefix = c.prefix(reg);
    if (!payload.starts_with(prefix))
        throw std::runtime_error("quota/registry/worker configuration mismatch");
    std::string_view rest(payload);
    rest.remove_prefix(prefix.size());
    auto comma = rest.find(',');
    if (comma == rest.npos || !rest.substr(comma).starts_with(",\"locked_bytes\":"))
        throw std::runtime_error("bad quota format");
    const uint32_t units = uint32_t(number(rest.substr(0, comma)));
    if (units == 0 || units > 4096u) throw std::runtime_error("quota cost_units out of range");
    return units;
}

void calibrate(const Config& c, const EngineRegistry& reg,
               const std::vector<std::unique_ptr<EngineDispatch>>& engines,
               uint32_t manifest_total_units) {
    usleep(20000);
    auto start = mono_ns(), used = reg.total_worker_cpu_ns();
    usleep(500000);
    double idle = 100. * double(reg.total_worker_cpu_ns() - used) / double(mono_ns() - start);
    std::string rows;
    bool all_engines_schedulable = !engines.empty();
    uint32_t max_passing_units = 0;
    uint32_t ceiling_units = UINT32_MAX;
    for (size_t idx = 0; idx < engines.size(); ++idx) {
        auto& disp = *engines[idx];
        const bool run_a = (disp.mode_mask() & WSG_ACCEL_MODE_BIT_A) != 0;
        const char* mode_label = run_a ? "A" : "B";
        std::vector<int> tiers;
        for (int lanes : {8, 16, 24, 32, 48, 64}) {
            if (uint32_t(lanes) <= disp.max_lanes()) tiers.push_back(lanes);
        }
        if (tiers.empty() || uint32_t(tiers.back()) < disp.max_lanes()) {
            if (disp.max_lanes() >= 1u && disp.max_lanes() <= 64u)
                tiers.push_back(int(disp.max_lanes()));
        }
        ScopedTempArenaPath temp_arena{uint32_t(idx)};
        uint32_t eng_cap = 0;
        bool eng_prefix_ok = true;
        for (int lanes : tiers) {
            auto t = benchmark(temp_arena.path, disp, lanes, c.dispatcher);
            eng_prefix_ok = eng_prefix_ok && t.passes();
            if (eng_prefix_ok) eng_cap = uint32_t(lanes) * disp.cost_units();
            if (!rows.empty()) rows += ",";
            rows += "{\"engine_index\":" + std::to_string(idx) +
                    ",\"mode\":\"" + mode_label + "\"" +
                    ",\"lanes\":" + std::to_string(lanes) + ",\"cost_units\":" +
                    std::to_string(uint32_t(lanes) * disp.cost_units()) +
                    ",\"rtt_ns\":" + t.rtt.report() + ",\"compute_ns\":" + t.compute.report() +
                    ",\"inference_ns\":" + t.infer.report() + ",\"split_hops\":" + std::to_string(t.split) +
                    ",\"misses\":" + std::to_string(t.misses) +
                    ",\"pass\":" + (t.passes() ? "true" : "false") + "}";
            std::cerr << c.workers << " workers engine[" << idx << "] " << lanes << " " << mode_label
                      << ", p999 " << t.rtt.ns.back() / 1e6 << " ms, misses " << t.misses << '\n';
        }
        if (eng_cap == 0) all_engines_schedulable = false;
        max_passing_units = std::max(max_passing_units, eng_cap);
        if (!eng_prefix_ok) ceiling_units = std::min(ceiling_units, eng_cap);
    }
    uint32_t cap_units = all_engines_schedulable ? std::min(max_passing_units, ceiling_units) : 0u;
    if (manifest_total_units > 0 && manifest_total_units < cap_units)
        cap_units = manifest_total_units;
    auto payload = c.prefix(reg) + std::to_string(cap_units) +
        ",\"locked_bytes\":" + std::to_string(reg.total_locked_bytes()) +
        ",\"idle_pool_cpu_percent\":" + std::to_string(idle) + ",\"trials\":[" + rows + "]}";
    auto signed_doc = sign_quota(payload, c.args.at("--private-key"));
    if (verify_quota(signed_doc, c.args.at("--public-key")) != payload)
        throw std::runtime_error("quota signature");
    std::ofstream out(c.args.at("--quota"), std::ios::binary);
    if (!(out << signed_doc).flush()) throw std::runtime_error("writing signed quota failed");
}

void self_test(const std::string& engine_path) {
    if (!engine_path.empty()) (void)DynamicEngineBackend::probe_sha256(engine_path);
    auto* a = static_cast<WsgArena*>(mmap(nullptr, sizeof(WsgArena), PROT_READ | PROT_WRITE,
                                          MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    if (a == MAP_FAILED) throw std::runtime_error("self-test mmap");
    auto& h = a->header;
    h.magic = WSG_MAGIC;
    h.abi_version = WSG_ABI_VERSION;
    h.arena_bytes = sizeof(*a);
    h.session_id = 1;
    h.total_cost_units = 64;
    h.engine_count = 1;
    heartbeat(h, 1);
    constexpr int last = WSG_SLOTS - 1;
    auto& s = a->slots[last];
    s.ctrl.gate = wsg_gate(1, WSG_FREE);
    bool ok = wsg_claim(a, last, WSG_MODE_A, WSG_CPU, 1) &&
              wsg_move(&s.ctrl, WSG_REQUESTED, WSG_RESERVED) && wsg_enter(a, last, 1, 1, 1) &&
              wsg_move(&s.ctrl, WSG_RESERVED, WSG_ACTIVE);
    munmap(a, sizeof(WsgArena));
    if (!ok) throw std::runtime_error("self-test SHM layout");
    std::cout << "openwsg-acceld: SHM v" << WSG_ABI_VERSION << " (" << sizeof(WsgArena)
              << " bytes, " << WSG_SLOTS << " slots), Engine ABI v"
              << WSG_ACCEL_ENGINE_ABI_VERSION << " OK\n";
}
} // namespace

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--self-test") { self_test({}); return 0; }
    if (argc == 4 && std::string_view(argv[1]) == "--self-test" && std::string_view(argv[2]) == "--engine") {
        self_test(argv[3]); return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--pack") {
        std::cout << wsg::pack_model(argv[2], argv[3]) << "\n"; return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--keygen") {
        wsg::generate_board_key(argv[2], argv[3]); return 0;
    }
    if (argc == 1 || std::string_view(argv[1]) == "--help") {
        std::cout << "openwsg-acceld --self-test [--engine SO] | --pack MODEL_DIR STORE | --keygen PRIVATE PUBLIC\n"
                     "  [--calibrate --private-key PEM | --verify] (--engines MANIFEST | --engine SO [--engine-sha256 HEX] --model SHA.wsgm)\n"
                     "  --quota JSON --public-key PEM [--arena PATH --arena-mode 0660 --workers N --cpu-affinity 0,1,...|0xMASK --dispatch-cpu N]\n";
        return 0;
    }
    sched_param normal{};
    if (sched_setscheduler(0, SCHED_OTHER, &normal))
        throw std::system_error(errno, std::generic_category(), "SCHED_OTHER");
    (void)prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
    Config c(argc, argv);
    const auto manifest = c.build_manifest();
    EngineRegistry reg(manifest, c.workers, c.cores);
    const uint32_t budget = service_budget(c, reg, manifest.total_cost_units);
    if (c.verify) {
        std::cout << "verified units=" << budget << " engines=" << reg.count() << "\n";
        return 0;
    }
    std::vector<std::unique_ptr<EngineDispatch>> owned;
    std::vector<Backend*> backends;
    owned.reserve(reg.count());
    backends.reserve(reg.count());
    for (const auto& item : reg.items()) {
        owned.push_back(std::make_unique<EngineDispatch>(*item.engine, item.max_lanes, item.cost_units));
        backends.push_back(owned.back().get());
    }
    if (c.calibrate) { calibrate(c, reg, owned, manifest.total_cost_units); return 0; }
    signal(SIGINT, stop); signal(SIGTERM, stop);
    pin_dispatcher(c.dispatcher);
    ArenaOwner arena(c.args.at("--arena"), budget, reg.backend_caps_mask(), uint32_t(reg.count()), c.arena_mode);
    EdfScheduler scheduler(arena.get(), std::move(backends));
    serve(scheduler, arena.get(), [] { return stopping != 0; });
    return 0;
} catch (const std::exception& e) {
    std::cerr << "acceld: " << e.what() << "\n";
    return 1;
}

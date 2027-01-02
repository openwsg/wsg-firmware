#pragma once

#include "engine_loader.hpp"
#include "wsgm_model_store.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace wsg {

struct EngineManifestEntry {
    std::string id;
    std::string engine_path;
    std::string engine_sha256;
    std::string model_path;
    std::string model_sha256;
    uint32_t cost_units = 0;   // 0 = use engine vtable default_cost_units
    uint32_t max_lanes = 0;    // 0 = use engine vtable max_lanes
    uint32_t workers = 0;      // 0 = inherit CLI default workers
    uint32_t device_index = 0;
};

struct EngineRegistryManifest {
    uint32_t total_cost_units = 0;
    std::vector<EngineManifestEntry> engines;
};

namespace registry_json {
struct Cursor {
    std::string_view s;
    size_t i = 0;
    void ws() { while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i; }
    bool consume(char c) { ws(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }
    void expect(char c) { if (!consume(c)) throw std::runtime_error(std::string("engines.json expected '") + c + "'"); }
    std::string str() {
        expect('"');
        std::string out;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\') {
                if (++i >= s.size()) throw std::runtime_error("engines.json truncated escape");
                switch (s[i]) {
                case '"': case '\\': case '/': out.push_back(s[i]); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: throw std::runtime_error("engines.json unsupported escape");
                }
            } else {
                out.push_back(s[i]);
            }
            ++i;
        }
        expect('"');
        return out;
    }
    uint32_t u32() {
        ws();
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
            throw std::runtime_error("engines.json expected unsigned integer");
        uint64_t v = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            v = v * 10 + uint64_t(s[i++] - '0');
            if (v > UINT32_MAX) throw std::runtime_error("engines.json integer overflow");
        }
        return uint32_t(v);
    }
};

inline EngineManifestEntry parse_entry(Cursor& c, const std::filesystem::path& base_dir) {
    EngineManifestEntry e{};
    std::set<std::string> seen;
    c.expect('{');
    if (!c.consume('}')) {
        for (;;) {
            const std::string k = c.str();
            if (!seen.insert(k).second) throw std::runtime_error("engines.json duplicate key: " + k);
            c.expect(':');
            if (k == "id") e.id = c.str();
            else if (k == "engine_path") e.engine_path = c.str();
            else if (k == "engine_sha256") e.engine_sha256 = c.str();
            else if (k == "model_path") e.model_path = c.str();
            else if (k == "model_sha256") e.model_sha256 = c.str();
            else if (k == "cost_units") e.cost_units = c.u32();
            else if (k == "max_lanes") e.max_lanes = c.u32();
            else if (k == "workers") e.workers = c.u32();
            else if (k == "device_index") e.device_index = c.u32();
            else throw std::runtime_error("engines.json unknown engine key: " + k);
            if (c.consume('}')) break;
            c.expect(',');
        }
    }
    if (e.engine_path.empty() || e.model_path.empty())
        throw std::runtime_error("engines.json entry requires engine_path and model_path");
    auto resolve = [&](std::string& p) {
        std::filesystem::path fp(p);
        if (fp.is_relative()) p = (base_dir / fp).lexically_normal().string();
    };
    resolve(e.engine_path);
    resolve(e.model_path);
    return e;
}
} // namespace registry_json

inline EngineRegistryManifest parse_engines_manifest(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open engines manifest: " + path);
    std::string doc{std::istreambuf_iterator<char>(in), {}};
    registry_json::Cursor c{doc, 0};
    const auto base = std::filesystem::path(path).parent_path();
    EngineRegistryManifest m{};
    uint32_t schema = 0;
    std::set<std::string> seen;
    c.expect('{');
    if (!c.consume('}')) {
        for (;;) {
            const std::string k = c.str();
            if (!seen.insert(k).second) throw std::runtime_error("engines.json duplicate top-level key: " + k);
            c.expect(':');
            if (k == "schema") schema = c.u32();
            else if (k == "total_cost_units") m.total_cost_units = c.u32();
            else if (k == "engines") {
                c.expect('[');
                if (!c.consume(']')) {
                    for (;;) {
                        m.engines.push_back(registry_json::parse_entry(c, base));
                        if (c.consume(']')) break;
                        c.expect(',');
                    }
                }
            } else {
                throw std::runtime_error("engines.json unknown top-level key: " + k);
            }
            if (c.consume('}')) break;
            c.expect(',');
        }
    }
    c.ws();
    if (c.i != c.s.size()) throw std::runtime_error("engines.json trailing garbage");
    if (schema != 1u) throw std::runtime_error("engines.json schema must be 1");
    if (m.engines.empty() || m.engines.size() > WSG_MAX_ENGINES)
        throw std::runtime_error("engines.json requires 1..16 engines");
    return m;
}

struct LoadedEngine {
    std::unique_ptr<LockedModel> model;
    std::unique_ptr<DynamicEngineBackend> engine;
    uint32_t cost_units = 1;
    uint32_t max_lanes = 64;
    std::vector<int> assigned_cpus;
};

class EngineRegistry {
    std::vector<LoadedEngine> items_;
    std::string fingerprint_;
    size_t total_locked_bytes_ = 0;

public:
    EngineRegistry(const EngineRegistryManifest& manifest, int default_workers,
                   const std::vector<int>& default_cpus) {
        if (manifest.engines.empty() || manifest.engines.size() > WSG_MAX_ENGINES)
            throw std::runtime_error("engine registry requires 1..16 engines");
        std::set<std::tuple<uint64_t, uint64_t, uint32_t>> unique_ids;
        std::vector<std::string> rows;
        items_.reserve(manifest.engines.size());
        size_t cpu_cursor = 0;

        for (const auto& entry : manifest.engines) {
            auto mod = std::make_unique<LockedModel>(entry.model_path);
            if (!entry.model_sha256.empty() && mod->sha256() != entry.model_sha256)
                throw std::runtime_error("model SHA-256 mismatch for " + entry.model_path);
            const int w = entry.workers ? int(entry.workers) : default_workers;
            if (w < 1 || w > 8)
                throw std::runtime_error("engine workers out of range (1..8)");
            std::vector<int> cpus;
            if (!default_cpus.empty()) {
                if (w > int(default_cpus.size()))
                    throw std::runtime_error("engine workers exceed available CPU affinity cores");
                cpus.reserve(size_t(w));
                for (int k = 0; k < w; ++k)
                    cpus.push_back(default_cpus[(cpu_cursor + size_t(k)) % default_cpus.size()]);
                cpu_cursor = (cpu_cursor + size_t(w)) % default_cpus.size();
            }
            auto eng = std::make_unique<DynamicEngineBackend>(
                entry.engine_path, entry.engine_sha256, mod->view(), w, cpus,
                entry.max_lanes, entry.device_index);
            if (!entry.id.empty() && entry.id != eng->engine_id())
                throw std::runtime_error("engine_id mismatch: manifest=" + entry.id +
                                         " binary=" + eng->engine_id());
            const uint32_t units = entry.cost_units ? entry.cost_units : eng->default_cost_units();
            const uint32_t lanes = entry.max_lanes ? std::min(entry.max_lanes, eng->max_lanes())
                                                   : eng->max_lanes();
            if (units == 0 || units > 256 || lanes == 0 || lanes > 64)
                throw std::runtime_error("engine cost_units or max_lanes out of range");
            if (!unique_ids.insert({eng->engine_id_hash(), eng->model_sha256_prefix(), eng->backend_kind()}).second)
                throw std::runtime_error("duplicate (engine_id, model, backend_kind) in engine registry");

            rows.push_back(std::string(eng->engine_id()) + "|" + eng->sha256() + "|" + mod->sha256() +
                           "|" + std::to_string(eng->backend_kind()) + "|" + std::to_string(units) +
                           "|" + std::to_string(lanes));
            total_locked_bytes_ += mod->locked_bytes();
            items_.push_back(LoadedEngine{std::move(mod), std::move(eng), units, lanes, std::move(cpus)});
        }
        std::sort(rows.begin(), rows.end());
        std::string canonical;
        for (const auto& r : rows) { canonical += r; canonical.push_back('\n'); }
        fingerprint_ = model_detail::digest(
            reinterpret_cast<const model_detail::Byte*>(canonical.data()), canonical.size());
    }

    const std::vector<LoadedEngine>& items() const noexcept { return items_; }
    size_t count() const noexcept { return items_.size(); }
    const std::string& fingerprint_sha256() const noexcept { return fingerprint_; }
    size_t total_locked_bytes() const noexcept { return total_locked_bytes_; }
    uint32_t backend_caps_mask() const noexcept {
        uint32_t mask = 0;
        for (const auto& it : items_) mask |= WSG_BACKEND_CAP_BIT(it.engine->shm_backend());
        return mask;
    }
    uint64_t total_worker_cpu_ns() const noexcept {
        uint64_t total = 0;
        for (const auto& it : items_) total += it.engine->worker_cpu_ns();
        return total;
    }
};

} // namespace wsg

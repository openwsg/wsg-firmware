#pragma once

#include "native/wsg_accel_engine_abi.h"
#include "wsgm_model_store.hpp"

#include <algorithm>
#include <cstdint>
#include <dlfcn.h>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace wsg {

// Loads a plugin-supplied accelerator engine (.so) implementing `wsg_accel_engine_v2`.
// Verifies SHA-256 before dlopen, validates ABI version/size/callbacks, runs self_test,
// and binds the instance to a SHA-256-verified mlocked WSGM model pack.
class DynamicEngineBackend {
    void* handle_{};
    const WsgAccelEngineV2* vt_{};
    void* inst_{};
    std::string sha256_;
    std::string model_sha256_;
    uint64_t engine_hash_{};
    uint64_t model_prefix_{};

    static void validate_vtable(const WsgAccelEngineV2* vt) {
        if (!vt) throw std::runtime_error("engine entry returned null vtable");
        if (vt->abi_version != WSG_ACCEL_ENGINE_ABI_VERSION)
            throw std::runtime_error("engine ABI version mismatch");
        constexpr size_t min_v2_size = offsetof(WsgAccelEngineV2, build_calibration_request);
        if (vt->struct_size != min_v2_size && vt->struct_size != sizeof(WsgAccelEngineV2))
            throw std::runtime_error("engine struct_size mismatch");
        if (!vt->engine_id || !vt->engine_id[0])
            throw std::runtime_error("engine missing engine_id");
        if (vt->backend_kind < WSG_ENGINE_BACKEND_CPU || vt->backend_kind > WSG_ENGINE_BACKEND_ORT)
            throw std::runtime_error("engine backend_kind out of range");
        if (vt->max_lanes == 0 || vt->max_lanes > 64)
            throw std::runtime_error("engine max_lanes out of range");
        if (vt->cost_units_per_lane == 0 || vt->cost_units_per_lane > 256)
            throw std::runtime_error("engine cost_units_per_lane out of range");
        if (!vt->create || !vt->destroy || !vt->reset_lane ||
            !vt->inference_ns || !vt->worker_cpu_ns) {
            throw std::runtime_error("engine missing required lifecycle callbacks");
        }
        if (!(vt->mode_mask & (WSG_ACCEL_MODE_BIT_A | WSG_ACCEL_MODE_BIT_B)))
            throw std::runtime_error("engine advertises no compute mode");
        const bool async = (vt->capabilities & WSG_ENGINE_CAP_ASYNC_SUBMIT) != 0;
        if (async) {
            if (!vt->submit_batch || !vt->poll_completed)
                throw std::runtime_error("async engine missing submit_batch or poll_completed");
        } else {
            if ((vt->mode_mask & WSG_ACCEL_MODE_BIT_A) && !vt->run_mode_a)
                throw std::runtime_error("sync engine advertises Mode A without run_mode_a");
            if ((vt->mode_mask & WSG_ACCEL_MODE_BIT_B) && !vt->run_mode_b_batch)
                throw std::runtime_error("sync engine advertises Mode B without run_mode_b_batch");
        }
        if (vt->mode_mask & WSG_ACCEL_MODE_BIT_B) {
            if (vt->min_hop_frames == 0 || vt->max_hop_frames < vt->min_hop_frames ||
                vt->max_hop_frames > WSG_RING / 2)
                throw std::runtime_error("engine Mode B hop bounds invalid");
        }
    }

    static std::pair<void*, const WsgAccelEngineV2*> open_verified(
        const std::string& engine_path, const std::string& expected_sha256, std::string& out_sha) {
        if (engine_path.empty()) throw std::runtime_error("missing engine path");
        const std::filesystem::path p(engine_path);
        if (!std::filesystem::is_regular_file(p))
            throw std::runtime_error("engine is not a regular file: " + engine_path);
        out_sha = model_detail::digest_file(p);
        if (!expected_sha256.empty() && out_sha != expected_sha256)
            throw std::runtime_error("engine SHA-256 mismatch: expected " + expected_sha256 + " got " + out_sha);

        void* h = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            const char* err = ::dlerror();
            throw std::runtime_error(std::string("dlopen engine failed: ") + (err ? err : "unknown"));
        }
        auto sym = reinterpret_cast<WsgAccelEngineEntryFn>(::dlsym(h, WSG_ACCEL_ENGINE_SYMBOL));
        if (!sym) {
            ::dlclose(h);
            throw std::runtime_error("engine missing symbol " WSG_ACCEL_ENGINE_SYMBOL);
        }
        const WsgAccelEngineV2* vt = sym();
        try {
            validate_vtable(vt);
            if (vt->self_test) {
                char err[256]{};
                if (vt->self_test(err, sizeof(err)) != 0)
                    throw std::runtime_error(err[0] ? std::string(err) : "engine self_test failed");
            }
        } catch (...) {
            ::dlclose(h);
            throw;
        }
        return {h, vt};
    }

public:
    static std::string probe_sha256(const std::string& engine_path,
                                    const std::string& expected_sha256 = {}) {
        std::string sha;
        auto [h, vt] = open_verified(engine_path, expected_sha256, sha);
        (void)vt;
        ::dlclose(h);
        return sha;
    }

    DynamicEngineBackend(const std::string& engine_path,
                         const std::string& expected_sha256,
                         const WsgModelPackView& model,
                         int workers,
                         const std::vector<int>& cpu_list,
                         uint32_t max_lanes_override = 0,
                         uint32_t device_index = 0) {
        if (workers < 1 || workers > 8 || (!cpu_list.empty() && int(cpu_list.size()) != workers))
            throw std::invalid_argument("engine requires 1..8 workers and matching CPU list");
        auto [h, vt] = open_verified(engine_path, expected_sha256, sha256_);
        handle_ = h;
        vt_ = vt;
        engine_hash_ = wsg_fnv1a64(vt_->engine_id);
        model_sha256_ = model.sha256_hex ? model.sha256_hex : "";
        model_prefix_ = wsg_sha256_prefix_hex(model.sha256_hex);

        std::vector<int32_t> cpus(cpu_list.begin(), cpu_list.end());
        WsgAccelEngineConfig cfg{};
        cfg.abi_version = WSG_ACCEL_ENGINE_ABI_VERSION;
        const uint32_t cap = max_lanes_override ? std::min(max_lanes_override, vt_->max_lanes) : vt_->max_lanes;
        cfg.max_lanes = std::min<uint32_t>(64u, std::max<uint32_t>(1u, cap));
        cfg.workers = static_cast<uint32_t>(workers);
        cfg.cpu_list = cpus.empty() ? nullptr : cpus.data();
        cfg.cpu_count = static_cast<uint32_t>(cpus.size());
        cfg.device_index = device_index;

        char err[256]{};
        inst_ = vt_->create(&model, &cfg, err, sizeof(err));
        if (!inst_) {
            ::dlclose(handle_);
            handle_ = nullptr;
            vt_ = nullptr;
            throw std::runtime_error(err[0] ? std::string(err) : "engine create failed");
        }
    }

    DynamicEngineBackend(const DynamicEngineBackend&) = delete;
    DynamicEngineBackend& operator=(const DynamicEngineBackend&) = delete;

    ~DynamicEngineBackend() {
        if (inst_ && vt_ && vt_->destroy) vt_->destroy(inst_);
        if (handle_) ::dlclose(handle_);
    }

    bool is_async() const noexcept { return (vt_->capabilities & WSG_ENGINE_CAP_ASYNC_SUBMIT) != 0; }
    uint32_t backend_kind() const noexcept { return vt_->backend_kind; }
    uint32_t shm_backend() const noexcept {
        if (vt_->backend_kind == WSG_ENGINE_BACKEND_CPU) return WSG_CPU;
        if (vt_->backend_kind == WSG_ENGINE_BACKEND_ORT)
            return (vt_->capabilities & WSG_ENGINE_CAP_GPU_DEVICE) ? WSG_GPU : WSG_CPU;
        return WSG_GPU;
    }
    bool has_calibration_builder() const noexcept {
        return vt_->struct_size >= offsetof(WsgAccelEngineV2, build_calibration_request) +
                                   sizeof(vt_->build_calibration_request) &&
               vt_->build_calibration_request != nullptr;
    }
    int build_calibration_request(int32_t lane_id, uint32_t hop_index, uint32_t sample_rate,
                                  uint32_t hop_frames, WsgRequest* out_req) const {
        if (!has_calibration_builder()) return -1;
        return vt_->build_calibration_request(inst_, lane_id, hop_index, sample_rate, hop_frames, out_req);
    }
    uint32_t mode_mask() const noexcept { return vt_->mode_mask; }
    uint32_t max_lanes() const noexcept { return vt_->max_lanes; }
    uint32_t default_cost_units() const noexcept { return vt_->cost_units_per_lane; }
    uint32_t min_hop_frames() const noexcept { return vt_->min_hop_frames; }
    uint32_t max_hop_frames() const noexcept { return vt_->max_hop_frames; }

    void run_mode_a(const int32_t* ids, const WsgRequest* in, WsgReply* out, int32_t count) {
        if (!vt_->run_mode_a) throw std::runtime_error("engine does not support sync Mode A");
        vt_->run_mode_a(inst_, ids, in, out, count);
    }

    void run_mode_b_batch(const WsgModeBJob* jobs, int32_t count) {
        if (!vt_->run_mode_b_batch) throw std::runtime_error("engine does not support sync Mode B");
        vt_->run_mode_b_batch(inst_, jobs, count);
    }

    int submit_batch(const WsgBatchRequest* jobs, int32_t count) {
        if (!vt_->submit_batch) throw std::runtime_error("engine does not support submit_batch");
        return vt_->submit_batch(inst_, jobs, count);
    }

    int32_t poll_completed(WsgBatchCompletion* out, int32_t max_out) {
        if (!vt_->poll_completed) return 0;
        return vt_->poll_completed(inst_, out, max_out);
    }

    void reset(int id) { vt_->reset_lane(inst_, id); }
    uint64_t inference_ns() const { return vt_->inference_ns(inst_); }
    uint64_t worker_cpu_ns() const { return vt_->worker_cpu_ns(inst_); }
    const std::string& sha256() const noexcept { return sha256_; }
    const std::string& model_sha256() const noexcept { return model_sha256_; }
    uint64_t engine_id_hash() const noexcept { return engine_hash_; }
    uint64_t model_sha256_prefix() const noexcept { return model_prefix_; }
    const char* engine_id() const noexcept { return vt_->engine_id; }
};

} // namespace wsg

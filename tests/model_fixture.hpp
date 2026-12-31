#pragma once

#include "wsgm_model_store.hpp"
#include <cstring>
#include <vector>

namespace model_fixture {

inline std::vector<wsg::model_detail::Byte> image(float scale = 0.5f) {
    using namespace wsg::model_detail;
    std::vector<Byte> weights(64, 0);
    std::memcpy(weights.data(), &scale, sizeof(scale));
    const char manifest_json[] = "{\"schema\":1,\"engine\":\"openwsg.test.generic_cpu\"}";
    std::vector<Byte> manifest(manifest_json, manifest_json + sizeof(manifest_json) - 1);
    return build_pack({
        {"weights.bin", std::move(weights)},
        {"manifest.json", std::move(manifest)},
    });
}

inline std::string install(const std::filesystem::path& store,
                           const std::vector<wsg::model_detail::Byte>& data) {
    using namespace wsg::model_detail;
    auto path = store / (digest(data.data(), data.size()) + ".wsgm");
    publish(path, data);
    return path.string();
}

} // namespace model_fixture

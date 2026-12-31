#include "model_fixture.hpp"
#include <cstring>
#include <string_view>

namespace {
using namespace wsg::model_detail;
using wsg::LockedModel;

struct Store {
    char path[64] = "/tmp/openwsg-model-XXXXXX";
    Store() {
        if (!::mkdtemp(path)) throw std::runtime_error("mkdtemp");
    }
    ~Store() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void reject(std::string_view reason, auto action) {
    try {
        action();
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).starts_with(reason)) return;
        throw;
    }
    throw std::runtime_error("Expected rejection: " + std::string(reason));
}

void round_trip(const fs::path& root, const std::vector<Byte>& image) {
    Directory dir{};
    std::memcpy(&dir, image.data(), sizeof(dir));
    for (uint32_t i = 0; i < dir.count; ++i) {
        const auto& f = dir.files[i];
        std::ofstream out(root / f.name, std::ios::binary);
        if (!out.write(reinterpret_cast<const char*>(image.data() + f.offset), f.bytes))
            throw std::runtime_error("write model source");
    }
    auto pack = [&] { return wsg::pack_model(root.string(), root.string()); };
    const auto path = pack();
    const LockedModel model(path);
    if (model.sha256() != digest(image.data(), image.size()) || model.locked_bytes() != image.size())
        throw std::runtime_error("packed image differs");

    // Alter installed bytes in place, then truncate. Neither can affect the
    // resident snapshot, and a fresh loader must reject both.
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(dir.files[0].offset);
    file.put(1);
    file.close();
    if (!file) throw std::runtime_error("modify model");
    reject("WSGM SHA-256 mismatch", [&] { LockedModel loaded(path); });
    for (size_t size : {sizeof(Directory) - 1, sizeof(Directory)}) {
        fs::resize_file(path, size);
        reject("Invalid WSGM pack size", [&] { LockedModel loaded(path); });
    }

    const auto& view = model.view();
    if (view.blob_count != 2 || std::string_view(view.blobs[0].name) != "weights.bin" ||
        view.blobs[0].bytes != 64 || std::string_view(view.blobs[1].name) != "manifest.json") {
        throw std::runtime_error("wrong generic blob view or snapshot changed");
    }
    float scale = 0.f;
    std::memcpy(&scale, view.blobs[0].data, sizeof(scale));
    if (scale != 0.5f) throw std::runtime_error("corrupt blob data");
}

void invalid_directory(const fs::path& root, std::vector<Byte> base) {
    auto malformed = [&](auto change) {
        auto img = base;
        Directory dir{};
        std::memcpy(&dir, img.data(), sizeof(dir));
        change(dir, img);
        std::memcpy(img.data(), &dir, sizeof(dir));
        const auto path = model_fixture::install(root, img);
        reject("Invalid WSGM v1 directory", [&] { LockedModel loaded(path); });
        fs::remove(path);
    };
    malformed([](Directory& d, auto&) { ++d.files[1].offset; });
    malformed([](Directory& d, auto&) { d.files[0].offset = UINT32_MAX - 63; });
    malformed([](Directory& d, auto&) { d.files[0].bytes = UINT32_MAX; });
    malformed([](Directory& d, auto&) { d.files[1].offset = d.files[0].offset; });
    malformed([](Directory& d, auto&) { --d.files[1].bytes; });
    malformed([](Directory& d, auto&) { d.reserved[0] = 1; });
    malformed([](Directory& d, auto&) { d.count = 0; });
    malformed([](Directory& d, auto&) { std::memcpy(d.files[0].name, "../bad", 7); });
    malformed([](Directory&, std::vector<Byte>& img) { img.pop_back(); });
}
} // namespace

int main() try {
    Store store;
    auto image = model_fixture::image();
    round_trip(store.path, image);
    invalid_directory(store.path, image);
    std::puts("WSGM v1 generic store: pack, snapshot, size, digest and directory checks passed");
} catch (const std::exception& e) {
    std::fprintf(stderr, "model_store: %s\n", e.what());
    return 1;
}

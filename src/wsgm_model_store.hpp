#pragma once

#include "native/wsg_accel_engine_abi.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

#include <openssl/sha.h>

namespace wsg {

namespace model_detail {

namespace fs = std::filesystem;
using Byte = unsigned char;

// Generic WSGM v1 container: little-endian 256-byte directory describing 1..7
// 64-byte-aligned named blobs with `manifest.json` last. Content-addressed by
// full-image SHA-256; completely agnostic to plugin model structure.
struct Entry {
    char name[24];
    uint32_t offset, bytes;
};
struct Directory {
    char magic[4];
    uint32_t version, count, reserved[5];
    Entry files[7];
};
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(Directory) == 256 && sizeof(Entry) == 32);

inline constexpr size_t max_entries = 7;
inline constexpr size_t max_manifest = 64 * 1024;
inline constexpr size_t max_pack_bytes = 256u * 1024u * 1024u;

inline uint64_t align64(uint64_t v) noexcept { return (v + 63u) & ~uint64_t{63u}; }

inline bool valid_entry_name(std::string_view name) noexcept {
    if (name.empty() || name.size() >= sizeof(Entry::name)) return false;
    if (name == "." || name == "..") return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return false;
    }
    return true;
}

inline std::string digest(const Byte* data, size_t bytes) {
    std::array<Byte, 32> hash{};
    if (!SHA256(data, bytes, hash.data())) throw std::runtime_error("SHA-256 failed");
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (Byte b : hash) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

inline std::string digest_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open file for SHA-256: " + path.string());
    std::vector<Byte> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) throw std::runtime_error("Cannot read file for SHA-256: " + path.string());
    return digest(buf.data(), buf.size());
}

inline void read_exact(const fs::path& path, Byte* dst, size_t bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(bytes)) ||
        in.peek() != EOF || in.bad()) {
        throw std::runtime_error("Cannot read expected model bytes: " + path.string());
    }
}

// Publish only a finished file. Readers never see a partial pack even when
// two installers pack the same weights concurrently.
inline void publish(const fs::path& target, const std::vector<Byte>& data) {
    std::string temp = target.string() + ".XXXXXX";
    int fd = ::mkstemp(temp.data());
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "Create model pack");
    size_t done = 0;
    while (done < data.size()) {
        auto n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    if (::close(fd) != 0 || done != data.size() || ::rename(temp.c_str(), target.c_str()) != 0) {
        int error = errno;
        ::unlink(temp.c_str());
        throw std::system_error(error, std::generic_category(), "Publish model pack");
    }
}

inline std::vector<Byte> build_pack(const std::vector<std::pair<std::string, std::vector<Byte>>>& items) {
    if (items.empty() || items.size() > max_entries)
        throw std::runtime_error("WSGM v1 requires 1..7 entries");
    Directory dir{};
    std::memcpy(dir.magic, "WSGM", 4);
    dir.version = 1;
    dir.count = static_cast<uint32_t>(items.size());

    std::set<std::string_view> seen;
    uint64_t offset = sizeof(Directory);
    uint64_t total = sizeof(Directory);
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& [name, blob] = items[i];
        const bool is_last = (i + 1 == items.size());
        if (!valid_entry_name(name) || !seen.insert(name).second)
            throw std::runtime_error("Invalid or duplicate WSGM entry name: " + name);
        if (is_last) {
            if (name != "manifest.json" || blob.empty() || blob.size() > max_manifest)
                throw std::runtime_error("WSGM v1 last entry must be non-empty manifest.json");
        } else if (name == "manifest.json") {
            throw std::runtime_error("WSGM v1 manifest.json must be the last entry");
        }
        if (blob.size() > UINT32_MAX || offset > UINT32_MAX ||
            offset + blob.size() > max_pack_bytes) {
            throw std::runtime_error("WSGM v1 pack size overflow");
        }
        auto& e = dir.files[i];
        std::memcpy(e.name, name.data(), name.size());
        e.offset = static_cast<uint32_t>(offset);
        e.bytes = static_cast<uint32_t>(blob.size());
        total = offset + blob.size();
        if (!is_last) offset = align64(total);
    }

    std::vector<Byte> image(static_cast<size_t>(total), 0);
    std::memcpy(image.data(), &dir, sizeof(dir));
    for (size_t i = 0; i < items.size(); ++i) {
        if (!items[i].second.empty()) {
            std::memcpy(image.data() + dir.files[i].offset,
                        items[i].second.data(), items[i].second.size());
        }
    }
    return image;
}

struct Unmap {
    size_t bytes{};
    void operator()(Byte* p) const noexcept { ::munmap(p, bytes); } // also drops the lock
};

} // namespace model_detail

// Pack all regular files in `source_dir` (alphabetically, with `manifest.json` last)
// into a deterministic content-addressed `<sha256>.wsgm` file inside `store_dir`.
inline std::string pack_model(const std::string& source_dir, const std::string& store_dir) {
    using namespace model_detail;
    const fs::path source(source_dir), store(store_dir);
    if (!fs::is_directory(source))
        throw std::runtime_error("Model source directory not found: " + source_dir);

    std::vector<std::string> names;
    bool has_manifest = false;
    for (const auto& ent : fs::directory_iterator(source)) {
        if (!ent.is_regular_file()) continue;
        const std::string name = ent.path().filename().string();
        if (name.ends_with(".wsgm") || name.starts_with(".")) continue;
        if (name == "manifest.json") has_manifest = true;
        else names.push_back(name);
    }
    if (!has_manifest)
        throw std::runtime_error("Missing manifest.json in model source directory: " + source_dir);
    std::sort(names.begin(), names.end());
    names.push_back("manifest.json");
    if (names.size() > max_entries)
        throw std::runtime_error("Too many files for WSGM v1 pack (max 7)");

    std::vector<std::pair<std::string, std::vector<Byte>>> items;
    items.reserve(names.size());
    for (const auto& name : names) {
        const auto p = source / name;
        const auto sz = fs::file_size(p);
        if (name == "manifest.json" && (sz == 0 || sz > max_manifest))
            throw std::runtime_error("Invalid manifest.json size");
        if (sz > max_pack_bytes)
            throw std::runtime_error("Model blob exceeds WSGM v1 size limit: " + name);
        std::vector<Byte> buf(static_cast<size_t>(sz));
        if (sz > 0) read_exact(p, buf.data(), buf.size());
        items.emplace_back(name, std::move(buf));
    }

    auto image = build_pack(items);
    fs::create_directories(store);
    auto target = store / (digest(image.data(), image.size()) + ".wsgm");
    publish(target, image);
    return target.string();
}

class LockedModel {
    std::unique_ptr<model_detail::Byte, model_detail::Unmap> image_;
    std::string address_;
    std::vector<std::string> names_;
    std::vector<WsgModelBlob> blobs_;
    WsgModelPackView view_{};

public:
    explicit LockedModel(const std::string& path) {
        using namespace model_detail;
        const auto bytes = fs::file_size(path);
        if (bytes <= sizeof(Directory) || bytes > max_pack_bytes)
            throw std::runtime_error("Invalid WSGM pack size");

        // Private anonymous snapshot prevents post-verification TOCTOU mutations.
        void* p = ::mmap(nullptr, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE,
                         MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap WSGM");
        image_.get_deleter().bytes = static_cast<size_t>(bytes);
        image_.reset(static_cast<Byte*>(p));
        read_exact(path, image_.get(), static_cast<size_t>(bytes));
        address_ = digest(image_.get(), static_cast<size_t>(bytes));
        if (fs::path(path).filename() != address_ + ".wsgm")
            throw std::runtime_error("WSGM SHA-256 mismatch: " + path);

        Directory dir{};
        std::memcpy(&dir, image_.get(), sizeof(dir));
        if (std::memcmp(dir.magic, "WSGM", 4) != 0 || dir.version != 1 ||
            dir.count < 1 || dir.count > max_entries) {
            throw std::runtime_error("Invalid WSGM v1 directory header");
        }
        for (uint32_t r : dir.reserved) {
            if (r != 0) throw std::runtime_error("Invalid WSGM v1 directory reserved fields");
        }
        for (size_t i = dir.count; i < max_entries; ++i) {
            const Entry zero{};
            if (std::memcmp(&dir.files[i], &zero, sizeof(Entry)) != 0)
                throw std::runtime_error("Invalid WSGM v1 unused directory slot");
        }

        std::set<std::string> seen;
        names_.reserve(dir.count);
        blobs_.reserve(dir.count);
        uint64_t expected_offset = sizeof(Directory);
        uint64_t end_offset = sizeof(Directory);
        for (size_t i = 0; i < dir.count; ++i) {
            const Entry& e = dir.files[i];
            const size_t nlen = ::strnlen(e.name, sizeof(e.name));
            if (nlen == 0 || nlen == sizeof(e.name))
                throw std::runtime_error("Invalid WSGM v1 directory entry name");
            for (size_t j = nlen; j < sizeof(e.name); ++j) {
                if (e.name[j] != '\0')
                    throw std::runtime_error("Invalid WSGM v1 directory name padding");
            }
            std::string name(e.name, nlen);
            const bool is_last = (i + 1 == dir.count);
            if (!valid_entry_name(name) || !seen.insert(name).second)
                throw std::runtime_error("Invalid WSGM v1 directory entry name");
            if (is_last) {
                if (name != "manifest.json" || e.bytes == 0 || e.bytes > max_manifest)
                    throw std::runtime_error("Invalid WSGM v1 directory manifest entry");
            } else if (name == "manifest.json") {
                throw std::runtime_error("Invalid WSGM v1 directory manifest placement");
            }
            if (e.offset != expected_offset)
                throw std::runtime_error("Invalid WSGM v1 directory offset alignment");
            const uint64_t next_end = uint64_t{e.offset} + uint64_t{e.bytes};
            if (next_end > bytes)
                throw std::runtime_error("Invalid WSGM v1 directory bounds");
            end_offset = next_end;
            if (!is_last) {
                expected_offset = align64(next_end);
                for (uint64_t z = next_end; z < expected_offset && z < bytes; ++z) {
                    if (image_.get()[z] != 0)
                        throw std::runtime_error("Invalid WSGM v1 directory padding");
                }
            }
            names_.push_back(std::move(name));
        }
        if (end_offset != bytes)
            throw std::runtime_error("Invalid WSGM v1 directory trailing bytes");

        if (::mprotect(p, static_cast<size_t>(bytes), PROT_READ) != 0)
            throw std::system_error(errno, std::generic_category(), "mprotect WSGM");
        if (::mlock(p, static_cast<size_t>(bytes)) != 0)
            throw std::system_error(errno, std::generic_category(), "mlock WSGM (RLIMIT_MEMLOCK)");

        for (size_t i = 0; i < dir.count; ++i) {
            blobs_.push_back(WsgModelBlob{
                names_[i].c_str(),
                image_.get() + dir.files[i].offset,
                dir.files[i].bytes,
            });
        }
        view_ = WsgModelPackView{
            address_.c_str(),
            blobs_.data(),
            blobs_.size(),
            static_cast<size_t>(bytes),
        };
    }

    const WsgModelPackView& view() const noexcept { return view_; }
    const std::string& sha256() const noexcept { return address_; }
    size_t locked_bytes() const noexcept { return image_.get_deleter().bytes; }
};

} // namespace wsg

#pragma once

#include <array>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>

namespace wsg {
namespace quota_detail {

using File = std::unique_ptr<FILE, int (*)(FILE*)>;
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using Signature = std::array<unsigned char, 64>;
inline constexpr std::string_view prefix = "{\"payload\":";
inline constexpr std::string_view separator = ",\"signature\":\"";
inline constexpr std::string_view suffix = "\"}";
inline constexpr std::string_view digits = "0123456789abcdef";

inline File create_key_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("Cannot create new key: " + path);
    File f(::fdopen(fd, "w"), std::fclose);
    if (!f) {
        ::close(fd);
        throw std::runtime_error("Cannot write key: " + path);
    }
    return f;
}

inline Key read_key(const std::string& path, bool signing) {
    File file(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!file) throw std::runtime_error("Cannot open board key: " + path);
    auto load = signing ? PEM_read_PrivateKey : PEM_read_PUBKEY;
    auto no_prompt = [](char*, int, int, void*) { return 0; };
    Key key(load(file.get(), nullptr, no_prompt, nullptr), EVP_PKEY_free);
    if (!key || EVP_PKEY_is_a(key.get(), "ED25519") != 1)
        throw std::runtime_error("Expected an Ed25519 board key: " + path);
    return key;
}

} // namespace quota_detail

inline void generate_board_key(const std::string& private_path, const std::string& public_path) {
    using namespace quota_detail;
    Key key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), EVP_PKEY_free);
    if (!key) throw std::runtime_error("Ed25519 key generation failed");
    auto priv = create_key_file(private_path);
    auto pub = create_key_file(public_path);
    if (PEM_write_PrivateKey(priv.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1 ||
        PEM_write_PUBKEY(pub.get(), key.get()) != 1 ||
        std::fclose(priv.release()) != 0 || std::fclose(pub.release()) != 0)
        throw std::runtime_error("Cannot write Ed25519 board key pair");
}

// Sign the exact JSON object bytes. No dependence on another parser's key order
// or floating-point formatting. The trusted key is external to the document.
inline std::string sign_quota(const std::string& payload_json, const std::string& private_path) {
    using namespace quota_detail;
    if (!payload_json.starts_with('{') || !payload_json.ends_with('}'))
        throw std::runtime_error("Board quota payload must be a JSON object");
    auto key = read_key(private_path, true);
    Context ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    Signature sig{};
    size_t len = sig.size();
    auto data = reinterpret_cast<const unsigned char*>(payload_json.data());
    if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
        EVP_DigestSign(ctx.get(), sig.data(), &len, data, payload_json.size()) != 1 ||
        len != sig.size())
        throw std::runtime_error("Board quota signing failed");
    std::string doc(prefix);
    doc.append(payload_json).append(separator);
    for (unsigned char b : sig) {
        doc += digits[b >> 4];
        doc += digits[b & 15];
    }
    return doc.append(suffix).append("\n");
}

inline std::string verify_quota(const std::string& signed_json, const std::string& public_path) {
    using namespace quota_detail;
    Signature sig{};
    std::string_view doc(signed_json);
    if (doc.ends_with('\n')) doc.remove_suffix(1);
    const size_t tail = separator.size() + 2 * sig.size() + suffix.size();
    if (doc.size() < prefix.size() + 2 + tail || !doc.starts_with(prefix) ||
        !doc.ends_with(suffix) || !doc.substr(doc.size() - tail).starts_with(separator))
        throw std::runtime_error("Invalid board quota envelope");
    auto payload = doc.substr(prefix.size(), doc.size() - prefix.size() - tail);
    if (!payload.starts_with('{') || !payload.ends_with('}'))
        throw std::runtime_error("Invalid board quota payload");
    auto hex = doc.substr(doc.size() - tail + separator.size(), 2 * sig.size());
    for (size_t i = 0; i < sig.size(); ++i) {
        auto hi = digits.find(hex[2*i]), lo = digits.find(hex[2*i + 1]);
        if (hi == digits.npos || lo == digits.npos)
            throw std::runtime_error("Invalid board quota signature encoding");
        sig[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    auto key = read_key(public_path, false);
    Context ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    auto data = reinterpret_cast<const unsigned char*>(payload.data());
    if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
        EVP_DigestVerify(ctx.get(), sig.data(), sig.size(), data, payload.size()) != 1)
        throw std::runtime_error("Board quota signature verification failed");
    return std::string(payload);
}

} // namespace wsg

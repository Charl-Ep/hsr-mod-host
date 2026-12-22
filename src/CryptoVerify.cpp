#include "CryptoVerify.hpp"
#include <monocypher-ed25519.h>
#include <Windows.h>
#include <bcrypt.h>
#include <cctype>
#include <cstring>
#include <fstream>

namespace hksr::modhost {
namespace {

int HexNibble(char c) noexcept {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

} // namespace

std::string BytesToHex(const std::uint8_t* data, std::size_t size) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2u);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xFu]);
        out.push_back(kHex[data[i] & 0xFu]);
    }
    return out;
}

bool HexToBytes(std::string_view hex, std::uint8_t* out, std::size_t expected_bytes) noexcept {
    while (!hex.empty() && std::isspace(static_cast<unsigned char>(hex.front())))
        hex.remove_prefix(1);
    while (!hex.empty() && std::isspace(static_cast<unsigned char>(hex.back())))
        hex.remove_suffix(1);
    if (hex.size() != expected_bytes * 2u)
        return false;
    for (std::size_t i = 0; i < expected_bytes; ++i) {
        const int hi = HexNibble(hex[i * 2u]);
        const int lo = HexNibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool ComputeSha256(const std::uint8_t* data, std::size_t size, Sha256Digest& out) noexcept {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return false;

    bool ok = false;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        bool fed = true;
        std::size_t offset = 0;
        while (offset < size) {
            const ULONG chunk = static_cast<ULONG>(
                (size - offset) > 0x40000000ull ? 0x40000000ull : (size - offset));
            if (BCryptHashData(hash, const_cast<PUCHAR>(data + offset), chunk, 0) < 0) {
                fed = false;
                break;
            }
            offset += chunk;
        }
        if (fed && BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0) >= 0)
            ok = true;
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool ComputeFileSha256(const std::filesystem::path& path, Sha256Digest& out, std::string* error) noexcept {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        if (error)
            *error = "cannot open file for SHA-256";
        return false;
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        if (error)
            *error = "BCryptOpenAlgorithmProvider(SHA256) failed";
        return false;
    }

    bool ok = false;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        std::vector<std::uint8_t> buf(65536u);
        bool fed = true;
        while (f) {
            f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
            const auto got = f.gcount();
            if (got > 0) {
                if (BCryptHashData(hash, buf.data(), static_cast<ULONG>(got), 0) < 0) {
                    fed = false;
                    break;
                }
            }
        }
        if (fed && !f.bad() && BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0) >= 0)
            ok = true;
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok && error && error->empty())
        *error = "SHA-256 computation failed";
    return ok;
}

void Ed25519KeypairFromSeed(const Ed25519Seed& seed, Ed25519SecretKey& out_secret, Ed25519PublicKey& out_public) noexcept {
    Ed25519Seed copy = seed;
    crypto_ed25519_key_pair(out_secret.data(), out_public.data(), copy.data());
}

bool GenerateRandomSeed(Ed25519Seed& out_seed) noexcept {
    return BCryptGenRandom(nullptr, out_seed.data(), static_cast<ULONG>(out_seed.size()),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

void Ed25519Sign(const Ed25519SecretKey& secret, const std::uint8_t* msg, std::size_t msg_size,
                 Ed25519Signature& out_sig) noexcept {
    crypto_ed25519_sign(out_sig.data(), secret.data(), msg, msg_size);
}

bool Ed25519Verify(const Ed25519PublicKey& pub, const std::uint8_t* msg, std::size_t msg_size,
                   const Ed25519Signature& sig) noexcept {
    return crypto_ed25519_check(sig.data(), pub.data(), msg, msg_size) == 0;
}

bool ParseEd25519Signature(std::string_view raw_or_hex, Ed25519Signature& out_sig) noexcept {
    if (raw_or_hex.size() == 64u) {
        std::memcpy(out_sig.data(), raw_or_hex.data(), 64u);
        return true;
    }
    return HexToBytes(raw_or_hex, out_sig.data(), out_sig.size());
}

} // namespace hksr::modhost

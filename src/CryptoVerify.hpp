#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace hksr::modhost {

using Sha256Digest = std::array<std::uint8_t, 32>;
using Ed25519PublicKey = std::array<std::uint8_t, 32>;
using Ed25519Seed = std::array<std::uint8_t, 32>;
using Ed25519SecretKey = std::array<std::uint8_t, 64>;
using Ed25519Signature = std::array<std::uint8_t, 64>;

std::string BytesToHex(const std::uint8_t* data, std::size_t size);
bool HexToBytes(std::string_view hex, std::uint8_t* out, std::size_t expected_bytes) noexcept;

// Windows CNG BCrypt hardware-accelerated SHA-256.
bool ComputeSha256(const std::uint8_t* data, std::size_t size, Sha256Digest& out) noexcept;
bool ComputeFileSha256(const std::filesystem::path& path, Sha256Digest& out, std::string* error = nullptr) noexcept;

// RFC 8032 Ed25519 via audited Monocypher.
void Ed25519KeypairFromSeed(const Ed25519Seed& seed, Ed25519SecretKey& out_secret, Ed25519PublicKey& out_public) noexcept;
bool GenerateRandomSeed(Ed25519Seed& out_seed) noexcept;
void Ed25519Sign(const Ed25519SecretKey& secret, const std::uint8_t* msg, std::size_t msg_size,
                 Ed25519Signature& out_sig) noexcept;
bool Ed25519Verify(const Ed25519PublicKey& pub, const std::uint8_t* msg, std::size_t msg_size,
                   const Ed25519Signature& sig) noexcept;

// Accepts either 64 raw bytes or 128-character hex string (with optional trailing whitespace).
bool ParseEd25519Signature(std::string_view raw_or_hex, Ed25519Signature& out_sig) noexcept;

} // namespace hksr::modhost

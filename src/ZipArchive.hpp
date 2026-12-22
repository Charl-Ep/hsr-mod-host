#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hksr::modhost {

// Safely extracts a standard ZIP archive (Stored or Deflate, ZIP32/ZIP64) into dest_dir.
// Rejects Zip-Slip path traversal ("..", absolute/drive paths, NUL bytes) and verifies CRC32.
bool ExtractZipArchive(const std::filesystem::path& zip_path,
                       const std::filesystem::path& dest_dir,
                       std::string& out_error) noexcept;

// Helper for tests and tooling: creates an uncompressed (Stored) ZIP archive from in-memory files.
struct ZipInputEntry {
    std::string relative_path;
    std::vector<std::uint8_t> bytes;
};
bool WriteStoredZipArchive(const std::filesystem::path& zip_path,
                           const std::vector<ZipInputEntry>& entries,
                           std::string& out_error) noexcept;

} // namespace hksr::modhost

#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hksr::modhost {

struct ParsedVersion {
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
    std::uint32_t patch = 0;
    std::string prerelease; // empty means stable release (> any prerelease of same major.minor.patch)
};

std::optional<ParsedVersion> ParseVersion(std::string_view text) noexcept;

// Returns <0 if a<b, 0 if equal, >0 if a>b. Stable > prerelease for same numeric triplet.
int CompareVersion(const ParsedVersion& a, const ParsedVersion& b) noexcept;
std::optional<int> CompareVersionStrings(std::string_view a, std::string_view b) noexcept;

// Evaluates simple minimum/exact version expressions:
//   ">=1.0.0", ">1.0.0", "==1.0.0", "1.0.0" (treated as >=1.0.0), "" (always satisfied).
bool SatisfiesVersionRequirement(std::string_view actual, std::string_view requirement) noexcept;

// Compares game version major.minor (e.g. "4.7.0" vs "4.7.0" -> true; "4.7.0" vs "4.8.0" -> false).
// Returns true if either string is empty (unknown version never false-rejects).
bool GameMajorMinorCompatible(std::string_view installed_game_version, std::string_view expected_game_version) noexcept;

} // namespace hksr::modhost

#include "VersionCompare.hpp"
#include <algorithm>
#include <cctype>

namespace hksr::modhost {
namespace {

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.remove_suffix(1);
    return s;
}

bool ParseU32Part(std::string_view part, std::uint32_t& out) noexcept {
    if (part.empty())
        return false;
    std::uint64_t val = 0;
    for (char c : part) {
        if (c < '0' || c > '9')
            return false;
        val = val * 10u + static_cast<std::uint64_t>(c - '0');
        if (val > 0xFFFFFFFFull)
            return false;
    }
    out = static_cast<std::uint32_t>(val);
    return true;
}

} // namespace

std::optional<ParsedVersion> ParseVersion(std::string_view text) noexcept {
    text = Trim(text);
    if (text.empty())
        return std::nullopt;
    if (text.front() == 'v' || text.front() == 'V')
        text.remove_prefix(1);

    // Strip build metadata (+...)
    if (const auto plus = text.find('+'); plus != std::string_view::npos)
        text = text.substr(0, plus);

    std::string_view core = text;
    std::string_view pre;
    if (const auto dash = text.find('-'); dash != std::string_view::npos) {
        core = text.substr(0, dash);
        pre = text.substr(dash + 1);
    }

    ParsedVersion v{};
    const auto d1 = core.find('.');
    if (d1 == std::string_view::npos) {
        if (!ParseU32Part(core, v.major))
            return std::nullopt;
    } else {
        if (!ParseU32Part(core.substr(0, d1), v.major))
            return std::nullopt;
        const auto rest = core.substr(d1 + 1);
        const auto d2 = rest.find('.');
        if (d2 == std::string_view::npos) {
            if (!ParseU32Part(rest, v.minor))
                return std::nullopt;
        } else {
            if (!ParseU32Part(rest.substr(0, d2), v.minor))
                return std::nullopt;
            if (!ParseU32Part(rest.substr(d2 + 1), v.patch))
                return std::nullopt;
        }
    }
    v.prerelease.assign(pre.data(), pre.size());
    return v;
}

int CompareVersion(const ParsedVersion& a, const ParsedVersion& b) noexcept {
    if (a.major != b.major)
        return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor)
        return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch)
        return a.patch < b.patch ? -1 : 1;
    if (a.prerelease.empty() != b.prerelease.empty())
        return a.prerelease.empty() ? 1 : -1;
    if (a.prerelease != b.prerelease)
        return a.prerelease < b.prerelease ? -1 : 1;
    return 0;
}

std::optional<int> CompareVersionStrings(std::string_view a, std::string_view b) noexcept {
    const auto pa = ParseVersion(a);
    const auto pb = ParseVersion(b);
    if (!pa || !pb)
        return std::nullopt;
    return CompareVersion(*pa, *pb);
}

bool SatisfiesVersionRequirement(std::string_view actual, std::string_view requirement) noexcept {
    requirement = Trim(requirement);
    if (requirement.empty())
        return true;

    enum class Op { Ge, Gt, Eq } op = Op::Ge;
    if (requirement.size() >= 2 && requirement.substr(0, 2) == ">=") {
        op = Op::Ge;
        requirement.remove_prefix(2);
    } else if (requirement.size() >= 2 && requirement.substr(0, 2) == "==") {
        op = Op::Eq;
        requirement.remove_prefix(2);
    } else if (requirement.size() >= 1 && requirement.front() == '>') {
        op = Op::Gt;
        requirement.remove_prefix(1);
    } else if (requirement.size() >= 1 && requirement.front() == '=') {
        op = Op::Eq;
        requirement.remove_prefix(1);
    }

    const auto pa = ParseVersion(actual);
    const auto pr = ParseVersion(requirement);
    if (!pa || !pr)
        return false;

    // For prerelease dev builds of the same triplet (e.g. 4.7.2-dev satisfying >=4.7.2),
    // compare numeric core first when requirement has no prerelease tag.
    int cmp = 0;
    if (pr->prerelease.empty() && !pa->prerelease.empty() &&
        pa->major == pr->major && pa->minor == pr->minor && pa->patch == pr->patch) {
        cmp = 0;
    } else {
        cmp = CompareVersion(*pa, *pr);
    }

    switch (op) {
    case Op::Ge:
        return cmp >= 0;
    case Op::Gt:
        return cmp > 0;
    case Op::Eq:
        return cmp == 0;
    }
    return false;
}

bool GameMajorMinorCompatible(std::string_view installed_game_version, std::string_view expected_game_version) noexcept {
    installed_game_version = Trim(installed_game_version);
    expected_game_version = Trim(expected_game_version);
    if (installed_game_version.empty() || expected_game_version.empty())
        return true;
    const auto pi = ParseVersion(installed_game_version);
    const auto pe = ParseVersion(expected_game_version);
    if (!pi || !pe)
        return true;
    return pi->major == pe->major && pi->minor == pe->minor;
}

} // namespace hksr::modhost

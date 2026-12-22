#include "ModDiscovery.hpp"
#include "VersionCompare.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>

namespace hksr::modhost {
namespace {

bool StartsWithDisabled(const std::wstring& name) noexcept {
    if (name.size() < 8)
        return false;
    static constexpr wchar_t kPrefix[] = L"disabled";
    for (std::size_t i = 0; i < 8; ++i) {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != kPrefix[i])
            return false;
    }
    return true;
}

bool IsSafeRelativeEntryDll(const std::string& entry) noexcept {
    if (entry.empty())
        return false;
    if (entry.find("..") != std::string::npos)
        return false;
    if (entry.find(':') != std::string::npos)
        return false;
    if (entry.front() == '/' || entry.front() == '\\')
        return false;
    return true;
}

std::string TrimLine(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || std::isspace(static_cast<unsigned char>(s.back()))))
        s.pop_back();
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        ++start;
    return s.substr(start);
}

void ParseUpdateSourceObject(const nlohmann::json& parent, ModUpdateSource& out) {
    out = {};
    if (!parent.contains("update") || !parent["update"].is_object())
        return;
    const auto& u = parent["update"];
    if (u.contains("manifest_urls") && u["manifest_urls"].is_array()) {
        for (const auto& item : u["manifest_urls"]) {
            if (item.is_string()) {
                std::string s = TrimLine(item.get<std::string>());
                if (!s.empty())
                    out.manifest_urls.push_back(std::move(s));
            }
        }
    }
    if (u.contains("manifest_url") && u["manifest_url"].is_string()) {
        std::string s = TrimLine(u["manifest_url"].get<std::string>());
        if (!s.empty() && std::find(out.manifest_urls.begin(), out.manifest_urls.end(), s) == out.manifest_urls.end())
            out.manifest_urls.push_back(std::move(s));
    }
    if (u.contains("public_key_hex") && u["public_key_hex"].is_string())
        out.public_key_hex = TrimLine(u["public_key_hex"].get<std::string>());
    out.has_update_config = !out.manifest_urls.empty();
}

} // namespace

ApiDescriptor ReadApiDescriptor(const std::filesystem::path& host_dir) noexcept {
    ApiDescriptor out{};
    std::error_code ec;
    out.dll_path = host_dir / L"Hksr.Api.dll";
    out.present = std::filesystem::is_regular_file(out.dll_path, ec) && !ec;

    for (const wchar_t* name : {L"api-manifest.json", L"sdk-package.json"}) {
        const auto p = host_dir / name;
        if (!std::filesystem::is_regular_file(p, ec) || ec)
            continue;
        try {
            std::ifstream f(p, std::ios::binary);
            if (!f)
                continue;
            const auto j = nlohmann::json::parse(f);
            if (j.contains("version") && j["version"].is_string())
                out.version = j["version"].get<std::string>();
            if (j.contains("display_version") && j["display_version"].is_string())
                out.display_version = j["display_version"].get<std::string>();
            if (j.contains("game_version") && j["game_version"].is_string())
                out.game_version = j["game_version"].get<std::string>();
            ParseUpdateSourceObject(j, out.update);
            if (!out.version.empty())
                break;
        } catch (...) {
        }
    }
    if (out.display_version.empty())
        out.display_version = out.version;
    return out;
}

std::string ReadInstalledGameVersion(const std::filesystem::path& game_dir) noexcept {
    std::error_code ec;
    const auto cfg = game_dir / L"config.ini";
    if (!std::filesystem::is_regular_file(cfg, ec) || ec)
        return {};
    try {
        std::ifstream f(cfg);
        std::string line;
        while (std::getline(f, line)) {
            line = TrimLine(std::move(line));
            if (line.rfind("game_version=", 0) == 0)
                return TrimLine(line.substr(13));
        }
    } catch (...) {
    }
    return {};
}

bool ParseModDescriptorFile(const std::filesystem::path& manifest_path, ModDescriptor& out, std::string& error) noexcept {
    out = {};
    error.clear();
    try {
        std::ifstream f(manifest_path, std::ios::binary);
        if (!f) {
            error = "cannot open manifest file";
            return false;
        }
        const auto j = nlohmann::json::parse(f);
        if (!j.is_object()) {
            error = "manifest root must be a JSON object";
            return false;
        }
        out.schema = j.value("schema", 1);
        if (out.schema != 1) {
            error = "unsupported hksr-mod.json schema: " + std::to_string(out.schema);
            return false;
        }
        if (!j.contains("id") || !j["id"].is_string() || j["id"].get<std::string>().empty()) {
            error = "missing non-empty 'id'";
            return false;
        }
        out.id = j["id"].get<std::string>();
        out.name = j.value("name", out.id);
        out.version = j.value("version", std::string("0.0.0"));
        if (!j.contains("entry_dll") || !j["entry_dll"].is_string()) {
            error = "missing 'entry_dll'";
            return false;
        }
        out.entry_dll = j["entry_dll"].get<std::string>();
        if (!IsSafeRelativeEntryDll(out.entry_dll)) {
            error = "unsafe 'entry_dll' path: " + out.entry_dll;
            return false;
        }
        out.load_order = j.value("load_order", 100);
        if (j.contains("requires") && j["requires"].is_object()) {
            const auto& req = j["requires"];
            if (req.contains("modhost") && req["modhost"].is_string())
                out.req_modhost = req["modhost"].get<std::string>();
            if (req.contains("hksr_api") && req["hksr_api"].is_string())
                out.req_hksr_api = req["hksr_api"].get<std::string>();
        }
        if (j.contains("preserve_paths") && j["preserve_paths"].is_array()) {
            for (const auto& item : j["preserve_paths"]) {
                if (item.is_string()) {
                    std::string p = item.get<std::string>();
                    if (!p.empty() && p.find("..") == std::string::npos)
                        out.preserve_paths.push_back(std::move(p));
                }
            }
        }
        ParseUpdateSourceObject(j, out.update);
        out.manifest_path = manifest_path;
        out.mod_dir = manifest_path.parent_path();
        return true;
    } catch (const std::exception& e) {
        error = std::string("JSON parse error: ") + e.what();
        return false;
    } catch (...) {
        error = "unknown manifest parse error";
        return false;
    }
}

DiscoveryResult DiscoverMods(const std::vector<std::filesystem::path>& scan_roots) noexcept {
    DiscoveryResult res{};
    std::map<std::string, ModDescriptor> by_id;
    std::vector<std::filesystem::path> visited_dirs;

    for (const auto& root : scan_roots) {
        std::error_code ec;
        if (root.empty() || !std::filesystem::is_directory(root, ec) || ec)
            continue;

        const auto canon_root = std::filesystem::weakly_canonical(root, ec);
        if (ec)
            continue;

        for (const auto& entry : std::filesystem::directory_iterator(canon_root, ec)) {
            if (ec)
                break;
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec) || entry_ec)
                continue;
            const auto folder_name = entry.path().filename().wstring();
            if (StartsWithDisabled(folder_name))
                continue;

            const auto canon_mod_dir = std::filesystem::weakly_canonical(entry.path(), entry_ec);
            if (entry_ec)
                continue;
            if (std::find(visited_dirs.begin(), visited_dirs.end(), canon_mod_dir) != visited_dirs.end())
                continue;
            visited_dirs.push_back(canon_mod_dir);

            const auto manifest = canon_mod_dir / L"hksr-mod.json";
            if (!std::filesystem::is_regular_file(manifest, entry_ec) || entry_ec)
                continue;

            ModDescriptor mod{};
            std::string err;
            if (!ParseModDescriptorFile(manifest, mod, err)) {
                res.warnings.push_back("Skipped invalid " + manifest.u8string() + ": " + err);
                continue;
            }

            const auto it = by_id.find(mod.id);
            if (it != by_id.end()) {
                const auto cmp = CompareVersionStrings(mod.version, it->second.version);
                if (cmp && *cmp > 0) {
                    res.warnings.push_back("Duplicate mod id '" + mod.id + "': keeping newer " + mod.version + " (" +
                                           mod.mod_dir.u8string() + ") over " + it->second.version);
                    it->second = std::move(mod);
                } else {
                    res.warnings.push_back("Duplicate mod id '" + mod.id + "': keeping " + it->second.version + " (" +
                                           it->second.mod_dir.u8string() + "), skipping " + mod.version);
                }
            } else {
                by_id.emplace(mod.id, std::move(mod));
            }
        }
    }

    res.mods.reserve(by_id.size());
    for (auto& kv : by_id)
        res.mods.push_back(std::move(kv.second));

    std::sort(res.mods.begin(), res.mods.end(), [](const ModDescriptor& a, const ModDescriptor& b) {
        if (a.load_order != b.load_order)
            return a.load_order < b.load_order;
        return a.id < b.id;
    });
    return res;
}

} // namespace hksr::modhost

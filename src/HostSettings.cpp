#include "HostSettings.hpp"
#include <nlohmann/json.hpp>
#include <Windows.h>
#include <fstream>

namespace hksr::modhost {

HostSettings DefaultHostSettings() {
    HostSettings s{};
    // Official dual-source defaults for Hksr.ModHost (GitHub primary + SourceForge hksr-mods mirror).
    // Each mod declares its own `update` block in its hksr-mod.json (and Hksr.Api in api-manifest.json).
    s.manifest_urls = {
        "https://github.com/Charl-Ep/hsr-mod-host/releases/latest/download/manifest.json",
        "https://sourceforge.net/projects/hksr-mods/files/hksr-modhost/latest/manifest.json/download"
    };
    return s;
}

HostSettings LoadHostSettings(const std::filesystem::path& path, std::string* out_error) noexcept {
    HostSettings s = DefaultHostSettings();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec)
        return s;
    try {
        std::ifstream f(path, std::ios::binary);
        if (!f)
            return s;
        const auto j = nlohmann::json::parse(f);
        if (!j.is_object())
            return s;
        s.schema = j.value("schema", 1);
        s.auto_check_updates = j.value("auto_check_updates", true);
        s.show_login_badge = j.value("show_login_badge", true);
        s.channel = j.value("channel", std::string("stable"));
        if (j.contains("manifest_urls") && j["manifest_urls"].is_array()) {
            s.manifest_urls.clear();
            for (const auto& item : j["manifest_urls"]) {
                if (item.is_string() && !item.get<std::string>().empty())
                    s.manifest_urls.push_back(item.get<std::string>());
            }
        }
        if (j.contains("public_key_hex") && j["public_key_hex"].is_string())
            s.public_key_hex = j["public_key_hex"].get<std::string>();
        if (j.contains("disabled_mods") && j["disabled_mods"].is_array()) {
            s.disabled_mods.clear();
            for (const auto& item : j["disabled_mods"]) {
                if (item.is_string() && !item.get<std::string>().empty())
                    s.disabled_mods.insert(item.get<std::string>());
            }
        }
        if (j.contains("extra_scan_dirs") && j["extra_scan_dirs"].is_array()) {
            s.extra_scan_dirs.clear();
            for (const auto& item : j["extra_scan_dirs"]) {
                if (item.is_string() && !item.get<std::string>().empty())
                    s.extra_scan_dirs.push_back(item.get<std::string>());
            }
        }
    } catch (const std::exception& e) {
        if (out_error)
            *out_error = e.what();
    } catch (...) {
        if (out_error)
            *out_error = "unknown error reading host-settings.json";
    }
    return s;
}

bool SaveHostSettings(const std::filesystem::path& path, const HostSettings& s, std::string* out_error) noexcept {
    try {
        nlohmann::json j = nlohmann::json::object();
        j["schema"] = 1;
        j["auto_check_updates"] = s.auto_check_updates;
        j["show_login_badge"] = s.show_login_badge;
        j["channel"] = s.channel;
        j["manifest_urls"] = s.manifest_urls;
        if (!s.public_key_hex.empty())
            j["public_key_hex"] = s.public_key_hex;
        j["disabled_mods"] = std::vector<std::string>(s.disabled_mods.begin(), s.disabled_mods.end());
        j["extra_scan_dirs"] = s.extra_scan_dirs;

        const auto tmp = path.wstring() + L".tmp";
        {
            std::ofstream f(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
            if (!f) {
                if (out_error)
                    *out_error = "cannot open temp settings file for write";
                return false;
            }
            const std::string body = j.dump(2) + "\n";
            f.write(body.data(), static_cast<std::streamsize>(body.size()));
            f.flush();
            if (!f.good()) {
                if (out_error)
                    *out_error = "failed writing temp settings file";
                return false;
            }
        }
        if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmp.c_str());
            if (out_error)
                *out_error = "MoveFileExW failed saving host-settings.json";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        if (out_error)
            *out_error = e.what();
        return false;
    } catch (...) {
        if (out_error)
            *out_error = "unknown error saving host-settings.json";
        return false;
    }
}

} // namespace hksr::modhost

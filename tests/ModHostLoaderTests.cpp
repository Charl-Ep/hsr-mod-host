#include "PluginLoader.hpp"
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace hksr::modhost {

struct PluginLoaderTestAccess {
    static void OpenLog(PluginLoader& loader) { loader.OpenLog(); }
    static void LogSummary(PluginLoader& loader) { loader.LogStartupSummary(); }
    static void Discover(PluginLoader& loader) { loader.DiscoverAll(); }
    static void SetSettings(PluginLoader& loader, HostSettings s) {
        std::lock_guard<std::mutex> lock(loader.state_mutex_);
        loader.settings_ = std::move(s);
    }
};

} // namespace hksr::modhost

namespace {

using namespace hksr::modhost;

void Check(bool ok, const char* msg) {
    if (!ok)
        throw std::runtime_error(std::string("ModHostLoaderTest FAILED: ") + msg);
}

std::filesystem::path MakeTempDir(const wchar_t* tag) {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    auto dir = std::filesystem::path(tmp) / (std::wstring(L"hksr_modhost_loader_test_") + tag + L"_" +
                                             std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteFileText(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(s.data(), static_cast<std::streamsize>(s.size()));
    Check(f.good(), "WriteFileText failed");
}

void TestEmptyPubKeyCheckDoesNotDeadlockAndToggleRestartFlag() {
    const auto root = MakeTempDir(L"deadlock_and_toggle");
    const auto host_dir = root / L"HksrModHost";
    const auto game_dir = root / L"Game";
    std::filesystem::create_directories(host_dir);
    std::filesystem::create_directories(game_dir);

    WriteFileText(root / L"ModA" / L"hksr-mod.json",
                  R"({"schema":1,"id":"mod-a","name":"Mod A","version":"1.0.0","entry_dll":"ModA.dll"})");

    PluginLoader loader(host_dir, game_dir);
    HostSettings hs = DefaultHostSettings();
    Check(hs.manifest_urls.size() == 2 &&
              hs.manifest_urls[0].find("github.com/Charl-Ep/hsr-mod-host") != std::string::npos &&
              hs.manifest_urls[1].find("sourceforge.net/projects/hksr-mods/files/hksr-modhost") != std::string::npos,
          "DefaultHostSettings includes GitHub + SourceForge hksr-mods URLs");
    hs.manifest_urls.clear();
    hs.public_key_hex.clear();
    PluginLoaderTestAccess::SetSettings(loader, hs);
    PluginLoaderTestAccess::Discover(loader);

    // 1. Regression test for [P1-07]: must NOT self-deadlock on state_mutex_!
    loader.CheckUpdatesAsync();
    HostUiSnapshot snap = loader.BuildUiSnapshot();
    Check(!snap.update_checking, "update_checking must be reset to false");
    Check(snap.update_status.find("skipped") != std::string::npos,
          "update_status must report skipped when public key is empty");

    // 2. Regression test for [P2-06]: enabled-at-startup mod not yet loaded must NOT show pending_restart!
    Check(snap.plugins.size() == 1 && snap.plugins[0].id == "mod-a", "discovered mod-a");
    Check(snap.plugins[0].enabled && !snap.plugins[0].loaded && !snap.plugins[0].pending_restart,
          "unloaded enabled-at-startup mod must NOT falsely report pending_restart");

    // 3. Toggling off persists disabled_mods and sets pending_restart=true; toggling back clears pending_restart.
    Check(loader.TogglePluginEnabled("mod-a", false), "TogglePluginEnabled(false) succeeded");
    snap = loader.BuildUiSnapshot();
    Check(!snap.plugins[0].enabled && snap.plugins[0].pending_restart,
          "disabling an enabled-at-startup mod must set pending_restart=true");

    const auto reloaded = LoadHostSettings(host_dir / L"host-settings.json");
    Check(reloaded.disabled_mods.count("mod-a") == 1, "disabled_mods persisted on disk");

    Check(loader.TogglePluginEnabled("mod-a", true), "TogglePluginEnabled(true) succeeded");
    snap = loader.BuildUiSnapshot();
    Check(snap.plugins[0].enabled && !snap.plugins[0].pending_restart,
          "toggling back to startup state must clear pending_restart");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestPerModUnsignedAllowedAndMalformedKeyFailsClosed() {
    const auto root = MakeTempDir(L"unsigned_and_badkey");
    const auto host_dir = root / L"HksrModHost";
    const auto game_dir = root / L"Game";
    const auto repo_dir = root / L"Repo";
    std::filesystem::create_directories(host_dir);
    std::filesystem::create_directories(game_dir);

    auto to_file_url = [](const std::filesystem::path& p) {
        std::string s = p.u8string();
        for (char& c : s)
            if (c == '\\')
                c = '/';
        return "file:///" + s;
    };

    const std::string fake_sha(64, 'b');
    const auto m_path = repo_dir / L"manifest.json";
    WriteFileText(m_path,
                  std::string(R"({"schema":1,"channel":"stable","supported_game_version":"4.7.0","packages":{)") +
                      R"("mod-unsigned":{"version":"1.2.0","sha256":")" + fake_sha +
                      R"(","urls":["https://example.invalid/u.zip"]},)" +
                      R"("mod-badkey":{"version":"1.2.0","sha256":")" + fake_sha +
                      R"(","urls":["https://example.invalid/b.zip"]}}})");
    const std::string m_url = to_file_url(m_path);

    // Mod 1: unsigned (no public_key_hex) -> allowed
    WriteFileText(root / L"ModUnsigned" / L"hksr-mod.json",
                  std::string(R"({"schema":1,"id":"mod-unsigned","name":"Unsigned Mod","version":"1.0.0",)") +
                      R"("entry_dll":"U.dll","update":{"manifest_url":")" + m_url + R"("}})");
    // Mod 2: non-empty malformed public_key_hex -> MUST fail closed (never downgrade to unsigned!)
    WriteFileText(root / L"ModBadKey" / L"hksr-mod.json",
                  std::string(R"({"schema":1,"id":"mod-badkey","name":"BadKey Mod","version":"1.0.0",)") +
                      R"("entry_dll":"B.dll","update":{"manifest_url":")" + m_url +
                      R"(","public_key_hex":"not-valid-hex"}})");

    PluginLoader loader(host_dir, game_dir);
    HostSettings hs = DefaultHostSettings();
    hs.manifest_urls.clear();
    PluginLoaderTestAccess::SetSettings(loader, hs);
    PluginLoaderTestAccess::Discover(loader);

    loader.CheckUpdatesAsync();
    const HostUiSnapshot snap = loader.BuildUiSnapshot();
    Check(!snap.update_checking, "update_checking cleared");
    Check(snap.updates.size() == 1 && snap.updates[0].id == "mod-unsigned" && !snap.updates[0].signature_verified,
          "unsigned mod planned with signature_verified=false while malformed-key mod failed closed");
    Check(snap.update_status.find("1 source(s) failed") != std::string::npos,
          "status surfaces partial feed failure for malformed public_key_hex");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestRollingLogsAndSessionSummary() {
    const auto root = MakeTempDir(L"rolling_logs");
    const auto host_dir = root / L"HksrModHost";
    const auto game_dir = root / L"Game";
    std::filesystem::create_directories(host_dir);
    std::filesystem::create_directories(game_dir);

    WriteFileText(root / L"ModX" / L"hksr-mod.json",
                  R"({"schema":1,"id":"mod-x","name":"Mod X","version":"2.3.4","entry_dll":"X.dll"})");

    for (int run = 1; run <= 4; ++run) {
        PluginLoader loader(host_dir, game_dir);
        PluginLoaderTestAccess::OpenLog(loader);
        PluginLoaderTestAccess::Discover(loader);
        PluginLoaderTestAccess::LogSummary(loader);
        loader.Log("mod-x", HKSR_LOG_INFO, "hello from run " + std::to_string(run));
    }

    const auto logs = host_dir / L"logs";
    Check(std::filesystem::is_regular_file(logs / L"hksr-latest.log"), "hksr-latest.log exists");
    Check(std::filesystem::is_regular_file(logs / L"hksr-prev-1.log"), "hksr-prev-1.log rotated");
    Check(std::filesystem::is_regular_file(logs / L"hksr-prev-2.log"), "hksr-prev-2.log rotated");
    Check(std::filesystem::is_regular_file(logs / L"hksr-prev-3.log"), "hksr-prev-3.log rotated");

    std::ifstream f(logs / L"hksr-latest.log", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), {});
    Check(text.find("=== HKSR Session Summary ===") != std::string::npos, "summary header logged");
    Check(text.find("mod[mod-x] v2.3.4") != std::string::npos, "discovered mod summary logged");
    Check(text.find("INF mod-x] hello from run 4") != std::string::npos, "unified plugin log line recorded");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

} // namespace

int main() {
    try {
        TestEmptyPubKeyCheckDoesNotDeadlockAndToggleRestartFlag();
        TestPerModUnsignedAllowedAndMalformedKeyFailsClosed();
        TestRollingLogsAndSessionSummary();
        std::cout << "All ModHostLoaderTests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}

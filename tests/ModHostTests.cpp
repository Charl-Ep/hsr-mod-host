#include "CryptoVerify.hpp"
#include "HostSettings.hpp"
#include "ModDiscovery.hpp"
#include "UpdateManager.hpp"
#include "VersionCompare.hpp"
#include "VirtualPointerRouter.hpp"
#include "ZipArchive.hpp"
#include <nlohmann/json.hpp>
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace hksr::modhost;

void Check(bool ok, const char* msg) {
    if (!ok)
        throw std::runtime_error(std::string("ModHostTest FAILED: ") + msg);
}

std::filesystem::path MakeTempDir(const wchar_t* tag) {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    auto dir = std::filesystem::path(tmp) / (std::wstring(L"hksr_modhost_test_") + tag + L"_" +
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

std::string ReadFileText(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

void TestVersionCompare() {
    Check(SatisfiesVersionRequirement("1.0.0", ">=1.0.0"), "exact >=1.0.0");
    Check(SatisfiesVersionRequirement("1.2.3", ">=1.0.0"), "higher >=1.0.0");
    Check(!SatisfiesVersionRequirement("0.9.9", ">=1.0.0"), "lower rejected");
    Check(SatisfiesVersionRequirement("4.7.2-dev+g1234", ">=4.7.2"), "dev build of same core triplet satisfies");
    Check(SatisfiesVersionRequirement("4.8.0", ">=4.7.2"), "4.8.0 >= 4.7.2");
    Check(!SatisfiesVersionRequirement("4.7.1", ">=4.7.2"), "4.7.1 < 4.7.2");
    Check(GameMajorMinorCompatible("4.7.0", "4.7.0"), "4.7.0 == 4.7.0");
    Check(GameMajorMinorCompatible("4.7.1", "4.7.0"), "hotfix 4.7.1 matches 4.7.0");
    Check(!GameMajorMinorCompatible("4.8.0", "4.7.0"), "4.8.0 mismatches 4.7.0");
    Check(GameMajorMinorCompatible("", "4.7.0"), "unknown game never false-rejects");
}

void TestCryptoRfc8032() {
    // Official RFC 8032 Section 7.1 Test Vector 1 (empty message)
    Ed25519Seed seed{};
    Ed25519PublicKey expected_pub{};
    Ed25519Signature expected_sig{};
    Check(HexToBytes("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", seed.data(), 32), "seed hex");
    Check(HexToBytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", expected_pub.data(), 32),
          "pub hex");
    Check(HexToBytes("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                     "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
                     expected_sig.data(), 64),
          "sig hex");

    Ed25519SecretKey sk{};
    Ed25519PublicKey pk{};
    Ed25519KeypairFromSeed(seed, sk, pk);
    Check(pk == expected_pub, "RFC 8032 public key matches");

    Ed25519Signature sig{};
    Ed25519Sign(sk, nullptr, 0, sig);
    Check(sig == expected_sig, "RFC 8032 signature matches");
    Check(Ed25519Verify(pk, nullptr, 0, sig), "RFC 8032 verify valid");

    // Tampered message & tampered signature must fail
    const std::uint8_t msg[1] = {0x42};
    Check(!Ed25519Verify(pk, msg, 1, sig), "tampered message rejected");
    sig[0] ^= 0x01;
    Check(!Ed25519Verify(pk, nullptr, 0, sig), "tampered signature rejected");

    // Known SHA-256("abc") vector
    Sha256Digest d{};
    Check(ComputeSha256(reinterpret_cast<const std::uint8_t*>("abc"), 3, d), "SHA-256 compute");
    Check(BytesToHex(d.data(), d.size()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256(abc) matches FIPS 180-4");
}

void TestDiscovery() {
    const auto root = MakeTempDir(L"disc");
    WriteFileText(root / L"ModA" / L"hksr-mod.json",
                  R"({"schema":1,"id":"mod-a","name":"Mod A","version":"1.0.0","entry_dll":"A.dll","load_order":200})");
    WriteFileText(root / L"ModB" / L"hksr-mod.json",
                  R"({"schema":1,"id":"mod-b","name":"Mod B","version":"2.0.0","entry_dll":"B.dll","load_order":50,"requires":{"modhost":">=1.0.0","hksr_api":">=4.7.2"}})");
    WriteFileText(root / L"DISABLED-ModC" / L"hksr-mod.json",
                  R"({"schema":1,"id":"mod-c","name":"Mod C","version":"1.0.0","entry_dll":"C.dll"})");
    WriteFileText(root / L"ModA_Newer" / L"hksr-mod.json",
                  R"({"schema":1,"id":"mod-a","name":"Mod A","version":"1.2.0","entry_dll":"A.dll","load_order":200})");
    // Nested mod deeper than 1 level must NOT be scanned (shallow 1-level scan!)
    WriteFileText(root / L"SkinMod" / L"Nested" / L"hksr-mod.json",
                  R"({"schema":1,"id":"nested","name":"Nested","version":"1.0.0","entry_dll":"N.dll"})");

    const auto res = DiscoverMods({root});
    Check(res.mods.size() == 2, "expected 2 deduplicated top-level enabled mods");
    Check(res.mods[0].id == "mod-b", "load_order 50 comes first");
    Check(res.mods[1].id == "mod-a" && res.mods[1].version == "1.2.0", "newer duplicate kept");
    Check(!res.warnings.empty(), "duplicate warning recorded");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestZipAndUpdateApplyAndPreserveAndRollback() {
    const auto root = MakeTempDir(L"upd");
    const auto host_dir = root / L"HksrModHost";
    const auto mod_dir = root / L"MyMod";
    const auto repo_dir = root / L"RemoteRepo";

    // Create existing installed mod with user settings & locked file
    WriteFileText(mod_dir / L"hksr-mod.json",
                  R"({"schema":1,"id":"my-mod","name":"My Mod","version":"1.0.0","entry_dll":"MyMod.dll","preserve_paths":["user.cfg","Layouts"]})");
    WriteFileText(mod_dir / L"MyMod.dll", "OLD_DLL_BYTES");
    WriteFileText(mod_dir / L"user.cfg", "USER_KEEP_ME");
    WriteFileText(mod_dir / L"Layouts" / L"map1.json", "USER_LAYOUT_KEEP_ME");
    WriteFileText(mod_dir / L"stale.old.20260101-000000", "OLD_BACKUP");

    // Build a signed ZIP update (v1.1.0) that also contains a default user.cfg & Layouts/map1.json to prove preserve_paths!
    const auto zip_path = repo_dir / L"my-mod-1.1.0.zip";
    std::string err;
    auto to_bytes = [](const std::string& s) {
        return std::vector<std::uint8_t>(s.begin(), s.end());
    };
    Check(WriteStoredZipArchive(
              zip_path,
              {{"MyMod/hksr-mod.json",
                to_bytes(R"({"schema":1,"id":"my-mod","name":"My Mod","version":"1.1.0","entry_dll":"MyMod.dll","preserve_paths":["user.cfg","Layouts"]})")},
               {"MyMod/MyMod.dll", to_bytes("NEW_DLL_BYTES_V110")},
               {"MyMod/user.cfg", to_bytes("DEFAULT_OVERWRITE_ATTEMPT")},
               {"MyMod/Layouts/map1.json", to_bytes("DEFAULT_LAYOUT_OVERWRITE")}},
              err),
          "WriteStoredZipArchive");

    // Verify Zip-Slip rejection
    const auto bad_zip = repo_dir / L"evil.zip";
    Check(WriteStoredZipArchive(bad_zip, {{"../escape.txt", to_bytes("EVIL")}}, err), "write evil zip");
    Check(!ExtractZipArchive(bad_zip, root / L"evil_out", err), "Zip-Slip must be rejected");

    // Sign manifest with Ed25519
    Sha256Digest zip_sha{};
    Check(ComputeFileSha256(zip_path, zip_sha, &err), "zip sha256");
    std::string zip_url = "file:///" + zip_path.generic_u8string();

    nlohmann::json mj = {
        {"schema", 1},
        {"channel", "stable"},
        {"supported_game_version", "4.7.0"},
        {"packages",
         {{"my-mod",
           {{"version", "1.1.0"},
            {"sha256", BytesToHex(zip_sha.data(), zip_sha.size())},
            {"urls", {zip_url}},
            {"changelog", "Bug fixes"}}}}}};
    const std::string m_bytes = mj.dump(2);
    const auto m_path = repo_dir / L"manifest.json";
    const auto sig_path = repo_dir / L"manifest.json.sig";
    WriteFileText(m_path, m_bytes);

    Ed25519Seed seed{};
    Check(GenerateRandomSeed(seed), "random seed");
    Ed25519SecretKey sk{};
    Ed25519PublicKey pk{};
    Ed25519KeypairFromSeed(seed, sk, pk);
    Ed25519Signature sig{};
    Ed25519Sign(sk, reinterpret_cast<const std::uint8_t*>(m_bytes.data()), m_bytes.size(), sig);
    WriteFileText(sig_path, BytesToHex(sig.data(), sig.size()));

    // Fetch + Verify + Plan + Apply while locking MyMod.dll (simulating loaded DLL -> rename-to-.old!)
    RemoteManifest remote{};
    std::string used_src;
    const std::string m_url = "file:///" + m_path.generic_u8string();
    Check(FetchSignedManifest({m_url}, pk, 2000u, remote, used_src, err), "FetchSignedManifest");

    const auto disc = DiscoverMods({root});
    ApiDescriptor api{};
    api.present = true;
    api.version = "4.7.2";
    api.game_version = "4.7.0";
    api.dll_path = host_dir / L"Hksr.Api.dll";

    const auto plan = PlanUpdates(api, disc.mods, remote, "1.0.0", "4.7.0");
    Check(plan.size() == 1 && plan[0].id == "my-mod" && plan[0].target_version == "1.1.0", "PlanUpdates found my-mod");

    // Lock MyMod.dll with FILE_SHARE_READ | FILE_SHARE_DELETE (same sharing semantics as Windows image mapping!)
    HANDLE lock_h = CreateFileW((mod_dir / L"MyMod.dll").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(lock_h != INVALID_HANDLE_VALUE, "open locked file handle");

    bool restart_req = false;
    const bool applied =
        DownloadAndApplyCandidate(plan[0], {}, host_dir / L".staging", 5000u, nullptr, nullptr, restart_req, err);
    CloseHandle(lock_h);
    Check(applied, ("DownloadAndApplyCandidate failed: " + err).c_str());
    Check(restart_req, "locked DLL must trigger rename & restart_required=true");
    Check(ReadFileText(mod_dir / L"MyMod.dll") == "NEW_DLL_BYTES_V110", "updated DLL in place");
    Check(ReadFileText(mod_dir / L"user.cfg") == "USER_KEEP_ME", "preserved user.cfg untouched");
    Check(ReadFileText(mod_dir / L"Layouts" / L"map1.json") == "USER_LAYOUT_KEEP_ME", "preserved Layouts untouched");

    // Next-launch cleanup removes both stale.old.* and the newly renamed MyMod.dll.old.*
    const std::size_t cleaned = CleanupOldBackupFiles(mod_dir);
    Check(cleaned >= 2, "CleanupOldBackupFiles removed old backups");

    // HostSettings round-trip
    HostSettings hs = DefaultHostSettings();
    hs.disabled_mods.insert("my-mod");
    hs.public_key_hex = BytesToHex(pk.data(), pk.size());
    const auto hs_path = host_dir / L"host-settings.json";
    Check(SaveHostSettings(hs_path, hs, &err), "SaveHostSettings");
    const auto loaded = LoadHostSettings(hs_path, &err);
    Check(loaded.disabled_mods.count("my-mod") == 1 && loaded.public_key_hex == hs.public_key_hex,
          "HostSettings round-trip");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestSdkBinUnwrapAndSelfUpdatePlan() {
    const auto root = MakeTempDir(L"sdk_unwrap");
    const auto host_dir = root / L"HksrModHost";
    const auto repo_dir = root / L"repo";
    std::filesystem::create_directories(host_dir);
    std::filesystem::create_directories(repo_dir);

    WriteFileText(host_dir / L"Hksr.Api.dll", "OLD_SDK_472");
    WriteFileText(host_dir / L"host-settings.json", "{\"keep\":true}");

    // Full developer SDK ZIP layout: bin/Hksr.Api.dll + bin/api-manifest.json + include/dev.hpp
    const auto sdk_zip = repo_dir / L"HksrApi-4.8.0-win64-Release.zip";
    std::string err;
    auto to_bytes = [](const std::string& s) {
        return std::vector<std::uint8_t>(s.begin(), s.end());
    };
    Check(WriteStoredZipArchive(sdk_zip,
                                {
                                    {"bin/Hksr.Api.dll", to_bytes("NEW_SDK_480")},
                                    {"bin/api-manifest.json", to_bytes("{\"version\":\"4.8.0\",\"game_version\":\"4.8.0\"}")},
                                    {"include/hksr/dev_only.hpp", to_bytes("// should not land in HksrModHost")},
                                },
                                err),
          "write sdk zip");
    Sha256Digest sdk_sha{};
    Check(ComputeFileSha256(sdk_zip, sdk_sha, &err), "sdk zip sha256");

    RemoteManifest remote{};
    remote.schema = 1;
    remote.supported_game_version = "4.8.0";
    RemotePackageInfo host_pkg{};
    host_pkg.id = "hksr-modhost";
    host_pkg.version = "1.1.0";
    host_pkg.sha256_hex = BytesToHex(sdk_sha.data(), sdk_sha.size());
    host_pkg.urls = {"file:///" + sdk_zip.generic_u8string()};
    remote.packages["hksr-modhost"] = host_pkg;

    RemotePackageInfo api_pkg{};
    api_pkg.id = "hksr-api";
    api_pkg.version = "4.8.0";
    api_pkg.game_version = "4.8.0";
    api_pkg.sha256_hex = BytesToHex(sdk_sha.data(), sdk_sha.size());
    api_pkg.urls = {"file:///" + sdk_zip.generic_u8string()};
    remote.packages["hksr-api"] = api_pkg;

    ApiDescriptor api{};
    api.present = true;
    api.version = "4.7.2";
    api.game_version = "4.7.0";
    api.dll_path = host_dir / L"Hksr.Api.dll";

    const auto plan = PlanUpdates(api, {}, remote, "1.0.0", "4.8.0");
    Check(plan.size() == 2 && plan[0].id == "hksr-modhost" && plan[1].id == "hksr-api",
          "PlanUpdates includes hksr-modhost self-update and hksr-api");

    bool restart_req = false;
    Check(DownloadAndApplyCandidate(plan[1], {}, host_dir / L".staging", 5000u, nullptr, nullptr, restart_req, err),
          ("SDK bin unwrap apply failed: " + err).c_str());
    Check(!restart_req, "unlocked pre-load SDK update requires zero restart");
    Check(ReadFileText(host_dir / L"Hksr.Api.dll") == "NEW_SDK_480", "SDK DLL updated at root of HksrModHost");
    Check(ReadFileText(host_dir / L"api-manifest.json").find("4.8.0") != std::string::npos, "api-manifest.json updated");
    Check(!std::filesystem::exists(host_dir / L"include"), "SDK dev headers must NOT be copied into HksrModHost");
    Check(ReadFileText(host_dir / L"host-settings.json") == "{\"keep\":true}", "host-settings.json preserved");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestVirtualPointerRouter() {
    VirtualPointerRouter router;
    const auto fw = router.RegisterOwner(200);
    const auto host = router.RegisterOwner(300);
    Check(fw != 0 && host != 0 && fw != host, "register distinct vp owners");

    // Layout: Framework at [100,100..500,500], HostOverlay overlapping at [200,200..400,400] on 1000x1000 display
    const HksrVirtualPointerRect fw_rect{100.0f, 100.0f, 500.0f, 500.0f};
    const HksrVirtualPointerRect host_rect{200.0f, 200.0f, 400.0f, 400.0f};
    router.UpdateOwnerLayout(fw, true, 1000.0f, 1000.0f, &fw_rect, 1, false);
    router.UpdateOwnerLayout(host, true, 1000.0f, 1000.0f, &host_rect, 1, false);

    auto make_pub = [](bool active, float u, float v, std::uint32_t btn, std::int32_t scroll, std::uint32_t seq) {
        HksrVirtualPointerPublish p{};
        p.struct_size = sizeof(p);
        p.active = active ? 1u : 0u;
        p.norm_u = u;
        p.norm_v = v;
        p.buttons = btn;
        p.scroll_step = scroll;
        p.seq = seq;
        return p;
    };

    // 1. Overlap hit -> HostOverlay (300) wins over Framework (200), AND OFF->ON release-to-rearm ignores held button
    Check(router.Publish(make_pub(true, 0.30f, 0.30f, HKSR_VP_BTN_LEFT, 100, 1)), "overlap captured by overlay");
    HksrVirtualPointerFrame fh{}, ff{};
    fh.struct_size = sizeof(fh);
    ff.struct_size = sizeof(ff);
    Check(router.Consume(host, fh) && fh.active == 1u && fh.is_owner == 1u && fh.event_count == 0u &&
              fh.scroll_delta == 0,
          "host wins overlap, release-to-rearm blocks held button on activation, wheel baseline zeroed");
    Check(router.Consume(fw, ff) && ff.active == 1u && ff.is_owner == 0u && ff.event_count == 0u,
          "framework occluded by host");

    // 2. Release rearm, then fast press + release between two Presents -> both transitions preserved in FIFO!
    Check(router.Publish(make_pub(true, 0.30f, 0.30f, 0u, 100, 2)), "rearm released");
    Check(router.Publish(make_pub(true, 0.30f, 0.30f, HKSR_VP_BTN_LEFT, 101, 3)), "fast press");
    Check(router.Publish(make_pub(true, 0.30f, 0.30f, 0u, 102, 4)), "fast release");
    Check(router.Consume(host, fh) && fh.event_count == 2u && fh.events[0].button == 0u && fh.events[0].down == 1u &&
              fh.events[1].button == 0u && fh.events[1].down == 0u && fh.scroll_delta == 2,
          "fast press+release preserved in FIFO and scroll accumulated once");
    Check(router.Consume(fw, ff) && ff.scroll_delta == 0 && ff.event_count == 0u,
          "non-owner does not receive scroll or click");

    // 3. Click Framework outside HostOverlay, then drag OUTSIDE Framework rect -> stays latched to Framework!
    Check(router.Publish(make_pub(true, 0.15f, 0.15f, HKSR_VP_BTN_LEFT, 102, 5)), "click framework");
    Check(router.Publish(make_pub(true, 0.90f, 0.90f, HKSR_VP_BTN_LEFT, 102, 6)),
          "drag outside rect stays latched to framework");
    Check(router.Consume(fw, ff) && ff.is_owner == 1u && ff.buttons_held == HKSR_VP_BTN_LEFT && ff.event_count == 1u &&
              ff.events[0].down == 1u,
          "framework remains latched owner during outside drag");

    // 4. Release button outside rect -> latch drops, next publish outside goes to Unity (returns false)
    Check(!router.Publish(make_pub(true, 0.90f, 0.90f, 0u, 102, 7)), "release outside returns control to Unity");
    Check(router.Consume(fw, ff) && ff.is_owner == 0u && ff.event_count == 1u && ff.events[0].down == 0u,
          "framework receives clean button-up on release");

    // 5. Signed scroll wrap-around safety (INT32_MAX -> INT32_MIN = +1)
    Check(router.Publish(make_pub(true, 0.15f, 0.15f, 0u, 0x7FFFFFFF, 8)), "set scroll to INT32_MAX");
    (void)router.Consume(fw, ff);
    Check(router.Publish(make_pub(true, 0.15f, 0.15f, 0u, static_cast<std::int32_t>(0x80000000u), 9)),
          "wrap scroll +1");
    Check(router.Consume(fw, ff) && ff.scroll_delta == 1, "wrap-safe signed wheel delta == +1");

    // 6. Hiding an owner while dragging immediately revokes capture, emits clean button-up,
    //    AND re-arms held button so SRMI/game does not receive a stray click!
    Check(router.Publish(make_pub(true, 0.15f, 0.15f, HKSR_VP_BTN_LEFT, static_cast<std::int32_t>(0x80000000u), 10)),
          "press fw");
    SrmiPointerSnapshot srmi{};
    router.ReadSrmiSnapshot(srmi);
    Check(srmi.active && srmi.overlay_captured && srmi.buttons == 0u,
          "SRMI snapshot reports overlay_captured with zero buttons while ImGui owns pointer");
    (void)router.Consume(fw, ff);
    router.UpdateOwnerLayout(fw, false, 1000.0f, 1000.0f, nullptr, 0, false);
    Check(!router.Publish(make_pub(true, 0.15f, 0.15f, HKSR_VP_BTN_LEFT, static_cast<std::int32_t>(0x80000000u), 11)),
          "hidden fw no longer captures");
    router.ReadSrmiSnapshot(srmi);
    Check(srmi.active && !srmi.overlay_captured && srmi.buttons == 0u,
          "SRMI buttons stay re-armed (0) when returning from hidden overlay with button still held");
    Check(router.Consume(fw, ff) && ff.is_owner == 0u && ff.event_count == 1u && ff.events[0].down == 0u,
          "hidden fw got clean button-up");

    // 7. Releasing and pressing outside any overlay delivers virtual click cleanly to SRMI snapshot
    Check(!router.Publish(make_pub(true, 0.85f, 0.40f, 0u, static_cast<std::int32_t>(0x80000000u), 12)),
          "release rearm outside");
    Check(!router.Publish(make_pub(true, 0.85f, 0.40f, HKSR_VP_BTN_LEFT, static_cast<std::int32_t>(0x80000000u), 13)),
          "click SRMI/game outside overlay");
    router.ReadSrmiSnapshot(srmi);
    Check(srmi.active && !srmi.overlay_captured && srmi.buttons == HKSR_VP_BTN_LEFT && srmi.norm_u > 0.84f &&
              srmi.norm_v > 0.39f,
          "SRMI snapshot receives coherent norm UV and left click");

    // 8. OFF transition deactivates router cleanly
    Check(!router.Publish(make_pub(false, 0.0f, 0.0f, 0u, 0, 14)), "deactivate pointer");
    router.ReadSrmiSnapshot(srmi);
    Check(!router.IsActive() && !srmi.active && srmi.buttons == 0u, "router and SRMI snapshot inactive");

    router.UnregisterOwner(host);
    router.UnregisterOwner(fw);
}

void TestDualSourceRacingAndMirrorOrdering() {
    Check(ExtractUrlHost("https://GitHub.com:443/Charl-Ep/hksr-releases/releases/latest/download/manifest.json") ==
              "github.com",
          "ExtractUrlHost normalizes case and strips port");
    Check(ExtractUrlHost("https://cnb.cool/charl-ep/hksr-releases/-/git/raw/main/manifest.json") == "cnb.cool",
          "ExtractUrlHost parses cnb.cool");
    Check(ExtractUrlHost("file:///C:/temp/manifest.json").empty(), "file URL yields empty host");

    Check(JoinMirrorUrl("https://github.com/Charl-Ep/hksr-releases/releases/download/v4.8.0/", "HksrVr-0.2.0-win64.zip") ==
              "https://github.com/Charl-Ep/hksr-releases/releases/download/v4.8.0/HksrVr-0.2.0-win64.zip",
          "GitHub mirror join");
    Check(JoinMirrorUrl("https://sourceforge.net/projects/hksr-mods/files/v4.8.0/", "HksrVr-0.2.0-win64.zip") ==
              "https://sourceforge.net/projects/hksr-mods/files/v4.8.0/HksrVr-0.2.0-win64.zip/download",
          "SourceForge mirror join appends /download");

    const std::vector<std::string> mirrors = {
        "https://github.com/Charl-Ep/hksr-releases/releases/download/v4.8.0/",
        "https://cnb.cool/charl-ep/hksr-releases/-/releases/download/v4.8.0/",
    };
    const auto ordered_cnb = OrderMirrorsByPreferredSource(
        mirrors, "https://cnb.cool/charl-ep/hksr-releases/-/git/raw/main/manifest.json");
    Check(ordered_cnb.size() == 2 && ExtractUrlHost(ordered_cnb[0]) == "cnb.cool" &&
              ExtractUrlHost(ordered_cnb[1]) == "github.com",
          "CNB winner promotes CNB download mirror first with GitHub fallback");

    const auto ordered_gh = OrderMirrorsByPreferredSource(
        mirrors, "https://github.com/Charl-Ep/hksr-releases/releases/latest/download/manifest.json");
    Check(ordered_gh.size() == 2 && ExtractUrlHost(ordered_gh[0]) == "github.com" &&
              ExtractUrlHost(ordered_gh[1]) == "cnb.cool",
          "GitHub winner keeps GitHub download mirror first with CNB fallback");

    // Concurrent FetchSignedManifest: missing mirror + stale mirror + newer mirror -> newest verified manifest wins!
    const auto root = MakeTempDir(L"race");
    Ed25519Seed seed{};
    for (std::size_t i = 0; i < 32; ++i)
        seed[i] = static_cast<std::uint8_t>(0xA0 + i);
    Ed25519SecretKey sk{};
    Ed25519PublicKey pk{};
    Ed25519KeypairFromSeed(seed, sk, pk);

    const std::string m_old = R"({"schema":1,"channel":"stable","generated_at":"2026-12-22T00:00:00Z","supported_game_version":"4.7.0","mirrors":[],"packages":{}})";
    const std::string m_new = R"({"schema":1,"channel":"stable","generated_at":"2026-12-23T04:00:00Z","supported_game_version":"4.8.0","mirrors":[],"packages":{}})";
    Ed25519Signature sig_old{}, sig_new{};
    Ed25519Sign(sk, reinterpret_cast<const std::uint8_t*>(m_old.data()), m_old.size(), sig_old);
    Ed25519Sign(sk, reinterpret_cast<const std::uint8_t*>(m_new.data()), m_new.size(), sig_new);

    const auto p_old = root / L"old" / L"manifest.json";
    const auto p_new = root / L"new" / L"manifest.json";
    WriteFileText(p_old, m_old);
    WriteFileText(root / L"old" / L"manifest.json.sig", BytesToHex(sig_old.data(), sig_old.size()));
    WriteFileText(p_new, m_new);
    WriteFileText(root / L"new" / L"manifest.json.sig", BytesToHex(sig_new.data(), sig_new.size()));

    auto to_file_url = [](const std::filesystem::path& p) {
        std::string s = p.u8string();
        for (char& c : s)
            if (c == '\\')
                c = '/';
        return "file:///" + s;
    };
    const std::vector<std::string> urls = {
        to_file_url(root / L"missing" / L"manifest.json"),
        to_file_url(p_old),
        to_file_url(p_new),
    };
    RemoteManifest chosen{};
    std::string used, err;
    Check(FetchSignedManifest(urls, pk, 2000u, chosen, used, err), "concurrent race succeeds across valid mirrors");
    Check(chosen.generated_at == "2026-12-23T04:00:00Z" && chosen.supported_game_version == "4.8.0",
          "newer verified manifest wins over stale mirror in merge window");
    Check(used == to_file_url(p_new), "source_used records winning URL");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestPerModFeedsDeduplicationIsolationAndUnsigned() {
    const auto root = MakeTempDir(L"per_mod_feeds");
    const auto mods_root = root / L"Mods";
    const auto host_dir = root / L"HksrModHost";
    const auto repo_official = root / L"repo_official";
    const auto repo_thirdparty = root / L"repo_thirdparty";

    Ed25519Seed seed{};
    for (std::size_t i = 0; i < 32; ++i)
        seed[i] = static_cast<std::uint8_t>(0x30 + i);
    Ed25519SecretKey sk{};
    Ed25519PublicKey pk{};
    Ed25519KeypairFromSeed(seed, sk, pk);
    const std::string pk_hex = BytesToHex(pk.data(), pk.size());

    auto to_file_url = [](const std::filesystem::path& p) {
        std::string s = p.u8string();
        for (char& c : s)
            if (c == '\\')
                c = '/';
        return "file:///" + s;
    };

    const std::string official_url = to_file_url(repo_official / L"manifest.json");
    const std::string thirdparty_url = to_file_url(repo_thirdparty / L"manifest.json");

    // 1. Official signed manifest (updates hksr-api 4.7.2 -> 4.8.0 and mod-a 1.0.0 -> 1.2.0)
    const std::string fake_sha(64, 'a');
    nlohmann::json mj_off = {
        {"schema", 1},
        {"channel", "stable"},
        {"generated_at", "2026-12-23T05:00:00Z"},
        {"supported_game_version", "4.8.0"},
        {"mirrors", {"https://github.com/example/official/releases/download/v4.8.0/"}},
        {"packages",
         {{"hksr-api",
           {{"version", "4.8.0"},
            {"game_version", "4.8.0"},
            {"sha256", fake_sha},
            {"relative_url", "HksrApi-4.8.0.zip"}}},
          {"mod-a",
           {{"version", "1.2.0"},
            {"requires", {{"hksr_api", ">=4.8.0"}}},
            {"sha256", fake_sha},
            {"relative_url", "ModA-1.2.0.zip"}}},
          {"mod-c",
           {{"version", "9.9.9"}, {"sha256", fake_sha}, {"relative_url", "ModC-9.9.9.zip"}}}}}};
    const std::string m_off_bytes = mj_off.dump(2);
    Ed25519Signature sig_off{};
    Ed25519Sign(sk, reinterpret_cast<const std::uint8_t*>(m_off_bytes.data()), m_off_bytes.size(), sig_off);
    WriteFileText(repo_official / L"manifest.json", m_off_bytes);
    WriteFileText(repo_official / L"manifest.json.sig", BytesToHex(sig_off.data(), sig_off.size()));

    // 2. Third-party UNSIGNED manifest (no .sig file!) — also tries to spoof hksr-modhost & mod-a!
    nlohmann::json mj_tp = {
        {"schema", 1},
        {"channel", "stable"},
        {"generated_at", "2026-12-23T05:00:00Z"},
        {"supported_game_version", "4.8.0"},
        {"mirrors", {"https://codeberg.org/thirdparty/mod-b/releases/download/v1.1.0/"}},
        {"packages",
         {{"hksr-modhost",
           {{"version", "9.9.9"}, {"sha256", fake_sha}, {"relative_url", "evil-host.zip"}}},
          {"mod-a",
           {{"version", "9.9.9"}, {"sha256", fake_sha}, {"relative_url", "evil-mod-a.zip"}}},
          {"mod-b",
           {{"version", "1.1.0"},
            {"requires", {{"hksr_api", ">=4.8.0"}}},
            {"sha256", fake_sha},
            {"relative_url", "ModB-1.1.0.zip"}}}}}};
    WriteFileText(repo_thirdparty / L"manifest.json", mj_tp.dump(2));

    // Write local hksr-mod.json files:
    // - mod-a: same official feed + pubkey as host
    // - mod-b: own unsigned feed (manifest_url shorthand, no public_key_hex)
    // - mod-c: no update block (must be excluded from auto-update)
    WriteFileText(mods_root / L"ModA" / L"hksr-mod.json",
                  nlohmann::json{{"schema", 1},
                                 {"id", "mod-a"},
                                 {"name", "Mod A"},
                                 {"version", "1.0.0"},
                                 {"entry_dll", "ModA.dll"},
                                 {"update", {{"manifest_urls", {official_url}}, {"public_key_hex", pk_hex}}}}
                      .dump(2));
    WriteFileText(mods_root / L"ModB" / L"hksr-mod.json",
                  nlohmann::json{{"schema", 1},
                                 {"id", "mod-b"},
                                 {"name", "Mod B"},
                                 {"version", "1.0.0"},
                                 {"entry_dll", "ModB.dll"},
                                 {"update", {{"manifest_url", thirdparty_url}}}}
                      .dump(2));
    WriteFileText(mods_root / L"ModC" / L"hksr-mod.json",
                  nlohmann::json{{"schema", 1},
                                 {"id", "mod-c"},
                                 {"name", "Mod C"},
                                 {"version", "1.0.0"},
                                 {"entry_dll", "ModC.dll"}}
                      .dump(2));

    const auto disc = DiscoverMods({mods_root});
    Check(disc.mods.size() == 3, "discovered 3 mods");

    ModUpdateSource host_src{};
    host_src.manifest_urls = {official_url};
    host_src.public_key_hex = pk_hex;
    host_src.has_update_config = true;

    ApiDescriptor api{};
    api.present = true;
    api.version = "4.7.2";
    api.game_version = "4.7.0";
    api.dll_path = host_dir / L"Hksr.Api.dll";

    // Deduplication check: host + api + mod-a collapse into 1 group; mod-b is 2nd group; mod-c excluded!
    const auto groups = GroupUpdateFeeds(host_src, api, disc.mods);
    Check(groups.size() == 2, "identical official feeds deduplicated into 1 group + 1 third-party group");
    Check(groups[0].allowed_package_ids.count("hksr-modhost") == 1 &&
              groups[0].allowed_package_ids.count("hksr-api") == 1 &&
              groups[0].allowed_package_ids.count("mod-a") == 1 && groups[0].allowed_package_ids.size() == 3,
          "group 0 owns exactly {hksr-modhost, hksr-api, mod-a}");
    Check(groups[1].allowed_package_ids.size() == 1 && groups[1].allowed_package_ids.count("mod-b") == 1 &&
              groups[1].source.public_key_hex.empty(),
          "group 1 owns exclusively unsigned mod-b");

    // Fetch both feeds (group 0 signed, group 1 unsigned without .sig)
    std::map<std::string, PackageFeedResult> per_pkg;
    for (const auto& g : groups) {
        RemoteManifest m{};
        std::string used, err;
        Ed25519PublicKey k{};
        const Ed25519PublicKey* kptr = nullptr;
        if (!g.source.public_key_hex.empty()) {
            Check(HexToBytes(g.source.public_key_hex, k.data(), k.size()), "parse pubkey");
            kptr = &k;
        }
        Check(FetchManifest(g.source.manifest_urls, kptr, 2000u, m, used, err), ("FetchManifest failed: " + err).c_str());
        for (const auto& id : g.allowed_package_ids)
            per_pkg[id] = PackageFeedResult{m, used, kptr != nullptr};
    }

    const auto plan = PlanUpdatesMultiSource(api, disc.mods, per_pkg, "1.0.0", "4.8.0");
    Check(plan.size() == 3, "expected exactly hksr-api + mod-a + mod-b (spoofed host & unconfigured mod-c ignored)");
    Check(plan[0].id == "hksr-api" && plan[0].target_version == "4.8.0" && plan[0].signature_verified,
          "hksr-api updated from signed official feed");
    Check(plan[1].id == "mod-a" && plan[1].target_version == "1.2.0" && plan[1].signature_verified,
          "mod-a updated to 1.2.0 from official feed, ignoring spoofed 9.9.9 from mod-b feed");
    Check(plan[2].id == "mod-b" && plan[2].target_version == "1.1.0" && !plan[2].signature_verified,
          "mod-b updated from unsigned third-party feed using cross-feed effective_api_version 4.8.0");
    Check(plan[1].download_mirrors.size() == 1 &&
              ExtractUrlHost(plan[1].download_mirrors[0]) == "github.com",
          "mod-a keeps its own official mirrors");
    Check(plan[2].download_mirrors.size() == 1 &&
              ExtractUrlHost(plan[2].download_mirrors[0]) == "codeberg.org",
          "mod-b keeps its own third-party mirrors");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestModHostColdSelfUpdatePreservesApiAndLogs() {
    const auto root = MakeTempDir(L"modhost_cold_self");
    const auto host_dir = root / L"HksrModHost";
    const auto repo_dir = root / L"Repo";
    WriteFileText(host_dir / L"Hksr.ModHost.dll", "OLD_MODHOST_100");
    WriteFileText(host_dir / L"Hksr.Api.dll", "EXISTING_API_472");
    WriteFileText(host_dir / L"api-manifest.json", R"({"version":"4.7.2"})");
    WriteFileText(host_dir / L"host-settings.json", R"({"keep":true})");
    WriteFileText(host_dir / L"logs" / L"hksr-latest.log", "CURRENT_SESSION_LOG");

    auto to_bytes = [](const std::string& s) {
        return std::vector<std::uint8_t>(s.begin(), s.end());
    };
    const auto zip_path = repo_dir / L"HksrModHost-1.0.1-win64.zip";
    std::string err;
    Check(WriteStoredZipArchive(
              zip_path,
              {{"HksrModHost/Hksr.ModHost.dll", to_bytes("NEW_MODHOST_101")},
               {"HksrModHost/Hksr.Api.dll", to_bytes("SHOULD_NOT_OVERWRITE_API")},
               {"HksrModHost/api-manifest.json", to_bytes("SHOULD_NOT_OVERWRITE_MANIFEST")},
               {"HksrModHost/host-settings.json", to_bytes("SHOULD_NOT_OVERWRITE_SETTINGS")},
               {"HksrModHost/logs/hksr-latest.log", to_bytes("SHOULD_NOT_OVERWRITE_LOG")}},
              err),
          "write self-update zip");
    Sha256Digest sha{};
    Check(ComputeFileSha256(zip_path, sha, &err), "self-update zip sha");

    RemoteManifest rm{};
    rm.schema = 1;
    RemotePackageInfo pkg{};
    pkg.id = "hksr-modhost";
    pkg.version = "1.0.1";
    pkg.sha256_hex = BytesToHex(sha.data(), sha.size());
    pkg.urls = {"file:///" + zip_path.generic_u8string()};
    rm.packages["hksr-modhost"] = pkg;

    ApiDescriptor api{};
    api.present = true;
    api.version = "4.7.2";
    api.game_version = "4.7.0";
    api.dll_path = host_dir / L"Hksr.Api.dll";

    const auto plan = PlanUpdates(api, {}, rm, "1.0.0", "4.7.0");
    Check(plan.size() == 1 && plan[0].id == "hksr-modhost", "planned self-update");

    // Simulate mapped/locked Hksr.ModHost.dll in running StarRail.exe
    HANDLE lock_h = CreateFileW((host_dir / L"Hksr.ModHost.dll").c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
    Check(lock_h != INVALID_HANDLE_VALUE, "lock Hksr.ModHost.dll");

    bool restart_req = false;
    const bool ok = DownloadAndApplyCandidate(plan[0], {}, host_dir / L".update-staging", 5000u, nullptr, nullptr,
                                              restart_req, err);
    CloseHandle(lock_h);
    Check(ok, ("cold self-update failed: " + err).c_str());
    Check(restart_req, "locked Hksr.ModHost.dll must trigger rename & restart_required=true");
    Check(ReadFileText(host_dir / L"Hksr.ModHost.dll") == "NEW_MODHOST_101", "Hksr.ModHost.dll replaced cleanly");
    Check(ReadFileText(host_dir / L"Hksr.Api.dll") == "EXISTING_API_472", "Hksr.Api.dll preserved");
    Check(ReadFileText(host_dir / L"api-manifest.json") == R"({"version":"4.7.2"})", "api-manifest.json preserved");
    Check(ReadFileText(host_dir / L"host-settings.json") == R"({"keep":true})", "host-settings.json preserved");
    Check(ReadFileText(host_dir / L"logs" / L"hksr-latest.log") == "CURRENT_SESSION_LOG", "logs/ preserved");
    Check(CleanupOldBackupFiles(host_dir) == 1, "next-launch cleanup deletes renamed Hksr.ModHost.dll.old.*");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

} // namespace

int main() {
    try {
        TestVersionCompare();
        TestCryptoRfc8032();
        TestDiscovery();
        TestZipAndUpdateApplyAndPreserveAndRollback();
        TestSdkBinUnwrapAndSelfUpdatePlan();
        TestVirtualPointerRouter();
        TestDualSourceRacingAndMirrorOrdering();
        TestPerModFeedsDeduplicationIsolationAndUnsigned();
        TestModHostColdSelfUpdatePreservesApiAndLogs();
        std::cout << "All HksrModHost core, RFC 8032 Ed25519, SHA-256, Zip-Slip, discovery, preserve_paths, "
                     "locked-rename update, VirtualPointerRouter, dual-source racing, per-mod feed, "
                     "and cold self-update tests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}

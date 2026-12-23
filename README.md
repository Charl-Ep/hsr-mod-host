# Hksr.ModHost

Windows x64 plugin host for Honkai: Star Rail mods (`Hksr.ModHost.dll`).

## Overview

- **Single entry point**: Inject only `Hksr.ModHost.dll` once via XXMI Launcher. `Hksr.ModHost` loads the shared `Hksr.Api.dll` and discovers compatible plugins via `hksr-mod.json`.
- **Game-version guard**: Reads the installed game version before loading `Hksr.Api.dll` and pauses incompatible plugins until updated (with an optional override in the F7 panel).
- **Shared host services** (`include/hksr_mod_host.h`):
  - Shared DXGI `Present`/`ResizeBuffers` and `WndProc` callback bus
  - Virtual pointer routing across overlays and SRMI UI
  - Unified rolling session logs in `HksrModHost/logs/hksr-latest.log` (retains 3 previous sessions)
- **Per-mod auto-updater**: Concurrent multi-mirror manifest probing, optional Ed25519 signature verification, SHA-256 ZIP validation, `preserve_paths` protection, atomic locked-DLL rename replacement, and next-launch `.old.*` cleanup.

## Behavior and risks

This is an unofficial third-party mod loader. It injects into the game process, hooks DXGI/window callbacks, loads local plugin DLLs, and optionally downloads signed or unsigned plugin archives over HTTPS when you check for or apply updates.

> [!CAUTION]
> Provided as is, without guarantees of safety, stability, compatibility or account safety. **You decide whether to use this software and assume the resulting risks and consequences.**

## Install and use

1. **First-time install**: Download `HksrModHost-Starter-<version>-win64.zip` from [Releases](https://github.com/Charl-Ep/hsr-mod-host/releases/latest) (bundles `Hksr.ModHost.dll`, `Hksr.Api.dll`, and `api-manifest.json`) and extract `HksrModHost/` into your mods folder (e.g. `SRMI/Mods/HksrModHost/`).
   - Alternatively, download standalone `HksrModHost-<version>-win64.zip` and place `Hksr.Api.dll` + `api-manifest.json` from [HksrApi](https://github.com/Charl-Ep/hsr-api/releases/latest) inside `HksrModHost/`.
2. Place any `hksr-mod.json` plugin folders beside `HksrModHost/` (e.g. `SRMI/Mods/CharacterFramework/`, `SRMI/Mods/HksrVr/`).
3. In XXMI Launcher → Star Rail / SRMI → **Settings → Advanced → Custom Libraries → Inject Libraries**, add `Hksr.ModHost.dll`.
4. Launch the game and press **F7** to view loaded plugins, toggle mods, open logs, or check and apply updates. (`HksrModHost-<version>-win64.zip` is used for automatic updates; `Hksr.Api.dll` updates independently from `hsr-api`.)

## Plugin manifest (`hksr-mod.json`)

```json
{
  "schema": 1,
  "id": "my-mod",
  "name": "My Mod",
  "version": "1.0.0",
  "entry_dll": "MyMod.dll",
  "load_order": 100,
  "requires": {
    "modhost": ">=1.0.0",
    "hksr_api": ">=4.8.0"
  },
  "preserve_paths": ["settings.ini"],
  "update": {
    "manifest_urls": [
      "https://example.com/releases/latest/download/manifest.json"
    ],
    "public_key_hex": ""
  }
}
```

- `update` is optional; plugins without `update` do not participate in auto-update.
- `public_key_hex` is optional; when provided (64-char Ed25519 hex public key), `manifest.json.sig` verification is enforced.

## Build and test

Requires x64 MSVC (C++17), CMake 3.25+, and Ninja:

```powershell
cmake -S . -B out/release -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build out/release
ctest --test-dir out/release --output-on-failure
cpack --config out/release/CPackConfig.cmake -C Release -B out/packages
```

## License

[WTFPL v2](LICENSE). Third-party dependency licenses are included in `licenses/`.

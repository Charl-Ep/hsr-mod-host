cmake_minimum_required(VERSION 3.25)
project(HksrModHost VERSION 1.0.0 LANGUAGES C CXX RC)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "HksrModHost requires an x64 MSVC-compatible Windows toolchain")
endif()

include(CTest)
include(cmake/Dependencies.cmake)

set(HKSR_VERSION_PRERELEASE "" CACHE STRING "Optional prerelease label (e.g. dev)")
if(NOT HKSR_VERSION_PRERELEASE STREQUAL "")
    set(HKSR_MODHOST_DISPLAY_VERSION "${PROJECT_VERSION}-${HKSR_VERSION_PRERELEASE}")
else()
    set(HKSR_MODHOST_DISPLAY_VERSION "${PROJECT_VERSION}")
endif()

# Core logic library (zero game/DXGI/ImGui dependency; 100% offline unit-testable)
add_library(HksrModHostCore STATIC
    src/VersionCompare.cpp
    src/ModDiscovery.cpp
    src/HostSettings.cpp
    src/CryptoVerify.cpp
    src/ZipArchive.cpp
    src/HttpClient.cpp
    src/UpdateManager.cpp
    src/VirtualPointerRouter.cpp
)
target_include_directories(HksrModHostCore PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_features(HksrModHostCore PUBLIC cxx_std_17)
target_compile_options(HksrModHostCore PRIVATE /W4 /WX /utf-8 /EHsc)
target_compile_definitions(HksrModHostCore PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    HKSR_MODHOST_VERSION="${PROJECT_VERSION}"
    HKSR_MODHOST_DISPLAY_VERSION="${HKSR_MODHOST_DISPLAY_VERSION}"
)
target_link_libraries(HksrModHostCore PUBLIC
    modhost_json
    modhost_monocypher
    bcrypt
    winhttp
)

# In-process Stage 0 host DLL: Hksr.ModHost.dll
configure_file(cmake/Version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/Version.rc" @ONLY)
add_library(HksrModHost SHARED
    src/DxgiBus.cpp
    src/SrmiInputBridge.cpp
    src/HostOverlay.cpp
    src/PluginLoader.cpp
    src/DllMain.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/Version.rc"
)
set_target_properties(HksrModHost PROPERTIES OUTPUT_NAME Hksr.ModHost)
target_compile_features(HksrModHost PRIVATE cxx_std_17)
target_compile_options(HksrModHost PRIVATE /W4 /WX /utf-8 /EHsc)
target_link_libraries(HksrModHost PRIVATE
    HksrModHostCore
    modhost_minhook
    modhost_imgui
    d3d11
    dxgi
    d3dcompiler
    dwmapi
    imm32
    psapi
    shell32
)

# Offline Ed25519 manifest signing & verification CLI tool
add_executable(HksrSignTool tools/SignTool.cpp)
target_compile_features(HksrSignTool PRIVATE cxx_std_17)
target_compile_options(HksrSignTool PRIVATE /W4 /WX /utf-8 /EHsc)
target_link_libraries(HksrSignTool PRIVATE HksrModHostCore)

if(BUILD_TESTING)
    add_executable(ModHostTests tests/ModHostTests.cpp)
    target_compile_features(ModHostTests PRIVATE cxx_std_17)
    target_compile_options(ModHostTests PRIVATE /W4 /WX /utf-8 /EHsc)
    target_link_libraries(ModHostTests PRIVATE HksrModHostCore)
    add_test(NAME modhost.core COMMAND ModHostTests)

    add_executable(ModHostLoaderTests
        tests/ModHostLoaderTests.cpp
        src/DxgiBus.cpp
        src/SrmiInputBridge.cpp
        src/HostOverlay.cpp
        src/PluginLoader.cpp
    )
    target_compile_features(ModHostLoaderTests PRIVATE cxx_std_17)
    target_compile_options(ModHostLoaderTests PRIVATE /W4 /WX /utf-8 /EHsc)
    target_link_libraries(ModHostLoaderTests PRIVATE
        HksrModHostCore
        modhost_minhook
        modhost_imgui
        d3d11
        dxgi
        d3dcompiler
        dwmapi
        imm32
        psapi
        shell32
    )
    add_test(NAME modhost.loader COMMAND ModHostLoaderTests)
endif()

include(cmake/Distribution.cmake)

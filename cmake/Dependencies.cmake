include(FetchContent)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../dependencies.json")
file(READ "${CMAKE_CURRENT_LIST_DIR}/../dependencies.json" MODHOST_DEPENDENCIES)

foreach(NAME minhook json imgui monocypher)
    string(JSON REPOSITORY GET "${MODHOST_DEPENDENCIES}" ${NAME} repository)
    string(JSON REVISION GET "${MODHOST_DEPENDENCIES}" ${NAME} revision)
    FetchContent_Declare(modhost_${NAME}
        URL "https://codeload.github.com/${REPOSITORY}/tar.gz/${REVISION}"
        TLS_VERIFY TRUE
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_SUBDIR _hksr_no_subproject)
    FetchContent_MakeAvailable(modhost_${NAME})
endforeach()

add_library(modhost_json INTERFACE)
target_include_directories(modhost_json SYSTEM INTERFACE "${modhost_json_SOURCE_DIR}/single_include")

add_library(modhost_minhook STATIC
    "${modhost_minhook_SOURCE_DIR}/src/buffer.c"
    "${modhost_minhook_SOURCE_DIR}/src/hook.c"
    "${modhost_minhook_SOURCE_DIR}/src/trampoline.c"
    "${modhost_minhook_SOURCE_DIR}/src/hde/hde64.c")
target_include_directories(modhost_minhook PUBLIC "${modhost_minhook_SOURCE_DIR}/include")

add_library(modhost_imgui STATIC
    "${modhost_imgui_SOURCE_DIR}/imgui.cpp"
    "${modhost_imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${modhost_imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${modhost_imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${modhost_imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp"
    "${modhost_imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
    "${modhost_imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp")
target_include_directories(modhost_imgui SYSTEM PUBLIC "${modhost_imgui_SOURCE_DIR}")

add_library(modhost_monocypher STATIC
    "${modhost_monocypher_SOURCE_DIR}/src/monocypher.c"
    "${modhost_monocypher_SOURCE_DIR}/src/optional/monocypher-ed25519.c")
target_include_directories(modhost_monocypher SYSTEM PUBLIC
    "${modhost_monocypher_SOURCE_DIR}/src"
    "${modhost_monocypher_SOURCE_DIR}/src/optional")

set(HKSR_SDK_ROOT "" CACHE PATH "Optional installed HksrApi root to build the HksrModHost-Starter initial install ZIP")

set(_modhost_has_sdk OFF)
if(HKSR_SDK_ROOT AND EXISTS "${HKSR_SDK_ROOT}/bin/Hksr.Api.dll")
    set(_modhost_has_sdk ON)
endif()

set(CPACK_GENERATOR ZIP)
set(CPACK_PACKAGE_NAME HksrModHost)
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
if(_modhost_has_sdk)
    set(_modhost_archive_stem "HksrModHost-Starter-${PROJECT_VERSION}-win64")
else()
    set(_modhost_archive_stem "HksrModHost-${PROJECT_VERSION}-win64")
endif()
set(CPACK_PACKAGE_FILE_NAME "${_modhost_archive_stem}")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
set(CPACK_PACKAGING_INSTALL_PREFIX "/HksrModHost")
set(CPACK_COMPONENTS_ALL Unspecified)

install(TARGETS HksrModHost RUNTIME DESTINATION .)
install(FILES include/hksr_mod_host.h DESTINATION include)
install(FILES LICENSE README.md DESTINATION .)
install(FILES "${modhost_minhook_SOURCE_DIR}/LICENSE.txt" DESTINATION licenses/minhook)
install(FILES "${modhost_imgui_SOURCE_DIR}/LICENSE.txt" DESTINATION licenses/imgui)
install(FILES "${modhost_json_SOURCE_DIR}/LICENSE.MIT" DESTINATION licenses/nlohmann-json)
install(FILES "${modhost_monocypher_SOURCE_DIR}/LICENCE.md" DESTINATION licenses/monocypher)

if(_modhost_has_sdk)
    install(FILES "${HKSR_SDK_ROOT}/bin/Hksr.Api.dll" DESTINATION .)
    if(EXISTS "${HKSR_SDK_ROOT}/bin/api-manifest.json")
        install(FILES "${HKSR_SDK_ROOT}/bin/api-manifest.json" DESTINATION .)
    endif()
    if(EXISTS "${HKSR_SDK_ROOT}/share/HksrApi/licenses")
        install(DIRECTORY "${HKSR_SDK_ROOT}/share/HksrApi/licenses/" DESTINATION licenses/HksrApi)
    endif()
endif()

include(CPack)

if(BUILD_TESTING)
    add_test(NAME modhost.package COMMAND "${CMAKE_COMMAND}"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DCONFIG=$<CONFIG>"
        "-DCPACK=${CMAKE_CPACK_COMMAND}"
        "-DARCHIVE_NAME=${_modhost_archive_stem}.zip"
        "-DEXPECT_SDK=${_modhost_has_sdk}"
        -P "${CMAKE_CURRENT_LIST_DIR}/TestDistribution.cmake")
    set_tests_properties(modhost.package PROPERTIES TIMEOUT 60)
endif()

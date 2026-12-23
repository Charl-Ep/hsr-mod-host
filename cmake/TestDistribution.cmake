cmake_minimum_required(VERSION 3.25)
set(output "${BUILD_ROOT}/package-test")
execute_process(COMMAND "${CPACK}" --config "${BUILD_ROOT}/CPackConfig.cmake"
    -C "${CONFIG}" -B "${output}" RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "HksrModHost CPack failed: ${out}\n${err}")
endif()
set(archive "${output}/${ARCHIVE_NAME}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E tar tf "${archive}"
    RESULT_VARIABLE result OUTPUT_VARIABLE members ERROR_VARIABLE err)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "Cannot list HksrModHost archive: ${err}")
endif()
string(REPLACE "\r" "" members "${members}")
string(REPLACE "\n" ";" members "${members}")

foreach(required Hksr.ModHost.dll LICENSE README.md include/hksr_mod_host.h
                 licenses/minhook/LICENSE.txt licenses/imgui/LICENSE.txt
                 licenses/nlohmann-json/LICENSE.MIT licenses/monocypher/LICENCE.md)
    if(NOT "HksrModHost/${required}" IN_LIST members)
        message(FATAL_ERROR "HksrModHost package missing ${required}")
    endif()
endforeach()

if(EXPECT_SDK)
    foreach(required Hksr.Api.dll api-manifest.json)
        if(NOT "HksrModHost/${required}" IN_LIST members)
            message(FATAL_ERROR "HksrModHost full base package missing ${required}")
        endif()
    endforeach()
endif()

foreach(member IN LISTS members)
    if(member MATCHES "(^|/)HksrSignTool\\.exe$|(^|/)ModHostTests\\.exe$|(^|/)hksr-modhost\\.log$|(^|/)logs/|(^|/)host-settings\\.json$")
        message(FATAL_ERROR "Forbidden file in HksrModHost package: ${member}")
    endif()
endforeach()

message(STATUS "HksrModHost distribution package checks passed (EXPECT_SDK=${EXPECT_SDK})")

cmake_minimum_required(VERSION 3.22)
# Also builds alone, without the game layer: cmake -S xess -B build
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(sotr_xess LANGUAGES C CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_CXX_VISIBILITY_PRESET hidden)
    set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
    find_path(VOLK_DIR volk.c REQUIRED)
    include(CTest)
endif()
set(XESS_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../../XeSS_SDK_3.0.2" CACHE PATH "Intel XeSS SDK 3.0.2, unpacked")
foreach(file inc/xess/xess_vk.h bin/libxess.dll bin/libxess_fg.dll bin/libxell.dll LICENSE.txt third-party-programs.txt)
    if(NOT EXISTS "${XESS_SDK}/${file}")
        get_filename_component(sdk "${XESS_SDK}" ABSOLUTE)
        message(FATAL_ERROR "Intel's XeSS SDK 3.0.2 is not part of this repository. Missing: ${sdk}/${file}\n"
            "Download https://github.com/intel/xess/releases/download/v3.0.2/XeSS_SDK_3.0.2.zip and unpack it into ${sdk}, "
            "or set -DXESS_SDK=/path/to/XeSS_SDK_3.0.2.")
    endif()
endforeach()

# One file per part, so that each part can change on its own.
foreach(part host streams super_resolution frame_generation latency)
    include(${part}.cmake OPTIONAL)
endforeach()

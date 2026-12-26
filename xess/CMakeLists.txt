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

# One file per part, so that each part can change on its own.
foreach(part host streams super_resolution frame_generation latency)
    include(${part}.cmake OPTIONAL)
endforeach()

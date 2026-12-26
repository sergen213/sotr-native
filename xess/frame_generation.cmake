# Frame Generation, and D3D12 for the DLLs that know nothing else: vkd3d-proton (LGPL-2.1) as a native library of
# its own, which has to lie beside the layer. Built from a patched copy of this commit, submodules included.
set(vkd3d_commit f5210c14b390d2d8000f5d234a3e4d97b3e6d415)
set(VKD3D_PROTON "${CMAKE_CURRENT_LIST_DIR}/../../vkd3d-proton" CACHE PATH "vkd3d-proton source tree at the pinned commit")
if(NOT EXISTS "${VKD3D_PROTON}/subprojects/dxil-spirv/meson.build")
    message(STATUS "No vkd3d-proton at ${VKD3D_PROTON}: building without XeSS Frame Generation")
    return()
endif()
execute_process(COMMAND git -C "${VKD3D_PROTON}" rev-parse HEAD OUTPUT_VARIABLE vkd3d_head OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT vkd3d_head STREQUAL vkd3d_commit)
    message(FATAL_ERROR "${VKD3D_PROTON} is not at commit ${vkd3d_commit}")
endif()
find_program(PATCH patch REQUIRED)
find_program(MESON meson REQUIRED)
find_program(NINJA ninja REQUIRED)
set(vkd3d "${CMAKE_CURRENT_BINARY_DIR}/vkd3d")
set(vkd3d_library "${vkd3d}/build/libs/d3d12core/libvkd3d-proton-d3d12core.so")
set(vkd3d_patch "${CMAKE_CURRENT_LIST_DIR}/d3d12.patch")
set(vkd3d_copies)
foreach(part include khronos libs programs subprojects)
    list(APPEND vkd3d_copies COMMAND ${CMAKE_COMMAND} -E copy_directory "${VKD3D_PROTON}/${part}" "${vkd3d}/source/${part}")
endforeach()
add_custom_command(OUTPUT "${vkd3d_library}" "${vkd3d}/build/include/vkd3d_d3d12.h"
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${vkd3d}"
    ${vkd3d_copies}
    COMMAND ${CMAKE_COMMAND} -E copy "${VKD3D_PROTON}/meson.build" "${VKD3D_PROTON}/meson_options.txt" "${VKD3D_PROTON}/vkd3d_build.h.in"
        "${VKD3D_PROTON}/vkd3d_version.h.in" "${vkd3d}/source"
    COMMAND "${PATCH}" --batch --fuzz=0 -p1 -d "${vkd3d}/source" -i "${vkd3d_patch}"
    COMMAND "${MESON}" setup --buildtype release "${vkd3d}/build" "${vkd3d}/source"
    COMMAND "${NINJA}" -j6 -C "${vkd3d}/build"
    DEPENDS "${vkd3d_patch}" USES_TERMINAL VERBATIM)
add_custom_target(xess_vkd3d DEPENDS "${vkd3d_library}")

# Intel's headers include Microsoft's. These lead to vkd3d-proton's instead.
foreach(header d3d12 dxgi dxgi1_5)
    file(CONFIGURE OUTPUT "${vkd3d}-headers/${header}.h" CONTENT "#include <vkd3d_${header}.h>\n")
endforeach()
add_dependencies(sotr_xess xess_vkd3d)
target_sources(sotr_xess PRIVATE ${CMAKE_CURRENT_LIST_DIR}/d3d12.cpp ${CMAKE_CURRENT_LIST_DIR}/dxgi.cpp ${CMAKE_CURRENT_LIST_DIR}/frame_generation.cpp)
target_include_directories(sotr_xess SYSTEM PUBLIC "${VOLK_DIR}" "${vkd3d}-headers" "${vkd3d}/build/include" "${vkd3d}/source/include" "${XESS_SDK}/inc")
target_compile_definitions(sotr_xess PUBLIC VK_NO_PROTOTYPES)
target_link_libraries(sotr_xess PUBLIC ${CMAKE_DL_LIBS})

if(BUILD_TESTING)
    add_library(xess_test_volk STATIC "${VOLK_DIR}/volk.c")
    add_executable(test_xess_d3d12 ${CMAKE_CURRENT_LIST_DIR}/tests/d3d12.cpp)
    target_link_libraries(test_xess_d3d12 PRIVATE sotr_xess xess_test_volk)
    add_test(NAME xess_d3d12 COMMAND test_xess_d3d12 "${vkd3d_library}")
    set_tests_properties(xess_d3d12 PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(xess_generate ${CMAKE_CURRENT_LIST_DIR}/tools/generate.cpp)
    target_link_libraries(xess_generate PRIVATE sotr_xess xess_test_volk)
    add_test(NAME xess_generate COMMAND xess_generate "${XESS_SDK}/bin" "${vkd3d_library}")
    set_tests_properties(xess_generate PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

# Frame Generation, and D3D12 for the DLLs that know nothing else: vkd3d-proton as a native library of its own,
# which has to lie beside the layer.
set(VKD3D_PROTON "${CMAKE_CURRENT_LIST_DIR}/../../vkd3d-proton" CACHE PATH "vkd3d-proton source tree, see build-vkd3d.sh")
if(NOT EXISTS "${VKD3D_PROTON}/subprojects/dxil-spirv/meson.build")
    message(STATUS "No vkd3d-proton at ${VKD3D_PROTON}: building without XeSS Frame Generation")
    return()
endif()
# Looked for here only so that a missing one shows now and not in the middle of the build.
find_program(MESON meson REQUIRED)
find_program(WIDL NAMES widl widl-stable x86_64-w64-mingw32-widl REQUIRED)
set(vkd3d "${CMAKE_CURRENT_BINARY_DIR}/vkd3d")
set(vkd3d_library "${vkd3d}/libvkd3d-proton-d3d12core.so")
add_custom_command(OUTPUT "${vkd3d_library}"
    COMMAND "${CMAKE_CURRENT_LIST_DIR}/build-vkd3d.sh" "${vkd3d}" "${VKD3D_PROTON}"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/build-vkd3d.sh" "${CMAKE_CURRENT_LIST_DIR}/d3d12.patch" USES_TERMINAL VERBATIM)
add_custom_target(xess_vkd3d DEPENDS "${vkd3d_library}")

# Intel's headers include Microsoft's. These lead to vkd3d-proton's instead.
foreach(header d3d12 dxgi dxgi1_5)
    file(CONFIGURE OUTPUT "${vkd3d}-headers/${header}.h" CONTENT "#include <vkd3d_${header}.h>\n")
endforeach()
add_dependencies(sotr_xess xess_vkd3d)
target_sources(sotr_xess PRIVATE ${CMAKE_CURRENT_LIST_DIR}/d3d12.cpp ${CMAKE_CURRENT_LIST_DIR}/dxgi.cpp ${CMAKE_CURRENT_LIST_DIR}/frame_generation.cpp)
target_include_directories(sotr_xess SYSTEM PUBLIC "${VOLK_DIR}" "${vkd3d}-headers" "${vkd3d}/include" "${XESS_SDK}/inc")
target_compile_definitions(sotr_xess PUBLIC VK_NO_PROTOTYPES)
target_link_libraries(sotr_xess PUBLIC ${CMAKE_DL_LIBS})

if(BUILD_TESTING)
    add_library(xess_test_volk STATIC "${VOLK_DIR}/volk.c")
    add_executable(test_xess_d3d12 ${CMAKE_CURRENT_LIST_DIR}/tests/d3d12.cpp)
    target_link_libraries(test_xess_d3d12 PRIVATE sotr_xess xess_test_volk)
    add_test(NAME xess_d3d12 COMMAND test_xess_d3d12 "${vkd3d_library}")
    set_tests_properties(xess_d3d12 PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_xess_unavailable ${CMAKE_CURRENT_LIST_DIR}/tests/unavailable.cpp)
    target_link_libraries(test_xess_unavailable PRIVATE sotr_xess xess_test_volk)
    add_test(NAME xess_unavailable COMMAND test_xess_unavailable "${vkd3d_library}")

    find_program(GLSLANG glslangValidator REQUIRED)
    set(spirv "${CMAKE_CURRENT_BINARY_DIR}/xess_generate_shaders")
    file(MAKE_DIRECTORY "${spirv}")
    set(headers)
    foreach(pass picture:tools/scene scene:tools/scene halfway:../halfway)
        string(REPLACE ":" ";" pass ${pass})
        list(GET pass 0 name)
        list(GET pass 1 source)
        string(TOUPPER ${name} define)
        set(source "${CMAKE_CURRENT_LIST_DIR}/${source}.comp")
        add_custom_command(OUTPUT "${spirv}/${name}.comp.h"
            COMMAND "${GLSLANG}" -V --quiet --target-env vulkan1.3 -D${define} --vn ${name} -o "${spirv}/${name}.comp.h" "${source}"
            DEPENDS "${source}" VERBATIM)
        list(APPEND headers "${spirv}/${name}.comp.h")
    endforeach()
    set(layer ${CMAKE_CURRENT_LIST_DIR}/..)
    add_executable(xess_generate ${CMAKE_CURRENT_LIST_DIR}/tools/generate.cpp ${layer}/halfway.cpp ${layer}/memory.cpp ${layer}/completion.cpp ${headers})
    target_include_directories(xess_generate PRIVATE "${spirv}")
    target_link_libraries(xess_generate PRIVATE sotr_xess xess_test_volk)
    add_test(NAME xess_generate COMMAND xess_generate "${XESS_SDK}/bin" "${vkd3d_library}")
    set_tests_properties(xess_generate PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

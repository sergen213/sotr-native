# Super Resolution, and Vulkan as the DLLs see it.
# Apart from the host, whose own tests have no Vulkan. Link both: objects do not travel through a library.
add_library(xess_sr STATIC ${CMAKE_CURRENT_LIST_DIR}/vulkan_abi.cpp ${CMAKE_CURRENT_LIST_DIR}/root_signature.cpp ${CMAKE_CURRENT_LIST_DIR}/super_resolution.cpp)
target_include_directories(xess_sr SYSTEM PUBLIC "${VOLK_DIR}" PRIVATE "${XESS_SDK}/inc")
target_compile_definitions(xess_sr PUBLIC VK_NO_PROTOTYPES)
target_compile_options(xess_sr PRIVATE -Wall -Wextra -Wno-missing-field-initializers)

if(BUILD_TESTING)
    add_executable(test_xess_vulkan_abi ${CMAKE_CURRENT_LIST_DIR}/tests/vulkan_abi.cpp)
    target_link_libraries(test_xess_vulkan_abi PRIVATE xess_sr)
    add_test(NAME xess_vulkan_abi COMMAND test_xess_vulkan_abi)
    add_executable(test_xess_root_signature ${CMAKE_CURRENT_LIST_DIR}/tests/root_signature.cpp)
    target_link_libraries(test_xess_root_signature PRIVATE xess_sr)
    add_test(NAME xess_root_signature COMMAND test_xess_root_signature)

    find_program(GLSLANG glslangValidator REQUIRED)
    set(spirv "${CMAKE_CURRENT_BINARY_DIR}/xess_tools")
    file(MAKE_DIRECTORY "${spirv}")
    set(headers)
    foreach(pass scene:scene reference:scene bilinear:resolve temporal:resolve display:resolve)
        string(REPLACE ":" ";" pass ${pass})
        list(GET pass 0 name)
        list(GET pass 1 source)
        string(TOUPPER ${name} define)
        set(source "${CMAKE_CURRENT_LIST_DIR}/tools/${source}.comp")
        add_custom_command(OUTPUT "${spirv}/${name}.h"
            COMMAND "${GLSLANG}" -V --quiet --target-env vulkan1.3 -D${define} --vn ${name}_spv -o "${spirv}/${name}.h" "${source}"
            DEPENDS "${source}" VERBATIM)
        list(APPEND headers "${spirv}/${name}.h")
    endforeach()
    add_executable(xess_upscale ${CMAKE_CURRENT_LIST_DIR}/tools/upscale.cpp ${headers} "${VOLK_DIR}/volk.c")
    target_include_directories(xess_upscale PRIVATE "${spirv}")
    target_compile_options(xess_upscale PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-missing-field-initializers>)
    target_compile_definitions(xess_upscale PRIVATE XESS_DLLS="${XESS_SDK}/bin")
    target_link_libraries(xess_upscale PRIVATE xess_sr sotr_xess ${CMAKE_DL_LIBS})
    # Needs a Vulkan device, but neither Intel's DLLs nor the loader. Skipped without one.
    add_test(NAME xess_test_scene COMMAND xess_upscale --check)
    # The same with Intel's DLL. Skipped without it.
    add_test(NAME xess_super_resolution COMMAND xess_upscale --check --upscaler xess)
    add_test(NAME xess_lives COMMAND xess_upscale --lives)
    set_tests_properties(xess_test_scene xess_super_resolution xess_lives PROPERTIES SKIP_RETURN_CODE 77)
endif()

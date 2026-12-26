# Super Resolution, and Vulkan as the DLLs see it.
add_library(xess_sr STATIC vulkan_abi.cpp)
target_include_directories(xess_sr SYSTEM PUBLIC "${VOLK_DIR}")
target_compile_definitions(xess_sr PUBLIC VK_NO_PROTOTYPES)
target_compile_options(xess_sr PRIVATE -Wall -Wextra -Wno-missing-field-initializers)

if(BUILD_TESTING)
    add_executable(test_xess_vulkan_abi tests/vulkan_abi.cpp)
    target_link_libraries(test_xess_vulkan_abi PRIVATE xess_sr)
    add_test(NAME xess_vulkan_abi COMMAND test_xess_vulkan_abi)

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
    add_executable(xess_upscale tools/upscale.cpp ${headers} "${VOLK_DIR}/volk.c")
    target_include_directories(xess_upscale PRIVATE "${spirv}")
    target_compile_options(xess_upscale PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-missing-field-initializers>)
    target_link_libraries(xess_upscale PRIVATE xess_sr ${CMAKE_DL_LIBS})
    # Needs a Vulkan device, but neither Intel's DLLs nor the loader. Skipped without one.
    add_test(NAME xess_test_scene COMMAND xess_upscale --check)
    set_tests_properties(xess_test_scene PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Every part adds its sources to this library. An object library, so that exceptions.cpp and streams.cpp
# replace the empty tables of host.cpp wherever they are linked.
find_package(Threads REQUIRED)
add_library(sotr_xess OBJECT)
foreach(source host win32 files crt stdio)
    target_sources(sotr_xess PRIVATE ${CMAKE_CURRENT_LIST_DIR}/${source}.cpp)
endforeach()
target_include_directories(sotr_xess PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_compile_options(sotr_xess PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
target_link_libraries(sotr_xess PUBLIC Threads::Threads)

# Prints the versions of Intel's DLLs.
add_executable(xess_versions EXCLUDE_FROM_ALL ${CMAKE_CURRENT_LIST_DIR}/tools/versions.cpp)
target_link_libraries(xess_versions PRIVATE sotr_xess)

if(BUILD_TESTING)
    set_target_properties(xess_versions PROPERTIES EXCLUDE_FROM_ALL OFF)
    add_test(NAME xess_versions COMMAND xess_versions ${XESS_SDK}/bin)
    set_tests_properties(xess_versions PROPERTIES SKIP_RETURN_CODE 77)
    # As the game gets it: inside a shared object.
    add_library(xess_layer MODULE)
    target_link_libraries(xess_layer PRIVATE sotr_xess)
    set_target_properties(xess_layer PROPERTIES LINKER_LANGUAGE CXX)
    target_link_options(xess_layer PRIVATE -Wl,-z,defs)
    add_test(NAME xess_exports COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DLAYER=$<TARGET_FILE:xess_layer> -P ${CMAKE_CURRENT_LIST_DIR}/tests/exports.cmake)
    set(here ${CMAKE_CURRENT_LIST_DIR}/tests)
    add_executable(test_xess_host ${here}/host.cpp)
    target_link_libraries(test_xess_host PRIVATE sotr_xess)
    add_executable(test_xess_windows ${here}/windows.cpp)
    target_link_libraries(test_xess_windows PRIVATE sotr_xess)
    add_test(NAME xess_windows COMMAND test_xess_windows)
    # Loads a small DLL of our own. Skipped without mingw-w64 to make it.
    find_program(MINGW_CC x86_64-w64-mingw32-gcc)
    find_program(MINGW_DLLTOOL x86_64-w64-mingw32-dlltool)
    if(MINGW_CC AND MINGW_DLLTOOL)
        set(dll ${CMAKE_CURRENT_BINARY_DIR}/xess_test.dll)
        add_custom_command(OUTPUT ${dll}
            COMMAND ${MINGW_DLLTOOL} -d ${here}/now.def -l now.lib
            COMMAND ${MINGW_DLLTOOL} -d ${here}/later.def -y later.lib
            COMMAND ${MINGW_CC} -O1 -ffreestanding -nostdlib -shared -Wl,-e,DllMain -Wl,--dynamicbase ${here}/dll.c now.lib later.lib -lgcc -o ${dll}
            DEPENDS ${here}/dll.c ${here}/now.def ${here}/later.def VERBATIM)
        add_custom_target(xess_test_dll ALL DEPENDS ${dll})
        add_dependencies(test_xess_host xess_test_dll)
    endif()
    add_test(NAME xess_host COMMAND test_xess_host ${dll})
    set_tests_properties(xess_host PROPERTIES SKIP_RETURN_CODE 77)
endif()

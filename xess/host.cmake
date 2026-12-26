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

if(BUILD_TESTING)
    set(here ${CMAKE_CURRENT_LIST_DIR}/tests)
    add_executable(test_xess_host ${here}/host.cpp)
    target_link_libraries(test_xess_host PRIVATE sotr_xess)
    add_executable(test_xess_windows ${here}/windows.cpp)
    target_link_libraries(test_xess_windows PRIVATE sotr_xess)
    add_test(NAME xess_windows COMMAND test_xess_windows)
    # Loads a small DLL of our own. Skipped without a compiler for one.
    find_program(CLANG_FOR_DLL clang)
    find_program(LINKER_FOR_DLL lld-link)
    find_program(DLLTOOL_FOR_DLL NAMES llvm-dlltool)
    if(CLANG_FOR_DLL AND LINKER_FOR_DLL AND DLLTOOL_FOR_DLL)
        set(dll ${CMAKE_CURRENT_BINARY_DIR}/xess_test.dll)
        foreach(part now later)
            add_custom_command(OUTPUT ${part}.lib COMMAND ${DLLTOOL_FOR_DLL} -m i386:x86-64 -d ${here}/${part}.def -l ${part}.lib DEPENDS ${here}/${part}.def)
        endforeach()
        add_custom_command(OUTPUT ${dll}
            COMMAND ${CLANG_FOR_DLL} --target=x86_64-pc-windows-msvc -O1 -ffreestanding -funwind-tables -fms-extensions -w -c ${here}/dll.c -o xess_test.obj
            COMMAND ${LINKER_FOR_DLL} /nologo /dll /nodefaultlib /entry:DllMain /include:_tls_used /delayload:later.dll /out:${dll} xess_test.obj now.lib later.lib
            DEPENDS ${here}/dll.c now.lib later.lib VERBATIM)
        add_custom_target(xess_test_dll ALL DEPENDS ${dll})
        add_dependencies(test_xess_host xess_test_dll)
    endif()
    add_test(NAME xess_host COMMAND test_xess_host ${dll})
    set_tests_properties(xess_host PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Exceptions and the C++ library of the hosted DLLs.
target_sources(sotr_xess PRIVATE ${CMAKE_CURRENT_LIST_DIR}/exceptions.cpp ${CMAKE_CURRENT_LIST_DIR}/streams.cpp ${CMAKE_CURRENT_LIST_DIR}/threads.cpp)

if(BUILD_TESTING)
    set(here ${CMAKE_CURRENT_LIST_DIR}/tests)
    find_program(CLANG_FOR_DLL clang)
    find_program(LINKER_FOR_DLL lld-link)
    find_program(DLLTOOL_FOR_DLL llvm-dlltool)
    if(CLANG_FOR_DLL AND LINKER_FOR_DLL AND DLLTOOL_FOR_DLL)
        set(flags --target=x86_64-pc-windows-msvc -ffreestanding -fms-extensions -mno-stack-arg-probe)
        set(cxxflags ${flags} -std=c++20 -fexceptions -fcxx-exceptions -fno-threadsafe-statics -Wall -Wno-microsoft -Wno-self-assign-overloaded -Wno-unused-private-field -Wno-undefined-var-template)
        foreach(list exceptions streams)
            add_custom_command(OUTPUT ${list}.lib COMMAND ${DLLTOOL_FOR_DLL} -m i386:x86-64 -d ${here}/${list}.def -l ${list}.lib
                DEPENDS ${here}/${list}.def VERBATIM)
        endforeach()
        add_custom_command(OUTPUT exceptions_frames.obj COMMAND ${CLANG_FOR_DLL} ${flags} -c ${here}/exceptions_frames.S -o exceptions_frames.obj
            DEPENDS ${here}/exceptions_frames.S VERBATIM)
    endif()

    # The scenarios run in a DLL and natively, and both must do the same. Skipped without a compiler for DLLs.
    function(test_with_dlls name libraries) # The rest: arguments in front of the DLLs.
        add_executable(test_xess_${name} ${here}/${name}.cpp ${here}/${name}_scenarios.cpp)
        target_link_libraries(test_xess_${name} PRIVATE sotr_xess)
        set(dlls)
        if(CLANG_FOR_DLL AND LINKER_FOR_DLL AND DLLTOOL_FOR_DLL)
            foreach(level 0 2) # Unoptimized code keeps everything in the frame, optimized code in registers.
                set(dll ${CMAKE_CURRENT_BINARY_DIR}/xess_${name}${level}.dll)
                add_custom_command(OUTPUT ${dll}
                    COMMAND ${CLANG_FOR_DLL} ${cxxflags} -O${level} -c ${here}/${name}_scenarios.cpp -o ${name}_scenarios${level}.obj
                    COMMAND ${CLANG_FOR_DLL} ${cxxflags} -O${level} -c ${here}/${name}_dll.cpp -o ${name}${level}.obj
                    COMMAND ${LINKER_FOR_DLL} /nologo /dll /nodefaultlib /noentry /out:${dll} ${name}_scenarios${level}.obj ${name}${level}.obj ${libraries}
                    DEPENDS ${here}/${name}_scenarios.cpp ${here}/${name}_dll.cpp ${here}/${name}_test.hpp ${here}/exceptions_test.hpp ${libraries} VERBATIM)
                list(APPEND dlls ${dll})
            endforeach()
            add_custom_target(xess_${name}_dlls ALL DEPENDS ${dlls})
            add_dependencies(test_xess_${name} xess_${name}_dlls)
        endif()
        add_test(NAME xess_${name} COMMAND test_xess_${name} ${ARGN} ${dlls})
        # Exceptions live on the real stack, which AddressSanitizer would otherwise replace by one on the heap.
        set_tests_properties(xess_${name} PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT ASAN_OPTIONS=detect_stack_use_after_return=0)
    endfunction()
    # Needs Intel's DLLs, but no graphics card. Skipped without them.
    add_executable(test_xess_calls ${here}/calls.cpp)
    target_link_libraries(test_xess_calls PRIVATE sotr_xess)
    add_test(NAME xess_calls COMMAND test_xess_calls ${XESS_SDK}/bin)
    set_tests_properties(xess_calls PROPERTIES SKIP_RETURN_CODE 77)
    test_with_dlls(exceptions "exceptions_frames.obj;exceptions.lib")
    test_with_dlls(streams "streams.lib;exceptions.lib" ${here}/streams.def)
endif()

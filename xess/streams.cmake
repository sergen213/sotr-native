# Exceptions and the C++ library of the hosted DLLs.
target_sources(sotr_xess PRIVATE ${CMAKE_CURRENT_LIST_DIR}/exceptions.cpp ${CMAKE_CURRENT_LIST_DIR}/streams.cpp ${CMAKE_CURRENT_LIST_DIR}/threads.cpp)

if(BUILD_TESTING)
    set(here ${CMAKE_CURRENT_LIST_DIR}/tests)
    # The scenarios run in a DLL and natively, and both must do the same. Skipped without a compiler for DLLs.
    add_executable(test_xess_exceptions ${here}/exceptions.cpp ${here}/exceptions_scenarios.cpp)
    target_link_libraries(test_xess_exceptions PRIVATE sotr_xess)
    set(dlls)
    find_program(CLANG_FOR_DLL clang)
    find_program(LINKER_FOR_DLL lld-link)
    find_program(DLLTOOL_FOR_DLL llvm-dlltool)
    if(CLANG_FOR_DLL AND LINKER_FOR_DLL AND DLLTOOL_FOR_DLL)
        set(flags --target=x86_64-pc-windows-msvc -ffreestanding -fms-extensions -mno-stack-arg-probe)
        set(cxxflags ${flags} -std=c++20 -fexceptions -fcxx-exceptions -fno-threadsafe-statics -Wall -Wno-microsoft -Wno-self-assign-overloaded -Wno-unused-private-field)
        add_custom_command(OUTPUT exceptions.lib exceptions_frames.obj
            COMMAND ${DLLTOOL_FOR_DLL} -m i386:x86-64 -d ${here}/exceptions.def -l exceptions.lib
            COMMAND ${CLANG_FOR_DLL} ${flags} -c ${here}/exceptions_frames.S -o exceptions_frames.obj
            DEPENDS ${here}/exceptions.def ${here}/exceptions_frames.S VERBATIM)
        foreach(level 0 2) # Unoptimized code keeps everything in the frame, optimized code in registers.
            set(dll ${CMAKE_CURRENT_BINARY_DIR}/xess_exceptions${level}.dll)
            add_custom_command(OUTPUT ${dll}
                COMMAND ${CLANG_FOR_DLL} ${cxxflags} -O${level} -c ${here}/exceptions_scenarios.cpp -o scenarios${level}.obj
                COMMAND ${CLANG_FOR_DLL} ${cxxflags} -O${level} -c ${here}/exceptions_dll.cpp -o exceptions${level}.obj
                COMMAND ${LINKER_FOR_DLL} /nologo /dll /nodefaultlib /noentry /out:${dll} scenarios${level}.obj exceptions${level}.obj exceptions_frames.obj exceptions.lib
                DEPENDS ${here}/exceptions_scenarios.cpp ${here}/exceptions_dll.cpp ${here}/exceptions_test.hpp exceptions.lib exceptions_frames.obj VERBATIM)
            list(APPEND dlls ${dll})
        endforeach()
        add_custom_target(xess_exceptions_dlls ALL DEPENDS ${dlls})
        add_dependencies(test_xess_exceptions xess_exceptions_dlls)
    endif()
    add_test(NAME xess_exceptions COMMAND test_xess_exceptions ${dlls})
    # Exceptions live on the real stack, which AddressSanitizer would otherwise replace by one on the heap.
    set_tests_properties(xess_exceptions PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT ASAN_OPTIONS=detect_stack_use_after_return=0)

    add_executable(test_xess_streams ${here}/streams.cpp)
    target_link_libraries(test_xess_streams PRIVATE sotr_xess)
    add_test(NAME xess_streams COMMAND test_xess_streams)
endif()

# Xe Low Latency. Only for D3D12, which comes with Frame Generation.
if(NOT TARGET xess_vkd3d)
    return()
endif()
target_sources(sotr_xess PRIVATE ${CMAKE_CURRENT_LIST_DIR}/latency.cpp)

if(BUILD_TESTING)
    add_executable(test_xess_no_latency ${CMAKE_CURRENT_LIST_DIR}/tests/latency.cpp)
    target_link_libraries(test_xess_no_latency PRIVATE sotr_xess xess_test_volk)
    add_test(NAME xess_no_latency COMMAND test_xess_no_latency)
    add_executable(xess_latency ${CMAKE_CURRENT_LIST_DIR}/tools/latency.cpp)
    target_compile_definitions(xess_latency PRIVATE XESS_DLLS="${XESS_SDK}/bin" VKD3D_CORE="${vkd3d_library}")
    target_link_libraries(xess_latency PRIVATE sotr_xess xess_test_volk)
    # The frame limiter and the markers, on a GPU and with Intel's DLL. Skipped without them.
    add_test(NAME xess_latency COMMAND xess_latency --check)
    set_tests_properties(xess_latency PROPERTIES SKIP_RETURN_CODE 77)
endif()

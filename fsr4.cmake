set(FSR4UP "${CMAKE_CURRENT_SOURCE_DIR}/../fsr4up-vk" CACHE PATH "Pinned fsr4up-vk source tree")
set(FSR4UP_AMD_DLL "${CMAKE_CURRENT_SOURCE_DIR}/../FidelityFX-SDK-2.4.0/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll"
    CACHE FILEPATH "AMD FSR SDK 2.4.0 Vulkan upscaler (build-time data only)")
if(NOT EXISTS "${FSR4UP}/src/fsr4up.cpp" OR NOT EXISTS "${FSR4UP_AMD_DLL}")
    message(FATAL_ERROR "Missing FSR 4 build inputs. Set -DFSR4UP and -DFSR4UP_AMD_DLL as described in README.md.")
endif()
find_program(PATCH patch REQUIRED)
enable_language(ASM)
set(gen "${CMAKE_CURRENT_BINARY_DIR}/fsr4")
set(tools "${FSR4UP}/tools")
set(provider "${FSR4UP}/src/fsr4up.cpp")
set(data "${FSR4UP}/data/model.json")
set(adapt "${CMAKE_CURRENT_SOURCE_DIR}/fsr4up.patch")
file(MAKE_DIRECTORY "${gen}/src" "${gen}/tools" "${gen}/data")
# Adapt a private copy, never the supplied SDK or dependency checkout. setup.py
# verifies AMD's DLL and model hashes before extracting the Vulkan shaders.
add_custom_command(OUTPUT "${gen}/assets.bin" "${gen}/assets_gen.h" "${gen}/src/fsr4up.cpp"
    COMMAND ${CMAKE_COMMAND} -E copy "${provider}" src/
    COMMAND ${CMAKE_COMMAND} -E copy "${tools}/setup.py" "${tools}/reflect.py" "${tools}/carve.py" tools/
    COMMAND ${CMAKE_COMMAND} -E copy "${data}" data/
    COMMAND "${PATCH}" --batch --fuzz=0 -p1 -i "${adapt}"
    COMMAND Python3::Interpreter -I tools/setup.py --dll "${FSR4UP_AMD_DLL}" --out .
    WORKING_DIRECTORY "${gen}"
    DEPENDS "${provider}" "${tools}/setup.py" "${tools}/reflect.py" "${tools}/carve.py" "${data}" "${adapt}" "${FSR4UP_AMD_DLL}"
    VERBATIM)

file(READ "${FSR4UP}/LICENSE" fsr4up_license)
file(READ "${FSR4UP}/THIRD_PARTY_NOTICES.md" amd_notice)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FSR4UP}/LICENSE" "${FSR4UP}/THIRD_PARTY_NOTICES.md")
file(GENERATE OUTPUT "${gen}/fsr4_notices.hpp" CONTENT
    "[[gnu::used]] constexpr char fsr4Notices[] = R\"MIT(${fsr4up_license}\n${amd_notice})MIT\";\n")

add_library(fsr4 STATIC fsr4.cpp "${FSR4UP}/src/assets.S" "${gen}/assets_gen.h")
set_source_files_properties("${FSR4UP}/src/assets.S" PROPERTIES OBJECT_DEPENDS "${gen}/assets.bin")
target_include_directories(fsr4 SYSTEM PRIVATE "${VOLK_DIR}" "${gen}" "${FSR4UP}/third_party/amd-fidelityfx-api")
target_compile_options(fsr4 PRIVATE $<$<COMPILE_LANGUAGE:ASM>:-Wa,-I${gen}>
    $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-missing-field-initializers;-ffp-contract=off>)

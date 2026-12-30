cmake_minimum_required(VERSION 3.22)
project(sotr_native VERSION 0.5.1 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
find_path(VOLK_DIR volk.c REQUIRED)
find_program(GLSLANG glslangValidator REQUIRED)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
include(fsr4.cmake)
set(YAMI "${CMAKE_CURRENT_SOURCE_DIR}/../etiyami" CACHE PATH "ETI Yami source tree with the FidelityFX SDK")
set(UNDERWORLD "${CMAKE_CURRENT_SOURCE_DIR}/../openunderworld" CACHE PATH "OpenUnderworld source for Anti-Lag and CORTAO")
set(BLOBS "" CACHE FILEPATH "Optional pre-generated ffx_shader_blobs.cpp; leave empty to build from ETI Yami shaders")
set(FFX "${YAMI}/third_party/fidelityfx-sdk")
set(CORTAO "${UNDERWORLD}/third_party/cortao")
set(CORTAO_TABLE "${CORTAO}/tables/occluder/24x24x16x16_R16_UINT.bin")
if(NOT EXISTS "${FFX}/yami/ffx_compat.h")
    message(FATAL_ERROR "FidelityFX SDK missing under ${YAMI}. Set -DYAMI=/path/to/etiyami.")
endif()
if(NOT EXISTS "${CORTAO_TABLE}" OR NOT EXISTS "${UNDERWORLD}/src/render/vk/AntiLag.hpp")
    message(FATAL_ERROR "CORTAO or Anti-Lag missing under ${UNDERWORLD}. Set -DUNDERWORLD=/path/to/openunderworld.")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CORTAO_TABLE} ${CORTAO}/LICENSE)
file(READ ${CORTAO_TABLE} table HEX)
string(REGEX REPLACE "(..)" "0x\\1," table "${table}")
file(READ ${CORTAO}/LICENSE notice)
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/cortao_table.h CONTENT
    "[[gnu::used]] constexpr char cortaoLicense[] = R\"MIT(${notice})MIT\";\nconstexpr unsigned char occluders[] = {${table}};\n")

set(embed "${YAMI}/tools/embed_fsr_shaders.py")
if(NOT EXISTS "${embed}")
    message(FATAL_ERROR "Missing ${embed}. Use a complete ETI Yami checkout.")
endif()
set(gpu "${FFX}/include/FidelityFX/gpu")
file(GLOB_RECURSE gpu_headers CONFIGURE_DEPENDS "${gpu}/*.h")
set(spirv_dir "${CMAKE_CURRENT_BINARY_DIR}/ffx")

# AMD's frame interpolation knows only the middle between two frames. Teach it other times in a private copy, never in
# the supplied SDK.
set(fsr3 "${CMAKE_CURRENT_BINARY_DIR}/fsr3")
set(adapt "${CMAKE_CURRENT_SOURCE_DIR}/fsr3.patch")
set(interpolation include/FidelityFX/host/ffx_frameinterpolation.h src/backends/vk/ffx_vk.cpp
    src/components/frameinterpolation/ffx_frameinterpolation.cpp src/components/frameinterpolation/ffx_frameinterpolation_private.h)
file(GLOB headers RELATIVE "${FFX}" CONFIGURE_DEPENDS "${gpu}/frameinterpolation/*.h")
list(APPEND interpolation ${headers})
set(copies)
foreach(file IN LISTS interpolation)
    list(APPEND copies COMMAND ${CMAKE_COMMAND} -E copy "${FFX}/${file}" "${file}")
    get_filename_component(folder "${fsr3}/${file}" DIRECTORY)
    file(MAKE_DIRECTORY "${folder}")
endforeach()
set(originals ${interpolation})
list(TRANSFORM originals PREPEND "${FFX}/")
list(TRANSFORM interpolation PREPEND "${fsr3}/")
add_custom_command(OUTPUT ${interpolation} ${copies}
    COMMAND "${PATCH}" --batch --fuzz=0 -p1 -i "${adapt}"
    WORKING_DIRECTORY "${fsr3}" DEPENDS ${originals} "${adapt}" VERBATIM)

function(ffx_shaders effect suffix)
    file(GLOB passes CONFIGURE_DEPENDS "${FFX}/src/backends/vk/shaders/${effect}/ffx_${effect}_*.glsl")
    foreach(source IN LISTS passes)
        get_filename_component(stem "${source}" NAME_WE)
        set(output "${spirv_dir}/${stem}${suffix}.spv")
        add_custom_command(OUTPUT "${output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${spirv_dir}"
            COMMAND "${GLSLANG}" -V --target-env vulkan1.2 -S comp -Os
                -DFFX_GPU=1 -DFFX_GLSL=1 -DFFX_HALF=0 ${ARGN}
                "-I${fsr3}/include/FidelityFX/gpu" "-I${gpu}" "-I${gpu}/${effect}" -o "${output}" "${source}"
            DEPENDS "${source}" ${gpu_headers} ${interpolation} VERBATIM)
        list(APPEND spirv_files "${output}")
    endforeach()
    set(spirv_files ${spirv_files} PARENT_SCOPE)
endfunction()
# Embeds spirv_files. `which` picks the effects with a Python expression, for the tool insists on all their shaders.
function(ffx_embed output which)
    add_custom_command(OUTPUT "${output}"
        COMMAND "${Python3_EXECUTABLE}" -B -c "import sys; sys.path.insert(0, sys.argv.pop(1)); import embed_fsr_shaders as e; e.EFFECTS = [x for x in e.EFFECTS if x[0] ${which} 'FFX_EFFECT_FRAMEINTERPOLATION']; e.main()"
            "${YAMI}/tools" --output "${output}" ${spirv_files}
        DEPENDS "${embed}" ${spirv_files} VERBATIM)
endfunction()

ffx_shaders(frameinterpolation ""
    -DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
    -DFFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
    -DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=1
    -DFFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS=0
    -DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH=0)
set(interpolation_blobs "${spirv_dir}/interpolation_blobs.cpp")
ffx_embed("${interpolation_blobs}" "==")
# temporal.cpp takes these instead of those in BLOBS.
set_source_files_properties("${interpolation_blobs}" PROPERTIES
    COMPILE_DEFINITIONS "ffxGetPermutationBlobByIndex=interpolationBlob;ffxIsWave64=interpolationWave64")

if(BLOBS)
    if(NOT EXISTS "${BLOBS}")
        message(FATAL_ERROR "No shader source at ${BLOBS}. Set -DBLOBS=/path/to/ffx_shader_blobs.cpp or use -UBLOBS to generate it.")
    endif()
else()
    set(spirv_files)
    # Match ETI Yami's capability clamp and the permutation names checked by embed_fsr_shaders.py.
    foreach(sharpen 0 1)
        foreach(hdr 0 1)
            ffx_shaders(fsr3upscaler ".h${hdr}s${sharpen}"
                -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=${hdr}
                -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=${sharpen}
                -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
                -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
                -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
                -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
                -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
                -DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0
                -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1
                -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0
                -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0)
        endforeach()
    endforeach()
    ffx_shaders(opticalflow "" -DFFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0)
    set(BLOBS "${spirv_dir}/ffx_shader_blobs.cpp")
    ffx_embed("${BLOBS}" "!=")
endif()
add_library(ffx STATIC
    ${FFX}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp
    ${FFX}/src/components/opticalflow/ffx_opticalflow.cpp
    ${FFX}/src/shared/ffx_assert.cpp ${FFX}/src/shared/ffx_message.cpp
    ${FFX}/src/shared/ffx_breadcrumbs_list.cpp ${FFX}/src/shared/ffx_object_management.cpp
    ${FFX}/yami/yami_ffx_vulkan.cpp ${interpolation} ${interpolation_blobs} ${BLOBS})
target_include_directories(ffx SYSTEM PUBLIC ${fsr3}/include ${FFX}/yami ${FFX}/include)
target_include_directories(ffx PRIVATE ${fsr3}/src/components ${FFX}/src/shared ${FFX}/src/backends/shared ${FFX}/src/components)
target_compile_options(ffx PRIVATE -include${FFX}/yami/ffx_compat.h -w)
set_source_files_properties("${fsr3}/src/backends/vk/ffx_vk.cpp" PROPERTIES
    COMPILE_OPTIONS "-include${CMAKE_CURRENT_SOURCE_DIR}/ffx_backend.hpp")
target_compile_definitions(ffx PUBLIC VK_NO_PROTOTYPES)
add_library(sotr MODULE layer.cpp intel.cpp menu.cpp settings.cpp memory.cpp halfway.cpp temporal.cpp present.cpp completion.cpp shadows.cpp scene.cpp casters.cpp culling.cpp latency.cpp cortao.cpp disk.cpp engine.cpp profile.cpp sun_mask.cpp residency.cpp world.cpp light.cpp probe_light.cpp ${VOLK_DIR}/volk.c)
target_link_libraries(sotr PRIVATE ffx fsr4 ${CMAKE_DL_LIBS})
target_include_directories(sotr PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${VOLK_DIR} ${UNDERWORLD}/src/render/vk)
target_compile_options(sotr PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
# Never unloaded: the input hook and the threads of hosted DLLs may still run in it.
target_link_options(sotr PRIVATE -Wl,-z,defs -Wl,-Bsymbolic -Wl,-z,nodelete)
set_target_properties(sotr PROPERTIES PREFIX "" OUTPUT_NAME sotr-native)
option(SOTR_BUILD_INSTALLER "Build the Qt installer and stage an AppDir instead of updating the local game" OFF)
if(NOT SOTR_BUILD_INSTALLER)
    set_target_properties(sotr PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()
function(shader source name)
    set(header ${CMAKE_CURRENT_BINARY_DIR}/${name}.comp.h)
    set(inputs ${source}.comp)
    if(source MATCHES "^cortao_")
        set(headers ${CORTAO}/src/shaders)
        list(APPEND inputs cortao_common.glsl ${headers}/CORTAOBase.h ${headers}/CORTAOPrepass.h ${headers}/CORTAOMainPass.h)
        list(APPEND ARGN -I${headers})
    endif()
    if(source MATCHES "^(local_trace|receiver_mesh)$")
        list(APPEND inputs receiver.glsl)
    endif()
    if(source MATCHES "^local_(trace|disk|gather)$")
        list(APPEND inputs cutouts.glsl local_rays.glsl)
    endif()
    if(source MATCHES "^shadow_(trace|refine|extra|gather)$")
        list(APPEND inputs cutouts.glsl shadow_rays.glsl shadow_receiver.glsl)
    endif()
    if(source MATCHES "^shadow_")
        list(APPEND inputs shadow_samples.glsl)
    endif()
    if(source MATCHES "^(light|world)_")
        list(APPEND inputs light.glsl light_cache.glsl light_probes.glsl light_rays.glsl light_signal.glsl world.glsl)
    endif()
    add_custom_command(OUTPUT ${header}
        COMMAND ${GLSLANG} -V --target-env vulkan1.2 ${ARGN} --vn ${name} -o ${header} ${CMAKE_CURRENT_SOURCE_DIR}/${source}.comp
        DEPENDS ${inputs} VERBATIM)
    target_sources(sotr PRIVATE ${header})
endfunction()
shader(prepare prepare_direct -DDIRECT_COLOR=1)
shader(present present_split -DSPLIT=1)
shader(present present_join -DJOIN=1)
shader(shadow_trace shadow_cutout -DCUTOUTS=1)
shader(local_trace local_cutout -DCUTOUTS=1)
shader(shadow_refine shadow_refine_cutout -DCUTOUTS=1)
shader(shadow_refine shadow_refine_list -DLISTS=1)
shader(shadow_refine shadow_refine_cutout_list -DLISTS=1 -DCUTOUTS=1)
shader(shadow_refine shadow_refine_tiles -DLISTS=1 -DTILES=1)
shader(shadow_refine shadow_refine_cutout_tiles -DLISTS=1 -DTILES=1 -DCUTOUTS=1)
shader(local_trace local_trace_list -DLISTS=1)
shader(local_trace local_cutout_list -DLISTS=1 -DCUTOUTS=1)
shader(local_trace local_overflow -DLISTS=1 -DOVERFLOW=1)
shader(local_trace local_overflow_cutout -DLISTS=1 -DOVERFLOW=1 -DCUTOUTS=1)
shader(shadow_gather shadow_gather_cutout -DCUTOUTS=1)
shader(local_gather local_gather_cutout -DCUTOUTS=1)
shader(shadow_extra shadow_extra_cutout -DCUTOUTS=1)
shader(local_disk local_disk_cutout -DCUTOUTS=1)
foreach(pass world_bounds world_gather world_keep light_trace light_mirror light_history light_blur light_resolve light_store)
    shader(${pass} ${pass}_flagged -DFLAGGED=1)
endforeach()
foreach(pass light_history light_blur)
    shader(${pass} ${pass}_mirror -DMIRROR=1)
    shader(${pass} ${pass}_mirror_flagged -DMIRROR=1 -DFLAGGED=1)
endforeach()
file(GLOB shaders CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.comp")
foreach(src IN LISTS shaders)
    get_filename_component(stem ${src} NAME_WE)
    shader(${stem} ${stem})
endforeach()

include(CTest)
# Intel XeSS from its own DLLs. Both libraries by name: the objects of one do not travel through the other.
add_subdirectory(xess)
target_link_libraries(sotr PRIVATE xess_sr sotr_xess)
if(NOT TARGET xess_vkd3d)
    message(FATAL_ERROR "vkd3d-proton missing at ${VKD3D_PROTON}. Set -DVKD3D_PROTON=/path/to/vkd3d-proton as described in README.md.")
endif()
if(BUILD_TESTING)
    add_executable(test_cadence tests/cadence.cpp)
    add_test(NAME frame_cadence COMMAND test_cadence)
    add_executable(test_frames tests/frames.cpp)
    add_test(NAME frame_queue COMMAND test_frames)
    # Puts stand-ins at the game's own addresses. Skipped when something else is there.
    find_package(Threads REQUIRED)
    add_executable(test_latency tests/latency.cpp latency.cpp)
    target_include_directories(test_latency PRIVATE ${VOLK_DIR} ${UNDERWORLD}/src/render/vk)
    target_compile_definitions(test_latency PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(test_latency PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    set_target_properties(test_latency PROPERTIES ENABLE_EXPORTS ON)
    add_test(NAME latency_pairing COMMAND test_latency)
    set_tests_properties(latency_pairing PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(test_sizing tests/sizing.cpp)
    add_test(NAME memory_sizing COMMAND test_sizing)
    find_package(Threads REQUIRED)
    add_executable(test_memory tests/memory.cpp memory.cpp ${VOLK_DIR}/volk.c)
    target_include_directories(test_memory PRIVATE ${VOLK_DIR})
    target_compile_definitions(test_memory PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(test_memory PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    add_test(NAME memory_lifetimes COMMAND test_memory)
    add_executable(test_completion tests/completion.cpp completion.cpp ${VOLK_DIR}/volk.c)
    target_include_directories(test_completion PRIVATE ${VOLK_DIR})
    target_compile_definitions(test_completion PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(test_completion PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME frame_completion COMMAND test_completion)
    add_executable(test_tracking tests/tracking.cpp)
    find_package(Threads REQUIRED)
    target_link_libraries(test_tracking PRIVATE Threads::Threads)
    add_test(NAME handle_tracking COMMAND test_tracking)
    add_executable(test_upscaler tests/upscaler.cpp settings.cpp)
    add_test(NAME upscaler_settings COMMAND test_upscaler)
    # The next two need any Vulkan device, also one on the CPU. Skipped without one.
    add_executable(test_present tests/present.cpp present.cpp halfway.cpp memory.cpp completion.cpp ${VOLK_DIR}/volk.c
        ${CMAKE_CURRENT_BINARY_DIR}/present.comp.h ${CMAKE_CURRENT_BINARY_DIR}/present_split.comp.h ${CMAKE_CURRENT_BINARY_DIR}/present_join.comp.h ${CMAKE_CURRENT_BINARY_DIR}/halfway.comp.h)
    target_include_directories(test_present PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${VOLK_DIR})
    target_compile_definitions(test_present PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(test_present PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    set_target_properties(test_present PROPERTIES ENABLE_EXPORTS ON) # present.cpp looks SDL up by name.
    add_test(NAME presentation COMMAND test_present)
    set_tests_properties(presentation PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL ON) # It measures time.
    add_executable(test_culling tests/culling.cpp culling.cpp memory.cpp completion.cpp ${VOLK_DIR}/volk.c ${CMAKE_CURRENT_BINARY_DIR}/caster_cull.comp.h)
    target_include_directories(test_culling PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${VOLK_DIR})
    target_compile_definitions(test_culling PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(test_culling PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    add_test(NAME caster_culling COMMAND test_culling)
    set_tests_properties(caster_culling PROPERTIES SKIP_RETURN_CODE 77)
    # FSR's generated images against the true ones.
    set(spirv "${CMAKE_CURRENT_BINARY_DIR}/generate")
    set(scene "${CMAKE_CURRENT_SOURCE_DIR}/xess/tools/scene.comp")
    file(MAKE_DIRECTORY "${spirv}")
    foreach(pass picture scene)
        string(TOUPPER ${pass} define)
        add_custom_command(OUTPUT "${spirv}/${pass}.h"
            COMMAND "${GLSLANG}" -V --quiet --target-env vulkan1.3 -D${define} --vn ${pass}_spv -o "${spirv}/${pass}.h" "${scene}"
            DEPENDS "${scene}" VERBATIM)
    endforeach()
    add_executable(test_generate tools/generate.cpp temporal.cpp ${VOLK_DIR}/volk.c "${spirv}/picture.h" "${spirv}/scene.h"
        ${CMAKE_CURRENT_BINARY_DIR}/prepare.comp.h ${CMAKE_CURRENT_BINARY_DIR}/prepare_direct.comp.h)
    target_include_directories(test_generate PRIVATE "${spirv}" ${CMAKE_CURRENT_BINARY_DIR} ${VOLK_DIR})
    target_compile_options(test_generate PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-missing-field-initializers>)
    target_link_libraries(test_generate PRIVATE ffx fsr4 xess_sr sotr_xess ${CMAKE_DL_LIBS} Threads::Threads)
    add_test(NAME fsr_generation COMMAND test_generate width=640 height=360 images=3)
    set_tests_properties(fsr_generation PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(SOTR_BUILD_INSTALLER)
    add_subdirectory(installer)
endif()

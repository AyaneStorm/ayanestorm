# AyaneStorm renderer library. It has no viewer or OpenGL dependency, so it also
# builds on its own: cmake -S indra/asrenderer -B <build dir>
# Inside the viewer tree it is reached through indra/cmake/ASRenderer.cmake.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(langs C CXX)
    if(APPLE)
        list(APPEND langs OBJCXX)
    endif()
    project(asrenderer LANGUAGES ${langs})
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(ASR_THIRD_PARTY ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
set(ASR_SHADER_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/shaders)
foreach(table asrFroth.rgba asrSmaaArea.rg asrSmaaSearch.r)
    configure_file(shaders/${table} ${ASR_SHADER_OUTPUT_DIR}/${table} COPYONLY)
endforeach()

# --- Portable code, built on every platform. ---------------------------------
find_package(Threads REQUIRED)
# Mesh simplification, one copy for the renderer, its tests and the viewer (llmeshoptimizer).
file(GLOB ASR_MESHOPTIMIZER_SOURCES ${ASR_THIRD_PARTY}/meshoptimizer/*.cpp)
add_library(asr_meshoptimizer STATIC ${ASR_MESHOPTIMIZER_SOURCES})
target_include_directories(asr_meshoptimizer PUBLIC ${ASR_THIRD_PARTY}/meshoptimizer)
add_library(asrenderer STATIC asratmosphere.cpp asrcullstats.cpp asrframegraph.cpp asrlights.cpp asrmemorybudget.cpp asrprobes.cpp asrrenderthread.cpp asrscene.cpp asrscenefile.cpp
    asrscenegraph.cpp asrscenestore.cpp asrscenestorememory.cpp asrsimplify.cpp asrjointpose.cpp asrtexturefeedback.cpp asrtexturequeue.cpp asruilist.cpp)
target_include_directories(asrenderer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(asrenderer PUBLIC Threads::Threads asr_meshoptimizer)

# Tracy in a viewer built with USE_TRACY: the same definitions as cmake/Tracy.cmake gives
# ll::tracy, whose client llcommon compiles (asrprofile.h). Standalone builds have no Tracy.
if(USE_TRACY AND DEFINED LIBS_PREBUILT_DIR)
    target_include_directories(asrenderer SYSTEM PRIVATE ${LIBS_PREBUILT_DIR}/include/tracy)
    target_compile_definitions(asrenderer PRIVATE TRACY_ENABLE=1 TRACY_ONLY_IPV4=1)
    if(USE_TRACY_ON_DEMAND)
        target_compile_definitions(asrenderer PRIVATE TRACY_ON_DEMAND=1)
    endif()
    if(USE_TRACY_LOCAL_ONLY)
        target_compile_definitions(asrenderer PRIVATE TRACY_NO_BROADCAST=1 TRACY_ONLY_LOCALHOST=1)
    endif()
endif()

# --- Graphics backend. Linux gets its surface code with the P8 Linux pass. ---
if(WIN32)
    target_sources(asrenderer PRIVATE asrdevicevulkan.cpp asrvma.cpp ${ASR_THIRD_PARTY}/volk/volk.c)
    target_include_directories(asrenderer PRIVATE
        ${ASR_THIRD_PARTY}/volk ${ASR_THIRD_PARTY}/vma ${ASR_THIRD_PARTY}/vulkan-headers/include)
    target_compile_definitions(asrenderer PRIVATE VK_USE_PLATFORM_WIN32_KHR ASR_HAS_DEVICE)
elseif(APPLE)
    target_sources(asrenderer PRIVATE asrdevicemetal.mm asrmousemac.mm)
    set_source_files_properties(asrdevicemetal.mm asrmousemac.mm PROPERTIES COMPILE_FLAGS -fobjc-arc)
    target_compile_definitions(asrenderer PRIVATE ASR_HAS_DEVICE)
    target_link_libraries(asrenderer PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Cocoa" "-framework GameController")
endif()

# --- Shader build step: one output per source, so editing a shader rebuilds
#     only that shader and no C++. ---------------------------------------------
find_program(ASR_GLSLANG NAMES glslang glslangValidator
    HINTS ${CMAKE_CURRENT_SOURCE_DIR}/../../.glslang/bin $ENV{VULKAN_SDK}/Bin $ENV{VULKAN_SDK}/bin
    REQUIRED)
message(STATUS "asrenderer: glslang is ${ASR_GLSLANG}")

if(APPLE)
    # Converts SPIR-V to Metal shaders with the vendored SPIRV-Cross.
    add_executable(asr_spirv2msl tools/asrspirv2msl.cpp
        ${ASR_THIRD_PARTY}/spirv-cross/spirv_cross.cpp
        ${ASR_THIRD_PARTY}/spirv-cross/spirv_cfg.cpp
        ${ASR_THIRD_PARTY}/spirv-cross/spirv_cross_parsed_ir.cpp
        ${ASR_THIRD_PARTY}/spirv-cross/spirv_parser.cpp
        ${ASR_THIRD_PARTY}/spirv-cross/spirv_glsl.cpp
        ${ASR_THIRD_PARTY}/spirv-cross/spirv_msl.cpp)
    target_include_directories(asr_spirv2msl PRIVATE ${ASR_THIRD_PARTY}/spirv-cross)
endif()

# Adds the build rules for one GLSL file. The stage comes from the file name:
# ...V.glsl is vertex, ...F.glsl fragment, ...C.glsl compute, ...M.glsl mesh. An optional
# third argument names a variant built from the same file under another name (its last letter
# still gives the stage), and any further ones are its defines.
function(asr_add_shader source outputs_var)
    get_filename_component(stem ${source} NAME_WE)
    set(defines)
    if(ARGC GREATER 2)
        set(stem ${ARGV2})
        foreach(define IN LISTS ARGN)
            if(NOT define STREQUAL ARGV2)
                list(APPEND defines -D${define})
            endif()
        endforeach()
    endif()
    string(REGEX MATCH ".$" suffix ${stem})
    if(suffix STREQUAL "V")
        set(stage vert)
    elseif(suffix STREQUAL "F")
        set(stage frag)
    elseif(suffix STREQUAL "C")
        set(stage comp)
    elseif(suffix STREQUAL "M")
        set(stage mesh)
    else()
        message(FATAL_ERROR "asrenderer: ${source} must end in V, F, C or M")
    endif()

    set(spv ${ASR_SHADER_OUTPUT_DIR}/${stem}.spv)
    # glslang lists what each shader includes: the lists below missed some, and a shader could
    # stay as it was when only an included file changed.
    set(deps ${CMAKE_CURRENT_BINARY_DIR}/${stem}.d)
    add_custom_command(OUTPUT ${spv}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${ASR_SHADER_OUTPUT_DIR}
        COMMAND ${ASR_GLSLANG} -V -g --target-env vulkan1.3 -S ${stage} ${defines} -I${CMAKE_CURRENT_SOURCE_DIR}/shaders --depfile ${deps} -o ${spv} ${source}
        DEPFILE ${deps}
        DEPENDS ${source} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneCommon.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneCounts.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneVisibilityVertex.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneVisibilityMesh.glsl VERBATIM)
    set(result ${spv})

    if(APPLE)
        set(msl ${ASR_SHADER_OUTPUT_DIR}/${stem}.metal)
        set(lib ${ASR_SHADER_OUTPUT_DIR}/${stem}.metallib)
        add_custom_command(OUTPUT ${msl}
            COMMAND asr_spirv2msl ${spv} ${msl}
            DEPENDS ${spv} asr_spirv2msl VERBATIM)
        add_custom_command(OUTPUT ${lib}
            COMMAND xcrun metal -std=metal3.0 -fpreserve-invariance -o ${lib} ${msl}
            DEPENDS ${msl} VERBATIM)
        list(APPEND result ${lib})
    endif()

    set(${outputs_var} ${${outputs_var}} ${result} PARENT_SCOPE)
endfunction()

set(ASR_SHADER_OUTPUTS)
set(ASR_MACOIT_COLOR asrSceneMacOITColorF asrSceneMacOITWaterF)
foreach(shader asrTestTriangleV asrTestTriangleF asrUIV asrUIF asrSceneCullC asrScenePyramidC asrSceneVisibilityV
        asrSceneVisibilityF asrSceneMaskedV asrSceneMaskedF asrSceneClassifyC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC asrSceneCompositeV asrSceneCompositeF asrSceneSkinC
        asrSceneMacOITV asrSceneMacOITLitV asrSceneMacOITKeysF asrSceneMacOITTailF ${ASR_MACOIT_COLOR} asrSceneMacOITResolveC asrSceneMacOITClearC
        asrOverlayV asrOverlayMaskF asrOverlayHudF asrOverlayOutlineF asrOverlayDepthF asrWaterExclusionV asrWaterExclusionF asrWaterWakeC asrWaterImpactC
        asrTextureMipC asrEncodeBC1C asrEncodeBC45C asrEncodeBC7C
        asrAtmosphereTransmittanceC asrAtmosphereMultiscatterC asrAtmosphereSkyViewC asrAtmosphereAerialC asrAtmosphereExposureC asrCloudShadeC
        asrSkyStarsV asrSkyStarsF asrSceneBloomC
        asrShadowFitC asrShadowV asrShadowMaskedV asrShadowMaskedF asrShadowShiftV asrShadowShiftF asrShadowReceiversC asrShadowDemandC
        asrContactSetupC asrContactShadowsC asrSunShadowBlurC asrAmbientOcclusionC asrWaterC
        asrProbeCullC asrProbeV asrProbeF asrProbeLightC asrLightTilesC)
    asr_add_shader(${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader}.glsl ASR_SHADER_OUTPUTS)
endforeach()
# Mesh-shader visibility (asrSceneVisibilityMesh.glsl): one workgroup per cluster, each listed
# vertex transformed once. The camera fragments read the triangle per primitive there.
set(ASR_MESH_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneVisibilityMesh.glsl)
asr_add_shader(${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrMeshArgumentsC.glsl ASR_SHADER_OUTPUTS)
asr_add_shader(${ASR_MESH_SOURCE} ASR_SHADER_OUTPUTS asrSceneVisibilityM)
asr_add_shader(${ASR_MESH_SOURCE} ASR_SHADER_OUTPUTS asrSceneMaskedM MASKED)
asr_add_shader(${ASR_MESH_SOURCE} ASR_SHADER_OUTPUTS asrShadowM SHADOW)
asr_add_shader(${ASR_MESH_SOURCE} ASR_SHADER_OUTPUTS asrShadowMaskedM SHADOW MASKED)
asr_add_shader(${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneVisibilityF.glsl ASR_SHADER_OUTPUTS asrSceneVisibilityMeshF MESH)
asr_add_shader(${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneMaskedF.glsl ASR_SHADER_OUTPUTS asrSceneMaskedMeshF MESH)
foreach(shader asrMeshArgumentsC asrSceneVisibilityM asrSceneMaskedM asrShadowM asrShadowMaskedM)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneCounts.glsl)
endforeach()
# Antialiasing: one source, a program per step (asrantialias.h).
set(ASR_ANTIALIAS_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrAntialias.glsl)
asr_add_shader(${ASR_ANTIALIAS_SOURCE} ASR_SHADER_OUTPUTS asrAntialiasToneC AA_TONE)
asr_add_shader(${ASR_ANTIALIAS_SOURCE} ASR_SHADER_OUTPUTS asrAntialiasToneCopyC AA_TONE AA_COPY)
asr_add_shader(${ASR_ANTIALIAS_SOURCE} ASR_SHADER_OUTPUTS asrAntialiasEdgesC AA_EDGES)
asr_add_shader(${ASR_ANTIALIAS_SOURCE} ASR_SHADER_OUTPUTS asrAntialiasWeightsC AA_WEIGHTS)
asr_add_shader(${ASR_ANTIALIAS_SOURCE} ASR_SHADER_OUTPUTS asrAntialiasBlendC AA_BLEND)
# The contact shadow pass's two programs share its work list; the resolve, its range.
foreach(shader asrContactSetupC asrContactShadowsC asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrContactShadows.glsl)
endforeach()
# Reflection probes: made by their own passes, read by all surface shading.
foreach(shader asrProbeCullC asrProbeV asrProbeLightC asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC ${ASR_MACOIT_COLOR})
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrProbes.glsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrProbeLighting.glsl)
endforeach()
# Local lights: binned by their pass, read by all surface shading.
foreach(shader asrLightTilesC asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC ${ASR_MACOIT_COLOR})
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrLights.glsl)
endforeach()
add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/asrProbeLightC.spv APPEND
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneLighting.glsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrAtmosphere.glsl)
foreach(shader asrSceneCullC asrProbeCullC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneCounts.glsl)
endforeach()
# The texture encoders share their block loading and line fitting.
foreach(shader asrTextureMipC asrEncodeBC1C asrEncodeBC45C asrEncodeBC7C)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrEncodeCommon.glsl)
endforeach()
# These fragment programs include the Mac OIT implementation as well as the common types.
foreach(shader asrSceneMacOITKeysF asrSceneMacOITTailF ${ASR_MACOIT_COLOR})
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneMacOIT.glsl)
endforeach()
# Both vertex programs are the same body, with or without lighting inputs.
foreach(shader asrSceneMacOITV asrSceneMacOITLitV)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneMacOITVertex.glsl)
endforeach()
add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/asrSceneSkinC.spv APPEND
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneJointPose.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneSkinAudit.glsl)
foreach(shader asrSceneSkinC asrSceneCullC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneSkinDemand.glsl)
endforeach()
# A shadow view's window: the fit pass places it, the static layout puts back what an update left out.
foreach(shader asrShadowFitC asrSceneCullC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrShadowPlace.glsl)
endforeach()
# The resolve's kinds share one body; the water pass uses its lighting.
foreach(shader asrSceneClassifyC asrWaterC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrScenePixelKind.glsl)
endforeach()
add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/asrSceneMacOITWaterF.spv APPEND
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrWaterShared.glsl)
add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/asrWaterC.spv APPEND
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrWater.glsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrWaterShared.glsl)
add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/asrWaterImpactC.spv APPEND
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneCounts.glsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrWaterShared.glsl)
foreach(shader asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneResolve.glsl)
endforeach()
# Surface shading, shared by the resolve and Mac OIT's colour pass.
foreach(shader asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC ${ASR_MACOIT_COLOR})
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSceneLighting.glsl)
endforeach()
# The sky's tables, the resolve and Mac OIT's passes (through asrSceneMacOIT.glsl) share the atmosphere functions.
foreach(shader asrAtmosphereTransmittanceC asrAtmosphereMultiscatterC asrAtmosphereSkyViewC asrAtmosphereAerialC asrAtmosphereExposureC asrCloudShadeC
        asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC asrSceneMacOITKeysF asrSceneMacOITTailF ${ASR_MACOIT_COLOR}
        asrSkyStarsV asrSkyStarsF asrWaterC asrWaterWakeC asrWaterImpactC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrAtmosphere.glsl)
endforeach()
# EEP's 2D clouds: the background and the stars they hide.
foreach(shader asrCloudShadeC asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC asrSkyStarsV)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrSkyClouds.glsl)
endforeach()
# Sun and moon shadows: the resolve and Mac OIT's passes (through asrSceneMacOIT.glsl) read them.
foreach(shader asrWaterC asrSceneResolveSkyC asrSceneResolveSurfaceC asrSceneResolveTerrainC asrSunShadowSurfaceC asrSunShadowTerrainC asrSceneMacOITKeysF asrSceneMacOITTailF ${ASR_MACOIT_COLOR})
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrShadow.glsl)
endforeach()
# Shadow casters with holes: their alpha test.
foreach(shader asrShadowMaskedF)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrShadowAlpha.glsl)
endforeach()
# Bloom's atlas layout and filtered reads.
foreach(shader asrSceneBloomC asrSceneCompositeF asrAntialiasToneC asrAntialiasToneCopyC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrBloom.glsl)
endforeach()
# Light to display values, by the antialiasing pass or else the composite.
foreach(shader asrSceneCompositeF asrAntialiasToneC asrAntialiasToneCopyC)
    add_custom_command(OUTPUT ${ASR_SHADER_OUTPUT_DIR}/${shader}.spv APPEND
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/asrDisplay.glsl)
endforeach()
add_custom_target(asrenderer_shaders ALL DEPENDS ${ASR_SHADER_OUTPUTS})

# --- Standalone test program: its builds never link the viewer. It is left out
#     of viewer builds, which do not need it. --------------------------------
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_subdirectory(test)
endif()

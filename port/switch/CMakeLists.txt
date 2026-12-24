cmake_minimum_required(VERSION 3.25)
project(rekanged LANGUAGES C CXX ASM)

# ReKANGED for the Nintendo Switch: True Crime: Streets of LA (Xbox, recompiled x86 -> AArch64). The game itself is not
# part of the NRO: default.xbe and Data are read from sdmc:/switch/rekanged/game.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(REKANGED_SWITCH_VULKAN "Vulkan renderer (NVK); OFF builds one that draws nothing" ON)
option(REKANGED_EN_DISC "The English disc (config/game_en.toml) instead of the PAL five language one" OFF)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(XBE_SDK_DIR "${REPO_ROOT}/sdk")

if(REKANGED_EN_DISC)
    set(GAME_CONFIG "${REPO_ROOT}/config/game_en.toml")
else()
    set(GAME_CONFIG "${REPO_ROOT}/config/game.toml")
endif()
file(STRINGS "${GAME_CONFIG}" CONFIG_LINES REGEX "^(partitions|path|out) *=")
foreach(line IN LISTS CONFIG_LINES)
    if(line MATCHES "^([a-z]+) *= *\"?([^\"]*)\"?")
        set(CONFIG_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
endforeach()
string(STRIP "${CONFIG_partitions}" CONFIG_partitions)
set(GEN_DIR "${REPO_ROOT}/${CONFIG_out}")
set(GAME_XBE "${REPO_ROOT}/${CONFIG_path}")

if(NOT EXISTS "${GEN_DIR}/x86_func_mapping.cpp")
    message(FATAL_ERROR "Generated code missing in ${GEN_DIR}. Run xbe_recomp first (port/switch/README.md).")
endif()
if(NOT EXISTS "${GAME_XBE}")
    message(FATAL_ERROR "${GAME_XBE} is missing.")
endif()
# the NRO checks that it is given the executable its code was made from
file(SHA1 "${GAME_XBE}" GAME_XBE_SHA1)

set(GEN_SOURCES "${GEN_DIR}/x86_func_mapping.cpp")
math(EXPR LAST_PART "${CONFIG_partitions} - 1")
foreach(i RANGE ${LAST_PART})
    list(APPEND GEN_SOURCES "${GEN_DIR}/x86_recomp.${i}.cpp")
endforeach()

# The recompiled game code: one object library, so the -w and X86_GAME_CODE settings stay off the runtime.
add_library(game_code OBJECT ${GEN_SOURCES})
target_include_directories(game_code PRIVATE "${XBE_SDK_DIR}/runtime" "${GEN_DIR}")
target_compile_definitions(game_code PRIVATE X86_GAME_CODE)
target_compile_options(game_code PRIVATE
    -O2
    -w
    -fno-math-errno
    -fno-strict-aliasing
    -fexceptions
    -frtti
)

set(RUNTIME_SOURCES
    "${XBE_SDK_DIR}/runtime/core/log.cpp"
    "${XBE_SDK_DIR}/runtime/cpu/dispatch.cpp"
    "${XBE_SDK_DIR}/runtime/cpu/fibers.cpp"
    "${XBE_SDK_DIR}/runtime/cpu/fiber_switch_arm64.S"
    "${XBE_SDK_DIR}/runtime/kernel/boot.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/crypto.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/disc.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/files.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/memory.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/objects.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/ordinals.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/rtl.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/threads.cpp"
    "${XBE_SDK_DIR}/runtime/kernel/xboxkrnl.cpp"
    "${XBE_SDK_DIR}/runtime/gpu/render_thread.cpp"
    "${XBE_SDK_DIR}/runtime/gpu/shaders.cpp"
    "${XBE_SDK_DIR}/runtime/gpu/texture.cpp"
    "${XBE_SDK_DIR}/runtime/gpu/vertex.cpp"
    "${XBE_SDK_DIR}/runtime/xdk/bink.cpp"
    "${XBE_SDK_DIR}/runtime/xdk/crt_math.cpp"
    "${XBE_SDK_DIR}/runtime/xdk/d3d8.cpp"
    "${XBE_SDK_DIR}/runtime/xdk/dsound.cpp"
    "${XBE_SDK_DIR}/runtime/xdk/dsp_image.cpp"
    "${XBE_SDK_DIR}/runtime/xdk/xapi.cpp"
    "${REPO_ROOT}/src/game/hooks.cpp"
)

set(PORT_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_platform.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_app.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_game_info.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_input.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_audio.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_adpf.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/switch_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/xnet_stub.cpp"
)

# gpu::CreateBackend comes from exactly one of the two
if(REKANGED_SWITCH_VULKAN)
    list(APPEND PORT_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/switch_vk_context.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/switch_glslang.cpp"
        "${REPO_ROOT}/port/vulkan/vk_shaders.cpp"
        "${REPO_ROOT}/port/vulkan/vk_upscaler.cpp"
        "${REPO_ROOT}/port/vulkan/vk_tex_neon.cpp"
        "${REPO_ROOT}/port/vulkan/vk_backend.cpp"
    )
else()
    list(APPEND PORT_SOURCES "${REPO_ROOT}/port/vulkan/headless_backend.cpp")
endif()

# The same settings.toml is embedded in the NRO and written to the SD card on the first run.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/settings.toml")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/settings.toml" REKANGED_SETTINGS_DEFAULT)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/settings_default.h.in" "${CMAKE_CURRENT_BINARY_DIR}/settings_default.h" @ONLY)

add_executable(rekanged $<TARGET_OBJECTS:game_code> ${RUNTIME_SOURCES} ${PORT_SOURCES})

target_include_directories(rekanged PRIVATE
    "${REPO_ROOT}/src"
    "${XBE_SDK_DIR}/runtime"
    "${GEN_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${REPO_ROOT}/port/vulkan"
)
target_compile_options(rekanged PRIVATE
    -O2
    -fno-strict-aliasing
    -fexceptions
    -frtti
    # newlib lacks some POSIX calls the shared runtime makes; the declarations reach every C/C++ source this way.
    "$<$<COMPILE_LANGUAGE:C,CXX>:-include>"
    "$<$<COMPILE_LANGUAGE:C,CXX>:${CMAKE_CURRENT_SOURCE_DIR}/switch_compat.h>"
)
target_compile_definitions(rekanged PRIVATE __SWITCH__ REKANGED_XBE_SHA1="${GAME_XBE_SHA1}")
if(REKANGED_EN_DISC)
    target_compile_definitions(rekanged PRIVATE TC_EN_DISC=1)
endif()

# switch_platform.cpp wraps libnx's thread creation to reap detached pthreads; the flags make the __wrap_ hooks take.
target_link_options(rekanged PRIVATE
    -Wl,--wrap=threadCreate
    -Wl,--wrap=threadClose
)

if(REKANGED_SWITCH_VULKAN)
    set(REKANGED_NVK_SDK "${REPO_ROOT}/third_party/nvk" CACHE PATH "mesa-switch NVK: lib/libvulkan.a and include/")
    set(REKANGED_GLSLANG "${REPO_ROOT}/third_party/glslang" CACHE PATH "glslang for the Switch: lib/ and include/")
    if(NOT EXISTS "${REKANGED_NVK_SDK}/lib/libvulkan.a")
        message(FATAL_ERROR "NVK not found in ${REKANGED_NVK_SDK} (port/switch/README.md).")
    endif()
    if(NOT EXISTS "${REKANGED_GLSLANG}/lib/libglslang.a")
        message(FATAL_ERROR "glslang not found in ${REKANGED_GLSLANG} (port/switch/README.md).")
    endif()
    target_compile_definitions(rekanged PRIVATE REKANGED_SWITCH_VULKAN=1)
    target_include_directories(rekanged PRIVATE "${REKANGED_NVK_SDK}/include" "${REKANGED_GLSLANG}/include")
    target_link_libraries(rekanged PRIVATE
        "${REKANGED_NVK_SDK}/lib/libvulkan.a"
        "${REKANGED_GLSLANG}/lib/libglslang.a"
        "${REKANGED_GLSLANG}/lib/libglslang-default-resource-limits.a"
        # Mesa's own needs: xmlconfig expat, the shader cache zstd, the rest zlib
        expat
        zstd
        z
    )
endif()

nx_generate_nacp(rekanged_nacp
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/rekanged.nacp"
    NAME "True Crime: Streets of LA"
    AUTHOR "ReKANGED"
    VERSION "0.1.0")
nx_create_nro(rekanged
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg"
    NACP "${CMAKE_CURRENT_BINARY_DIR}/rekanged.nacp"
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/rekanged.nro")

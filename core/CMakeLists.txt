cmake_minimum_required(VERSION 3.16)
project(omegacore C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(OMEGA_DEPS ${CMAKE_CURRENT_SOURCE_DIR}/../build/deps CACHE PATH "third-party sources (scripts/fetch-deps.sh)")
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# mbedTLS 4.1 LTS (static, PIC) for HTTPS.
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(GEN_FILES OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
# Thread-safe shared PSA crypto across parallel HTTPS threads; outbound requests are <4 KiB (saves 12 KiB/socket).
set(_OMEGA_MBEDTLS_OPTS
    "MBEDTLS_THREADING_C"
    "MBEDTLS_THREADING_PTHREAD"
    "MBEDTLS_SSL_OUT_CONTENT_LEN=4096")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|aarch64)")
    # Runtime-detected ARMv8-A hardware SHA-256 acceleration (falls back to C if absent).
    list(APPEND _OMEGA_MBEDTLS_OPTS "MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT")
endif()
set(MBEDTLS_CONFIG_SET "${_OMEGA_MBEDTLS_OPTS}" CACHE STRING "" FORCE)
add_subdirectory(${OMEGA_DEPS}/mbedtls-4.1.2 mbedtls EXCLUDE_FROM_ALL)
foreach(_mb tfpsacrypto mbedx509 mbedtls)
    if(TARGET ${_mb})
        set_target_properties(${_mb} PROPERTIES C_VISIBILITY_PRESET hidden)
    endif()
endforeach()
if(TARGET mbedtls)
    target_compile_options(mbedtls PRIVATE -O3)
endif()
if(TARGET tfpsacrypto)
    target_compile_options(tfpsacrypto PRIVATE -O3 -falign-loops=16 -falign-functions=16 -falign-jumps=16)
endif()

# QuickJS-ng (static, PIC): runs the yt-dlp EJS solver on YouTube's player JS (fallback client).
set(OMEGA_QUICKJS ${OMEGA_DEPS}/quickjs-0.18.0)
add_library(omega_quickjs STATIC ${OMEGA_QUICKJS}/dtoa.c ${OMEGA_QUICKJS}/libregexp.c ${OMEGA_QUICKJS}/libunicode.c
            ${OMEGA_QUICKJS}/quickjs.c)
set_target_properties(omega_quickjs PROPERTIES C_STANDARD 11 C_VISIBILITY_PRESET hidden)
target_compile_definitions(omega_quickjs PRIVATE _GNU_SOURCE)
target_compile_options(omega_quickjs PRIVATE -O3 -falign-loops=16 -falign-functions=16 -falign-jumps=16 -fno-math-errno -w)
target_include_directories(omega_quickjs PUBLIC ${OMEGA_QUICKJS})
target_link_libraries(omega_quickjs PUBLIC m)

# zlib (static, PIC, inflate-only): gzip decompression for HTTP API responses.
set(OMEGA_ZLIB ${OMEGA_DEPS}/zlib-1.4)
add_library(omega_zlib STATIC
    ${OMEGA_ZLIB}/adler32.c
    ${OMEGA_ZLIB}/crc32.c
    ${OMEGA_ZLIB}/inffast.c
    ${OMEGA_ZLIB}/inflate.c
    ${OMEGA_ZLIB}/inftrees.c
    ${OMEGA_ZLIB}/zutil.c
    src/net/zlib_accel.c
)
set_source_files_properties(${OMEGA_ZLIB}/crc32.c PROPERTIES COMPILE_DEFINITIONS "crc32=omega_zlib_sw_crc32")
set_source_files_properties(${OMEGA_ZLIB}/adler32.c PROPERTIES COMPILE_DEFINITIONS "adler32=omega_zlib_sw_adler32")
set_target_properties(omega_zlib PROPERTIES C_STANDARD 11 C_VISIBILITY_PRESET hidden)
target_compile_options(omega_zlib PRIVATE -O3 -falign-loops=16 -falign-functions=16 -falign-jumps=16 -w)
target_include_directories(omega_zlib PUBLIC ${OMEGA_ZLIB})

# yyjson (static, PIC): fast arena-allocated JSON parser for InnerTube responses.
set(OMEGA_YYJSON ${OMEGA_DEPS}/yyjson-0.13.0/src)
add_library(omega_yyjson STATIC ${OMEGA_YYJSON}/yyjson.c)
set_target_properties(omega_yyjson PROPERTIES C_STANDARD 11 C_VISIBILITY_PRESET hidden)
target_compile_definitions(omega_yyjson PUBLIC YYJSON_DISABLE_FILE=1)
target_compile_options(omega_yyjson PRIVATE -O3 -falign-loops=16 -falign-functions=16 -falign-jumps=16 -w)
target_include_directories(omega_yyjson PUBLIC ${OMEGA_YYJSON})

# Opus 1.6.1 (floating-point) & FAAD2 2.11.4 (floating-point, DRC off): clean software decode for PCM DSP.
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_FIXED_POINT OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API ON CACHE BOOL "" FORCE)
set(OPUS_FLOAT_APPROX OFF CACHE BOOL "" FORCE)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|aarch64)")
    # Tizen TV targets ARMv8-A with guaranteed NEON; inline NEON intrinsics directly without RTCD dispatch.
    set(OPUS_PRESUME_NEON ON CACHE BOOL "" FORCE)
endif()
# GCC's 32-bit <arm_neon.h> omits vcvtaq_s32_f32 even with -march=armv8-a; restrict that branch to AArch64.
set(OPUS_ARM_MATHOPS "${OMEGA_DEPS}/opus-1.6.1/celt/arm/mathops_arm.h")
if(EXISTS "${OPUS_ARM_MATHOPS}")
    file(READ "${OPUS_ARM_MATHOPS}" _opus_mathops)
    string(REPLACE "defined(__aarch64__) || (defined(__ARM_ARCH) && __ARM_ARCH >= 8)"
                   "defined(__aarch64__)" _opus_mathops_fixed "${_opus_mathops}")
    if(NOT "${_opus_mathops_fixed}" STREQUAL "${_opus_mathops}")
        file(WRITE "${OPUS_ARM_MATHOPS}" "${_opus_mathops_fixed}")
    endif()
endif()
add_subdirectory(${OMEGA_DEPS}/opus-1.6.1 opus EXCLUDE_FROM_ALL)
if(TARGET opus)
    set_target_properties(opus PROPERTIES C_VISIBILITY_PRESET hidden)
    target_compile_options(opus PRIVATE -O3 -w -fno-math-errno -ffp-contract=fast)
endif()

set(FAAD_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(FAAD_APPLY_DRC OFF CACHE BOOL "" FORCE)
add_subdirectory(${OMEGA_DEPS}/faad2-2.11.4 faad2 EXCLUDE_FROM_ALL)
if(TARGET faad)
    set_target_properties(faad PROPERTIES C_VISIBILITY_PRESET hidden)
    # Override FAAD2's legacy GCC -ffloat-store flag so FPU/NEON registers and hardware FMA are used directly.
    target_compile_options(faad PRIVATE -O3 -w -fno-float-store -fno-math-errno -ffp-contract=fast)
endif()

# The EJS solver bundles (embedded as C strings).
file(READ ${OMEGA_DEPS}/ejs-0.9.0/lib.min.js OMEGA_EJS_LIB)
file(READ ${OMEGA_DEPS}/ejs-0.9.0/core.min.js OMEGA_EJS_CORE)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ejs.cpp
     "extern const char omega_ejs_lib[];\nconst char omega_ejs_lib[] = R\"EJS(${OMEGA_EJS_LIB})EJS\";\n"
     "extern const char omega_ejs_core[];\nconst char omega_ejs_core[] = R\"EJS(${OMEGA_EJS_CORE})EJS\";\n")

# Mozilla CA bundle embedded as a C string.
file(READ ${OMEGA_DEPS}/cacert.pem OMEGA_CACERT)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/cacert.cpp
     "extern const char omega_cacert_pem[];\nconst char omega_cacert_pem[] = R\"PEM(${OMEGA_CACERT})PEM\";\n")

# Single version source (repo VERSION file) and the default remote config, both embedded.
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/../VERSION OMEGA_VERSION LIMIT_COUNT 1)
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/../remote-config.json OMEGA_REMOTE_CONFIG)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/remote_config_default.cpp
     "extern const char omega_remote_config_default[];\nconst char omega_remote_config_default[] = R\"CFG(${OMEGA_REMOTE_CONFIG})CFG\";\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${CMAKE_CURRENT_SOURCE_DIR}/../VERSION ${CMAKE_CURRENT_SOURCE_DIR}/../remote-config.json)
add_compile_definitions(OMEGA_VERSION="${OMEGA_VERSION}")

add_library(omegacore SHARED
    ${CMAKE_CURRENT_BINARY_DIR}/cacert.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/remote_config_default.cpp
    src/util/remote_config.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/ejs.cpp
    src/yt/innertube.cpp
    src/yt/js_solver.cpp
    src/yt/auth.cpp
    src/yt/sponsorblock.cpp
    src/yt/watch.cpp
    src/core.cpp
    src/util/log.cpp
    src/net/http.cpp
    src/media/demuxer.cpp
    src/media/mp4.cpp
    src/media/webm.cpp
    src/audio/dsp.cpp
    src/player/esplayer_api.cpp
    src/player/player.cpp
)
target_include_directories(omegacore PUBLIC include PRIVATE src ${OMEGA_DEPS})
target_compile_options(omegacore PRIVATE -Wall -Wextra -O3 $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti;-fno-exceptions> $<$<CXX_COMPILER_ID:GNU>:-Wno-psabi>)
set_target_properties(omegacore PROPERTIES CXX_VISIBILITY_PRESET hidden)
# Safe hardware math flags & 16B A72 fetch-block alignment for audio DSP (ARMv8 vfma & vsqrt without -ffast-math hazards).
set_source_files_properties(src/audio/dsp.cpp PROPERTIES COMPILE_OPTIONS "-fno-math-errno;-ffp-contract=fast;-falign-loops=16;-falign-functions=16;-falign-jumps=16")

# Rust core static library (Path A: net + yt, Rust 1.100 / Edition 2024).
find_program(OMEGA_CARGO cargo REQUIRED)
set(OMEGA_RUST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/rust")
set(OMEGA_RUST_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/rust-target")
set(OMEGA_RUST_TARGET "")
if(CMAKE_CROSSCOMPILING)
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
        set(OMEGA_RUST_TARGET "armv7-unknown-linux-gnueabi")
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "i686")
        set(OMEGA_RUST_TARGET "i686-unknown-linux-gnu")
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
        set(OMEGA_RUST_TARGET "x86_64-unknown-linux-gnu")
    endif()
endif()
set(OMEGA_CARGO_ARGS build --release --target-dir "${OMEGA_RUST_TARGET_DIR}")
if(OMEGA_RUST_TARGET)
    list(APPEND OMEGA_CARGO_ARGS --target "${OMEGA_RUST_TARGET}")
    set(OMEGA_RUST_LIB "${OMEGA_RUST_TARGET_DIR}/${OMEGA_RUST_TARGET}/release/libomega_rust.a")
else()
    set(OMEGA_RUST_LIB "${OMEGA_RUST_TARGET_DIR}/release/libomega_rust.a")
endif()
add_custom_target(omega_rust_build ALL
    COMMAND "${OMEGA_CARGO}" ${OMEGA_CARGO_ARGS}
    WORKING_DIRECTORY "${OMEGA_RUST_DIR}"
    BYPRODUCTS "${OMEGA_RUST_LIB}"
    COMMENT "Building omega_rust (${OMEGA_RUST_TARGET})"
    VERBATIM
)
add_library(omega_rust STATIC IMPORTED GLOBAL)
set_target_properties(omega_rust PROPERTIES
    IMPORTED_LOCATION "${OMEGA_RUST_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${OMEGA_RUST_DIR}/include"
)
add_dependencies(omega_rust omega_rust_build)

find_package(Threads REQUIRED)
target_link_libraries(omegacore PRIVATE omega_rust mbedtls mbedx509 tfpsacrypto omega_quickjs omega_zlib omega_yyjson opus faad Threads::Threads m ${CMAKE_DL_LIBS})

# The TV ships its own libstdc++; link ours statically so we never depend on its version.
target_link_libraries(omegacore PRIVATE -static-libstdc++ -static-libgcc -Wl,--no-undefined -Wl,--gc-sections)
foreach(_gc omegacore tfpsacrypto mbedx509 mbedtls omega_quickjs omega_zlib omega_yyjson opus faad)
    if(TARGET ${_gc})
        target_compile_options(${_gc} PRIVATE -ffunction-sections -fdata-sections)
    endif()
endforeach()

# Host-side tool to check the demuxer against local files (not shipped).
if(OMEGA_HOST_TOOLS)
    add_executable(mp4dump tools/mp4dump.cpp src/media/demuxer.cpp src/media/mp4.cpp src/media/webm.cpp)
    target_include_directories(mp4dump PRIVATE src)
    target_compile_options(mp4dump PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti;-fno-exceptions>)
    # Fetches a YouTube video's formats and downloads ranges with the same code the TV runs.
    add_executable(ytcheck tools/ytcheck.cpp src/media/demuxer.cpp src/media/mp4.cpp src/media/webm.cpp src/yt/innertube.cpp src/yt/js_solver.cpp ${CMAKE_CURRENT_BINARY_DIR}/ejs.cpp src/yt/auth.cpp src/yt/sponsorblock.cpp src/net/http.cpp src/util/log.cpp
                   src/util/remote_config.cpp ${CMAKE_CURRENT_BINARY_DIR}/cacert.cpp
                   ${CMAKE_CURRENT_BINARY_DIR}/remote_config_default.cpp)
    target_include_directories(ytcheck PRIVATE src ${OMEGA_DEPS})
    target_compile_options(ytcheck PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti;-fno-exceptions>)
    target_link_libraries(ytcheck PRIVATE omega_rust mbedtls mbedx509 tfpsacrypto omega_quickjs omega_zlib omega_yyjson Threads::Threads m ${CMAKE_DL_LIBS})
endif()

# Link-Time Optimization (Release builds only, verified against the active cross/host toolchain).
include(CheckIPOSupported)
check_ipo_supported(RESULT OMEGA_IPO_SUPPORTED LANGUAGES C CXX)
if(OMEGA_IPO_SUPPORTED)
    foreach(_tgt omegacore opus faad omega_zlib omega_yyjson ytcheck)
        if(TARGET ${_tgt})
            set_property(TARGET ${_tgt} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        endif()
    endforeach()
endif()

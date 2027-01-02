cmake_minimum_required(VERSION 3.10)
project(ski LANGUAGES C CXX)

if(WIN32)
  enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(SKI_VERSION "0.1.0" CACHE STRING
    "Release version used by installers and package metadata")

find_package(Threads REQUIRED)

option(SKI_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(SKI_TSAN "Build with ThreadSanitizer" OFF)
option(SKI_BUILD_FUZZERS "Build libFuzzer targets (Clang only)" OFF)
option(SKI_SIMD "Enable runtime AVX2 tensor kernels" ON)
option(SKI_ENABLE_NIGHTLY "Register long-running nightly soak tests" OFF)
option(SKI_VM_ONLY "Build without the AST reference backend" OFF)
option(SKI_STANDALONE_MIN_SIZE
  "Optimize standalone runtime builds for binary size (-Os)" OFF)
option(SKI_LINK_GC
  "Drop unreferenced code and data sections from the final binaries" OFF)
set(SKI_LINK_GC ON CACHE BOOL
  "Drop unreferenced code and data sections from the final binaries" FORCE)
option(SKI_LTO "Enable interprocedural optimization (LTO)" OFF)
if(SKI_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT _ski_ipo_supported OUTPUT _ski_ipo_error)
  if(NOT _ski_ipo_supported)
    message(FATAL_ERROR
      "SKI_LTO requires toolchain IPO support: ${_ski_ipo_error}")
  endif()
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()
if(SKI_STANDALONE_MIN_SIZE)
  if(MSVC)
    add_compile_options(/O1)
  else()
    add_compile_options(-Os)
  endif()
endif()
if(SKI_LINK_GC)
  if(MSVC)
    add_link_options(/OPT:REF)
  elseif(APPLE)
    add_link_options(-Wl,-dead_strip)
  else()
    add_compile_options(-ffunction-sections -fdata-sections)
    add_link_options(-Wl,--gc-sections)
  endif()
endif()

# dlopen()'d shared runtimes (e.g. embed bytecode runtime) need dynamic TLS.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-include ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/ski_tls.h)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-ftls-model=global-dynamic)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    add_compile_options(-mtls-dialect=gnu2)
  endif()
endif()
if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL "3.21")
  option(SKI_COPY_RUNTIME_DLLS
    "Copy dependent runtime DLLs next to the built executable" ON)
else()
  set(SKI_COPY_RUNTIME_DLLS OFF)
endif()

# ---------------------------------------------------------------------------
# Build profiles
#
# SKI_PROFILE picks defaults for the capability switches below; an explicit
# -DSKI_ENABLE_<feature>=ON/OFF always wins.  Profiles only change which
# parts of the std / network / compute surface are built, never language
# semantics.  The internal `kernel` layer is not a profile.
# ---------------------------------------------------------------------------
set(SKI_PROFILE "full" CACHE STRING
  "Build profile: embed (minimal runtime), app (application) or full")
set_property(CACHE SKI_PROFILE PROPERTY STRINGS embed app full)
if(NOT SKI_PROFILE MATCHES "^(embed|app|full)$")
  message(FATAL_ERROR
    "SKI_PROFILE must be embed, app or full (got '${SKI_PROFILE}')")
endif()

# Declares an option with a per-profile default unless it is already set
# (an explicit -D value is a cache entry and wins).
function(ski_profile_option name embed_default app_default full_default doc)
  if(DEFINED ${name})
    return()
  endif()
  if(SKI_PROFILE STREQUAL "embed")
    set(_ski_default ${embed_default})
  elseif(SKI_PROFILE STREQUAL "app")
    set(_ski_default ${app_default})
  else()
    set(_ski_default ${full_default})
  endif()
  set(${name} ${_ski_default} CACHE BOOL "${doc}")
endfunction()

# Capability switches consumed by the std manifest and the runtime.
ski_profile_option(SKI_ENABLE_NET OFF ON ON
  "Enable networking (sockets, addresses, resolver)")
ski_profile_option(SKI_ENABLE_HTTP OFF ON ON
  "Enable the HTTP client")
ski_profile_option(SKI_ENABLE_HTTP_SERVER OFF ON ON
  "Enable the HTTP server stack")
ski_profile_option(SKI_ENABLE_WEBSOCKET OFF ON ON
  "Enable WebSocket support")
ski_profile_option(SKI_ENABLE_THREADS OFF ON ON
  "Enable threading, workers and channels")
ski_profile_option(SKI_ENABLE_PROCESS OFF ON ON
  "Enable subprocesses and IPC")
ski_profile_option(SKI_ENABLE_TENSOR ON ON ON
  "Enable tensor, array, linalg, nn and grad")
ski_profile_option(SKI_ENABLE_TENSOR_PLUGIN OFF ON ON
  "Enable dynamic tensor backend plugins (dlopen-based)")
ski_profile_option(SKI_ENABLE_COMPRESSION OFF ON ON
  "Enable gzip/deflate/brotli response decompression")
ski_profile_option(SKI_ENABLE_CACHE OFF OFF ON
  "Enable std.cache (Redis / Valkey client)")
ski_profile_option(SKI_ENABLE_KV OFF ON ON
  "Enable std.kv")

# Existing switches seeded from the profile.
ski_profile_option(SKI_ENABLE_TLS OFF ON ON
  "Enable TLS support (requires OpenSSL)")
ski_profile_option(SKI_ENABLE_HTTP2 OFF OFF ON
  "Enable the HTTP/2 backend (requires nghttp2)")
ski_profile_option(SKI_ENABLE_FFI OFF OFF ON
  "Enable the optional std.ffi module (requires libffi)")
ski_profile_option(SKI_ENABLE_SQLITE OFF ON ON
  "Enable the optional std.db SQLite driver")
ski_profile_option(SKI_ENABLE_POSTGRES OFF OFF ON
  "Enable the optional std.db PostgreSQL driver when libpq is available")
ski_profile_option(SKI_ENABLE_MYSQL OFF OFF ON
  "Enable the optional std.db MySQL/MariaDB driver when a client is available")
ski_profile_option(SKI_ENABLE_ROCKSDB OFF OFF ON
  "Enable the optional RocksDB backend for std.kv")
ski_profile_option(SKI_ENABLE_LEVELDB OFF OFF ON
  "Enable the optional LevelDB backend for std.kv")

# A capability may not be enabled without its transport.
if(SKI_ENABLE_HTTP AND NOT SKI_ENABLE_NET)
  message(FATAL_ERROR "SKI_ENABLE_HTTP requires SKI_ENABLE_NET")
endif()
if(SKI_ENABLE_HTTP_SERVER AND NOT SKI_ENABLE_HTTP)
  message(FATAL_ERROR "SKI_ENABLE_HTTP_SERVER requires SKI_ENABLE_HTTP")
endif()
if(SKI_ENABLE_WEBSOCKET AND NOT SKI_ENABLE_HTTP)
  message(FATAL_ERROR "SKI_ENABLE_WEBSOCKET requires SKI_ENABLE_HTTP")
endif()
if(SKI_ENABLE_TLS AND NOT SKI_ENABLE_NET)
  message(FATAL_ERROR "SKI_ENABLE_TLS requires SKI_ENABLE_NET")
endif()
if(SKI_ENABLE_HTTP2 AND NOT SKI_ENABLE_HTTP)
  message(FATAL_ERROR "SKI_ENABLE_HTTP2 requires SKI_ENABLE_HTTP")
endif()

# Feature macros for code gated on a capability.  Existing options (TLS,
# FFI, DB drivers, ...) keep their own target-level definitions.
set(SKI_FEATURE_DEFINITIONS)
foreach(_ski_feature
        NET HTTP HTTP_SERVER WEBSOCKET THREADS PROCESS TENSOR TENSOR_PLUGIN
        CACHE KV)
  if(SKI_ENABLE_${_ski_feature})
    list(APPEND SKI_FEATURE_DEFINITIONS SKI_ENABLE_${_ski_feature}=1)
  endif()
endforeach()
if(SKI_FEATURE_DEFINITIONS)
  if(COMMAND add_compile_definitions)
    add_compile_definitions(${SKI_FEATURE_DEFINITIONS})
  else()
    foreach(_ski_definition IN LISTS SKI_FEATURE_DEFINITIONS)
      add_definitions(-D${_ski_definition})
    endforeach()
  endif()
endif()

if(SKI_PROFILE MATCHES "^(embed|app|full)$")
  # .skie/runtime profile identity is only embed/app.  "full" is an app-profile
  # runtime; it differs by packaged libraries, not by runtime/profile identity.
  if(SKI_PROFILE STREQUAL "embed")
    set(SKI_PROFILE_ID 0)
    set(SKI_EMBED_PROFILE "embed")
  else()
    set(SKI_PROFILE_ID 1)
    set(SKI_EMBED_PROFILE "app")
  endif()
  add_compile_definitions(SKI_PROFILE_ID=${SKI_PROFILE_ID})
endif()
message(STATUS "Ski profile: ${SKI_PROFILE}")
foreach(_ski_feature
        NET HTTP HTTP_SERVER WEBSOCKET THREADS PROCESS TENSOR TENSOR_PLUGIN
        CACHE KV)
  message(STATUS "  ${_ski_feature}: ${SKI_ENABLE_${_ski_feature}}")
endforeach()

if(SKI_BUILD_FUZZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "SKI_BUILD_FUZZERS requires Clang")
  endif()
  if(SKI_SANITIZE OR SKI_TSAN)
    message(FATAL_ERROR
      "SKI_BUILD_FUZZERS cannot be combined with SKI_SANITIZE/SKI_TSAN")
  endif()
  add_compile_options(
    -fsanitize=fuzzer-no-link,address,undefined
    -fno-omit-frame-pointer
    -g)
  set(CMAKE_EXE_LINKER_FLAGS
      "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address,undefined")
endif()

# The JIT backend emits x86-64 on x86 and A64 on AArch64.  Default it on
# for 64-bit x86/AArch64 on Linux, Windows and macOS; other targets keep it
# opt-in.
set(SKI_JIT_SUPPORTED OFF)
if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|x64|aarch64|arm64|ARM64)$")
  set(SKI_JIT_SUPPORTED ON)
endif()
if(SKI_JIT_SUPPORTED AND
   (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32 OR APPLE))
  set(SKI_JIT_DEFAULT ON)
else()
  set(SKI_JIT_DEFAULT OFF)
endif()
option(SKI_ENABLE_JIT "Enable the experimental asmjit-backed JIT"
       ${SKI_JIT_DEFAULT})
if(SKI_ENABLE_JIT AND NOT SKI_JIT_SUPPORTED)
  message(FATAL_ERROR
    "SKI_ENABLE_JIT requires a 64-bit x86 or AArch64 target; "
    "got ${CMAKE_SYSTEM_PROCESSOR} (${CMAKE_SYSTEM_NAME})")
endif()

option(SKI_BUILD_MYSQL_PLUGIN
  "Build the example MySQL native module when client headers are available" OFF)
option(SKI_BUILD_OPENBLAS_PLUGIN
  "Build the optional OpenBLAS/LAPACK tensor backend plugin" OFF)
option(SKI_NATIVE_STRICT_SCAN_REQUIRE_ENV
  "Fail the native strict corpus scan when an env-gated script skips" OFF)

option(SKI_STATIC_CORE_DEPS
  "Link the required third-party libraries (libuv, PCRE2, zlib, Boost.Context) statically"
  OFF)
if(WIN32)
  set(_ski_static_runtime_default ON)
else()
  set(_ski_static_runtime_default OFF)
endif()
option(SKI_STATIC_RUNTIME_DEPS
  "Link all enabled third-party runtime dependencies statically (Windows embedded runtime)"
  ${_ski_static_runtime_default})
set(_ski_win_static_deps FALSE)
if(WIN32 AND (SKI_STATIC_CORE_DEPS OR SKI_STATIC_RUNTIME_DEPS))
  set(_ski_win_static_deps TRUE)
endif()
if(_ski_win_static_deps)
  # Prefer static archives for every dependency lookup on Windows.  Required
  # libraries and all optional third-party libraries are baked into the
  # embedded runtime; no MinGW or third-party DLL is needed at deployment.
  set(Boost_USE_STATIC_LIBS ON)
  set(ZLIB_USE_STATIC_LIBS ON)
  set(OPENSSL_USE_STATIC_LIBS TRUE)
  set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
  # Cached dynamic lookup results would otherwise win over the static search.
  unset(ZLIB_LIBRARY CACHE)
  unset(ZLIB_LIBRARY_RELEASE CACHE)
  unset(ZLIB_LIBRARY_DEBUG CACHE)
  add_compile_definitions(PCRE2_STATIC)
endif()
if(SKI_VM_ONLY)
  add_compile_definitions(SKI_VM_ONLY=1)
endif()
if(SKI_SANITIZE)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # GCC 15 UBSan misreports thread-local bool loads as null derefs;
    # keep ASan for memory errors and the remaining UBSan checks.
    set(SKI_SANITIZE_FLAGS
        "-fsanitize=address,undefined -fno-sanitize=null -fno-omit-frame-pointer")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SKI_SANITIZE_FLAGS}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SKI_SANITIZE_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS
        "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address,undefined")
    set(CMAKE_SHARED_LINKER_FLAGS
        "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=address,undefined")
  else()
    message(FATAL_ERROR "SKI_SANITIZE requires GCC or Clang")
  endif()
endif()

if(SKI_TSAN)
  if(SKI_SANITIZE)
    message(FATAL_ERROR "SKI_TSAN cannot be combined with SKI_SANITIZE")
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(SKI_TSAN_FLAGS "-fsanitize=thread -fno-omit-frame-pointer")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SKI_TSAN_FLAGS}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SKI_TSAN_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS
        "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=thread")
    set(CMAKE_SHARED_LINKER_FLAGS
        "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=thread")
  else()
    message(FATAL_ERROR "SKI_TSAN requires GCC or Clang")
  endif()
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  if(SKI_STANDALONE_MIN_SIZE)
    set(CMAKE_BUILD_TYPE MinSizeRel CACHE STRING "Build type" FORCE)
  else()
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
  endif()
endif()

find_package(BISON REQUIRED)
find_package(FLEX REQUIRED)

BISON_TARGET(MyParser src/interpreter/parser.y
  ${CMAKE_CURRENT_BINARY_DIR}/parser.cpp)
FLEX_TARGET(MyScanner src/interpreter/tokens.l
  ${CMAKE_CURRENT_BINARY_DIR}/tokens.cpp)
ADD_FLEX_BISON_DEPENDENCY(MyScanner MyParser)
add_custom_target(ski_generated_parser
  DEPENDS ${BISON_MyParser_OUTPUTS} ${FLEX_MyScanner_OUTPUTS})

find_package(PkgConfig QUIET)
function(ski_pkg_static_target prefix target)
  if(NOT ${prefix}_FOUND)
    return()
  endif()
  set(_libs)
  set(_saved_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
  set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
  foreach(_lib IN LISTS ${prefix}_STATIC_LIBRARIES)
    find_library(_ski_found_${prefix}_${_lib}
      NAMES ${_lib} "lib${_lib}"
      PATHS ${${prefix}_STATIC_LIBRARY_DIRS} ${${prefix}_LIBRARY_DIRS}
      NO_DEFAULT_PATH)
    if(NOT _ski_found_${prefix}_${_lib})
      find_library(_ski_found_${prefix}_${_lib}
        NAMES ${_lib} "lib${_lib}")
    endif()
    if(NOT _ski_found_${prefix}_${_lib})
      set(CMAKE_FIND_LIBRARY_SUFFIXES "${_saved_suffixes}")
      message(FATAL_ERROR
        "static library for ${_lib} (${prefix}) was not found")
    endif()
    list(APPEND _libs "${_ski_found_${prefix}_${_lib}}")
  endforeach()
  set(CMAKE_FIND_LIBRARY_SUFFIXES "${_saved_suffixes}")
  if(NOT _libs)
    message(FATAL_ERROR "${prefix} has no static libraries")
  endif()
  add_library(${target} INTERFACE IMPORTED)
  set_target_properties(${target} PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES
      "${${prefix}_STATIC_INCLUDE_DIRS};${${prefix}_INCLUDE_DIRS}"
    INTERFACE_LINK_LIBRARIES "${_libs}")
endfunction()
if(_ski_win_static_deps)
  # Prefer the static archive for the required libraries.
  set(_ski_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
  set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
elseif(PKG_CONFIG_FOUND)
  pkg_check_modules(LIBUV QUIET IMPORTED_TARGET libuv)
endif()
if(TARGET PkgConfig::LIBUV)
  set(SKI_LIBUV_TARGET PkgConfig::LIBUV)
else()
  find_path(LIBUV_INCLUDE_DIR uv.h)
  find_library(LIBUV_LIBRARY NAMES uv libuv)
  if(LIBUV_INCLUDE_DIR AND LIBUV_LIBRARY)
    add_library(ski_libuv UNKNOWN IMPORTED)
    set_target_properties(ski_libuv PROPERTIES
      IMPORTED_LOCATION "${LIBUV_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${LIBUV_INCLUDE_DIR}"
    )
    if(WIN32)
      # The pkg-config interface normally carries libuv's system libraries;
      # the direct static lookup has to list them explicitly.
      set_property(TARGET ski_libuv APPEND PROPERTY INTERFACE_LINK_LIBRARIES
        psapi user32 advapi32 iphlpapi userenv ws2_32 dbghelp ole32 shell32
        synchronization)
    endif()
    set(SKI_LIBUV_TARGET ski_libuv)
  endif()
endif()
if(NOT SKI_LIBUV_TARGET)
  message(FATAL_ERROR "libuv not found; install libuv development files")
endif()

# UV_TCP_REUSEPORT was added in libuv 1.49.  reuse_port needs a kernel that
# load-balances SO_REUSEPORT listeners: Linux and FreeBSD 12+.  Probe the
# headers we actually build against there, and keep every other platform
# (macOS does not balance, Windows has no reuse_port) on the dispatch
# strategy (thread/process pool request distribution).  When the flag is
# missing the code degrades to dispatch as well.
include(CheckCXXSourceCompiles)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
   CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  if(TARGET PkgConfig::LIBUV)
    set(_SKI_UV_INCLUDE_DIRS ${LIBUV_INCLUDE_DIRS})
  else()
    set(_SKI_UV_INCLUDE_DIRS ${LIBUV_INCLUDE_DIR})
  endif()
  set(CMAKE_REQUIRED_INCLUDES ${_SKI_UV_INCLUDE_DIRS})
  check_cxx_source_compiles("
    #include <uv.h>
    int main() {
      unsigned int flags = 0;
      flags |= UV_TCP_REUSEPORT;
      return (int)flags;
    }
  " SKI_UV_HAS_REUSE_PORT)
  unset(CMAKE_REQUIRED_INCLUDES)
  unset(_SKI_UV_INCLUDE_DIRS)
else()
  set(SKI_UV_HAS_REUSE_PORT 0)
endif()
if(SKI_UV_HAS_REUSE_PORT)
  add_compile_definitions(SKI_HAS_REUSE_PORT=1)
  message(STATUS "libuv UV_TCP_REUSEPORT: available")
else()
  add_compile_definitions(SKI_HAS_REUSE_PORT=0)
  message(STATUS
    "libuv UV_TCP_REUSEPORT: unavailable; servers use the dispatch strategy")
endif()

if(_ski_win_static_deps)
  # keep the static suffix preference from the libuv lookup
elseif(PKG_CONFIG_FOUND)
  pkg_check_modules(PCRE2 QUIET IMPORTED_TARGET libpcre2-8)
endif()
if(TARGET PkgConfig::PCRE2)
  set(SKI_PCRE2_TARGET PkgConfig::PCRE2)
else()
  find_path(PCRE2_INCLUDE_DIR pcre2.h)
  find_library(PCRE2_LIBRARY NAMES pcre2-8 libpcre2-8)
  if(PCRE2_INCLUDE_DIR AND PCRE2_LIBRARY)
    add_library(ski_pcre2 UNKNOWN IMPORTED)
    set_target_properties(ski_pcre2 PROPERTIES
      IMPORTED_LOCATION "${PCRE2_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${PCRE2_INCLUDE_DIR}"
    )
    set(SKI_PCRE2_TARGET ski_pcre2)
  endif()
endif()
if(NOT SKI_PCRE2_TARGET)
  message(FATAL_ERROR
    "PCRE2 8-bit not found; install libpcre2-dev or the pcre2 package")
endif()
if(_ski_saved_library_suffixes)
  set(CMAKE_FIND_LIBRARY_SUFFIXES "${_ski_saved_library_suffixes}")
  unset(_ski_saved_library_suffixes)
endif()

find_package(Boost CONFIG QUIET COMPONENTS context)
if(NOT Boost_FOUND)
  find_package(Boost REQUIRED COMPONENTS context)
endif()

add_library(ski_llhttp STATIC
  third_party/llhttp/src/llhttp.c
  third_party/llhttp/src/api.c
  third_party/llhttp/src/http.c
)
target_include_directories(ski_llhttp PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/llhttp/include
)
set_target_properties(ski_llhttp PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

add_library(ski_argon2 STATIC
  third_party/argon2/src/argon2.c
  third_party/argon2/src/core.c
  third_party/argon2/src/encoding.c
  third_party/argon2/src/ref.c
  third_party/argon2/src/blake2/blake2b.c
)
target_include_directories(ski_argon2 PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/include
)
target_include_directories(ski_argon2 PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/src
)
target_compile_definitions(ski_argon2 PRIVATE ARGON2_NO_THREADS=1)
set_target_properties(ski_argon2 PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

add_library(ski_utf8proc STATIC
  third_party/utf8proc/utf8proc.c
)
target_include_directories(ski_utf8proc PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/utf8proc
)
target_compile_definitions(ski_utf8proc PUBLIC UTF8PROC_STATIC=1)
set_target_properties(ski_utf8proc PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

set(SKI_EMBEDDED_DIR ${CMAKE_CURRENT_BINARY_DIR}/embedded)

set(SKI_PLATFORM_SOURCES
  src/platform/dynamic_library.cpp
  src/platform/runtime_state.cpp
  src/platform/startup_profile.cpp
)
if(WIN32)
  list(APPEND SKI_PLATFORM_SOURCES src/platform/platform_win.cpp)
else()
  list(APPEND SKI_PLATFORM_SOURCES src/platform/platform_posix.cpp)
endif()
add_library(ski_platform STATIC ${SKI_PLATFORM_SOURCES})
set_target_properties(ski_platform PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_platform PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)
if(WIN32)
  target_compile_definitions(ski_platform PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
  )
  if(MINGW)
    # Ensure C99 printf length modifiers such as %lld work with MinGW.
    target_compile_definitions(ski_platform PRIVATE
      __USE_MINGW_ANSI_STDIO=1
    )
  endif()
endif()

if(CMAKE_DL_LIBS)
  target_link_libraries(ski_platform PUBLIC ${CMAKE_DL_LIBS})
endif()

add_library(ski_runtime STATIC
  src/runtime/valuetype.cpp
  src/runtime/tensor.cpp
  src/runtime/tensor_core.cpp
  src/runtime/tensor_op.cpp
  src/runtime/tensor_backend.cpp
  src/runtime/tensor_ops.cpp
  src/runtime/tensor_kernels.cpp
  src/runtime/tensor_simd.cpp
  src/runtime/tensor_parallel.cpp
  src/runtime/tensor_linalg.cpp
  src/runtime/list_grow.cpp
  src/runtime/string_grow.cpp
  src/runtime/value_ops.cpp
  src/runtime/dict.cpp
  src/runtime/structtype.cpp
  src/runtime/symbol.cpp
  src/runtime/cycle.cpp
  src/runtime/refvalue.cpp
  src/runtime/serialization.cpp
  src/runtime/typeinfo.cpp
  src/runtime/type_descriptor.cpp
  src/runtime/opt_stats.cpp
  src/runtime/json.cpp
  src/runtime/format.cpp
  src/runtime/encoding.cpp
  src/runtime/unicode.cpp
  src/runtime/unicode_ident.cpp
  src/runtime/stdio_stream.cpp
  src/runtime/runtime_context.cpp
  src/runtime/runtime_error.cpp
  src/runtime/binding_registry.cpp
  src/runtime/sha256.cpp
  src/runtime/builtin_suspend.cpp
  src/runtime/cpu_cache.cpp
)
set_target_properties(ski_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(SKI_ENABLE_TENSOR_PLUGIN)
  target_sources(ski_runtime PRIVATE src/runtime/tensor_plugin.cpp)
endif()
if(SKI_SIMD)
  target_compile_definitions(ski_runtime PRIVATE SKI_SIMD=1)
else()
  target_compile_definitions(ski_runtime PRIVATE SKI_SIMD=0)
endif()
target_include_directories(ski_runtime PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_SOURCE_DIR}/backends/common/include
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_include_directories(ski_runtime PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/data
)
target_link_libraries(ski_runtime PUBLIC
  ski_platform
  ski_utf8proc
)

# Bytecode representation, disassembly and verification.  This target must
# stay free of AST/evaluator dependencies so serialization or a future AOT
# tool can link it without the interpreter.
add_library(ski_bytecode STATIC
  src/interpreter/bytecode.cpp
  src/interpreter/verifier.cpp
)
set_target_properties(ski_bytecode PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_bytecode PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(ski_bytecode PUBLIC ski_runtime)

# Value/symbol/index mutation helpers and the scope/symbol tables.  These
# operate on runtime values only and must stay free of AST/evaluator
# dependencies so the VM executor can link them independently.
add_library(ski_value_runtime STATIC
  src/interpreter/value_runtime.cpp
  src/interpreter/scalar_contract.cpp
  src/runtime/builtin_methods.cpp
  src/interpreter/scopestack.cpp
  src/interpreter/eval_context.cpp
  src/interpreter/control_runtime.cpp
  src/interpreter/vm_eval_runtime.cpp
  src/interpreter/gc.cpp
  src/interpreter/gc_roots.cpp
  src/interpreter/diagnostics.cpp
  src/interpreter/diag_collect.cpp
  src/interpreter/import_runtime.cpp
)
set_target_properties(ski_value_runtime PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_value_runtime PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(ski_value_runtime PUBLIC ski_runtime)

# Optional JIT backend.  asmjit is pinned under third_party/asmjit so the
# experimental JIT always builds against the API version it was written for.
# A system asmjit (>= 1.11) is used as a fallback if the vendored copy is
# absent.  See docs/roadmap.md.
if(SKI_ENABLE_JIT)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/asmjit/CMakeLists.txt")
    set(ASMJIT_STATIC ON)
    set(ASMJIT_TEST OFF)
    set(ASMJIT_NO_INSTALL ON)
    set(ASMJIT_NO_NATVIS ON)
    add_subdirectory(third_party/asmjit EXCLUDE_FROM_ALL)
    set(SKI_ASMJIT_SOURCE "vendored asmjit")
    if(TARGET asmjit)
      # ski_jit is linked into shared runtime/engine libraries; sanitizer
      # builds need PIC for asmjit's instrumentation references as well.
      set_target_properties(asmjit PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()
    if(TARGET asmjit AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      # Keep vendored asmjit unmodified and suppress only its GCC fortified
      # bounds false positives (ArenaVector::prepend_unchecked).
      target_compile_options(asmjit PRIVATE
        -Wno-array-bounds -Wno-stringop-overflow)
    endif()
  else()
    find_package(asmjit CONFIG REQUIRED)
    set(SKI_ASMJIT_SOURCE "system asmjit")
  endif()
  if(NOT TARGET asmjit::asmjit)
    message(FATAL_ERROR "asmjit found but asmjit::asmjit is missing")
  endif()

  add_library(ski_jit STATIC
    src/jit/jit.cpp
    src/jit/jit_helpers.cpp
  )
  set_target_properties(ski_jit PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_include_directories(ski_jit PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/jit
  )
  target_link_libraries(ski_jit
    PUBLIC
      ski_bytecode
      ski_value_runtime
      ski_runtime
      ski_platform
    PRIVATE
      asmjit::asmjit
  )
  message(STATUS "JIT enabled (${SKI_ASMJIT_SOURCE})")
endif()

# Bytecode executor.  Fiber/package/struct/pattern services and the evaluator
# call path are installed through vm_host.h by the interpreter, so this target
# links only bytecode/value runtime.
# Host/config/stats helpers shared by the VM and by the non-VM runtime
# dispatch layer.  Keep these out of ski_vm so the native-AOT runtime does not
# pull the bytecode interpreter through this small support surface.
add_library(ski_vm_support STATIC
  src/interpreter/vm_config.cpp
  src/interpreter/vm_stats.cpp
  src/interpreter/vm_helpers.cpp
  src/interpreter/vm_host.cpp
)
set_target_properties(ski_vm_support PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_vm_support PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(ski_vm_support PUBLIC
  ski_bytecode
  ski_value_runtime
  ski_runtime
)

set(SKI_VM_SOURCES
  src/interpreter/vm.cpp
  src/interpreter/vm_exec_jump.cpp
  src/interpreter/vm_exec_ops.cpp
  src/interpreter/vm_exec_values.cpp
  src/interpreter/vm_exec_symbols.cpp
  src/interpreter/vm_exec_calls.cpp
  src/interpreter/vm_exec_stack.cpp
  src/interpreter/vm_exec_run.cpp
  src/interpreter/vm_exec_scalar.cpp
  src/interpreter/vm_exec_binary.cpp
  src/interpreter/vm_exec_params.cpp
  src/interpreter/vm_exec_slots.cpp
  src/interpreter/vm_exec_frames.cpp
  src/interpreter/vm_frame.cpp
  src/interpreter/vm_gc_roots.cpp
  src/interpreter/vm_slots.cpp
)
add_library(ski_vm STATIC ${SKI_VM_SOURCES})
set_target_properties(ski_vm PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_vm PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(ski_vm PUBLIC
  ski_vm_support
  ski_bytecode
  ski_value_runtime
  ski_runtime
)
if(SKI_ENABLE_JIT)
  target_link_libraries(ski_vm PUBLIC ski_jit)
  target_compile_definitions(ski_vm PRIVATE SKI_ENABLE_JIT=1)
endif()


# Split the interpreter by layer: `ski_frontend` is the parser, AST, macros,
# typechecker and bytecode compiler; `ski_exec_host` is the VM bridge,
# package/image loading and runtime services.  The standalone runtime will
# eventually link only the exec host, so a trimmed build can drop the
# frontend; `ski_interpreter` stays as the interface that links both and
# every existing consumer is unchanged.
set(SKI_FRONTEND_SOURCES
  ${BISON_MyParser_OUTPUTS}
  ${FLEX_MyScanner_OUTPUTS}
  src/interpreter/decorators.cpp
  src/interpreter/macros.cpp
  src/interpreter/user_macros.cpp
  src/interpreter/user_macros_types.cpp
  src/interpreter/user_macros_clone.cpp
  src/interpreter/user_macros_collect.cpp
  src/interpreter/user_macros_expand.cpp
  src/interpreter/user_macros_state.cpp
  src/interpreter/compiler.cpp
  src/interpreter/compiler_optimize.cpp
  src/interpreter/formatter.cpp
  src/interpreter/typecheck_state.cpp
  src/interpreter/typecheck_builtins.cpp
  src/interpreter/typecheck_builtins_runtime.cpp
  src/interpreter/typecheck_builtins_container.cpp
  src/interpreter/typecheck_builtins_misc.cpp
  src/interpreter/typecheck_builtin_types.cpp
  src/interpreter/typecheck.cpp
  src/interpreter/typecheck_stmt.cpp
  src/interpreter/typecheck_infer.cpp
  src/interpreter/typecheck_decl.cpp
  src/interpreter/typecheck_literal.cpp
  src/interpreter/typecheck_expr_helpers.cpp
  src/interpreter/typecheck_range.cpp
  src/interpreter/typecheck_call.cpp
  src/interpreter/typecheck_expr.cpp
  src/interpreter/typecheck_env.cpp
  src/interpreter/typecheck_generic_methods.cpp
  src/interpreter/typecheck_pattern.cpp
  src/interpreter/typecheck_func.cpp
  src/interpreter/typecheck_param_infer.cpp
  src/interpreter/typecheck_suspend.cpp
  src/interpreter/typecheck_ops.cpp
  src/interpreter/typecheck_ns.cpp
  src/interpreter/typecheck_types_methods.cpp
  src/interpreter/typecheck_assign.cpp
  src/interpreter/typecheck_generic.cpp
  src/interpreter/typecheck_narrow.cpp
  src/interpreter/typecheck_facts.cpp
  src/interpreter/typecheck_compound.cpp
  src/interpreter/typecheck_fields.cpp
  src/interpreter/defer_validation.cpp
  src/interpreter/label_analysis.cpp
  src/interpreter/label_validation.cpp
  src/interpreter/compiler_analysis.cpp
  src/interpreter/completion_index.cpp
  src/interpreter/repl.cpp
  src/interpreter/repl_ui.cpp
)

set(SKI_EXEC_HOST_SOURCES
  src/interpreter/analysis_mode.cpp
  src/interpreter/ast.cpp
  src/interpreter/ast_analysis.cpp
  src/interpreter/static_type.cpp
  src/interpreter/typecheck_mode.cpp
  src/interpreter/typecheck_types.cpp
  src/interpreter/typecheck_type_match.cpp
  src/interpreter/typecheck_protocol.cpp
  src/interpreter/typecheck_key_contract.cpp
  src/interpreter/vm_bridge.cpp
  src/interpreter/thread_transfer_serialize.cpp
  src/interpreter/thread_transfer_codec.cpp
  src/interpreter/ipc_native_protocol.cpp
  src/interpreter/bytecode_ir_codec.cpp
  src/interpreter/bytecode_ir_store.cpp
  src/interpreter/aot_lower.cpp
  src/interpreter/aot_scalar_lower.cpp
  src/interpreter/aot_compile.cpp
  src/interpreter/native_provider.cpp
  src/interpreter/pattern_ir.cpp
  src/interpreter/image_store.cpp
  src/interpreter/embed_image.cpp
  src/interpreter/error_report.cpp
  src/interpreter/eval.cpp
  src/interpreter/eval_control.cpp
  src/interpreter/eval_call.cpp
  src/interpreter/eval_assign.cpp
  src/interpreter/package.cpp
  src/interpreter/package_eval.cpp
  src/interpreter/embedded_includes.cpp
  src/interpreter/package_external.cpp
  src/interpreter/package_path.cpp
  src/interpreter/package_manifest.cpp
  src/interpreter/package_resolver.cpp
  src/interpreter/package_std.cpp
  src/interpreter/builtin_registry.cpp
  src/interpreter/std_layers.cpp
  src/interpreter/script_eval.cpp
  src/interpreter/source_compile.cpp
  src/interpreter/modfile.cpp
  src/interpreter/native_artifact.cpp
  src/interpreter/std_namespace.cpp
  src/interpreter/pattern.cpp
  src/interpreter/structeval.cpp
  src/interpreter/fiber.cpp
  src/interpreter/generator.cpp
  src/interpreter/async_support.cpp
  src/interpreter/native_async.cpp
  src/interpreter/task.cpp
  src/interpreter/event_loop.cpp
  src/interpreter/file_lock.cpp
  src/interpreter/source_encoding.cpp
  src/interpreter/iter.cpp
  src/interpreter/type_text_parser.cpp
)

add_library(ski_frontend STATIC ${SKI_FRONTEND_SOURCES})
add_library(ski_exec_host STATIC ${SKI_EXEC_HOST_SOURCES})
add_library(ski_interpreter INTERFACE)
# The halves call into each other: the parser loads packages, and package
# loading parses source.  Where the linker supports group rescanning the pair
# is wrapped so one pass resolves both directions; otherwise the exec host is
# linked first (its frontend references are then satisfied by the frontend
# archive that follows).  The build-order edge points from the exec host to
# the frontend because the exec host compiles against generated parser
# headers.
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24" AND NOT APPLE)
  target_link_libraries(ski_interpreter INTERFACE
    "$<LINK_GROUP:RESCAN,ski_exec_host,ski_frontend>")
else()
  target_link_libraries(ski_interpreter INTERFACE
    ski_exec_host
  )
endif()
target_link_libraries(ski_exec_host PUBLIC ski_frontend)
set_target_properties(ski_frontend PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)
set_target_properties(ski_exec_host PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)

set(SKI_INTERPRETER_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
  ${SKI_EMBEDDED_DIR}
)
target_include_directories(ski_interpreter INTERFACE
  ${SKI_INTERPRETER_INCLUDE_DIRS})
target_link_libraries(ski_interpreter INTERFACE
  ski_vm
  ski_bytecode
  ski_value_runtime
  ski_runtime
  ${SKI_LIBUV_TARGET}
  Boost::context
)
foreach(ski_half IN ITEMS ski_frontend ski_exec_host)
  target_include_directories(${ski_half} PRIVATE
    ${SKI_INTERPRETER_INCLUDE_DIRS})
  target_link_libraries(${ski_half} PRIVATE
    ski_vm
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context
  )
  add_dependencies(${ski_half} ski_embedded_sources)
endforeach()
if(SKI_ENABLE_JIT)
  target_compile_definitions(ski_frontend PRIVATE SKI_ENABLE_JIT=1)
  target_compile_definitions(ski_exec_host PRIVATE SKI_ENABLE_JIT=1)
endif()
# Optional zlib backs the bytecode/image compression flag.  Without it the
# codec still works uncompressed and rejects a compressed payload.
find_package(ZLIB QUIET)
if(ZLIB_FOUND)
  target_compile_definitions(ski_frontend PRIVATE SKI_ENABLE_ZLIB=1)
  target_compile_definitions(ski_exec_host PRIVATE SKI_ENABLE_ZLIB=1)
  target_link_libraries(ski_exec_host PRIVATE ZLIB::ZLIB)
endif()

add_library(ski_builtins STATIC
  src/builtins/builtins.cpp
  src/builtins/builtin_enum.cpp
  src/builtins/builtins_script.cpp
  src/builtins/builtins_math.cpp
  src/builtins/builtins_ordering.cpp
  src/builtins/builtins_list.cpp
  src/builtins/builtins_dict.cpp
  src/builtins/builtins_string.cpp
  src/builtins/builtins_convert.cpp
  src/builtins/builtins_file.cpp
  src/builtins/builtins_text.cpp
  src/builtins/builtins_bytes.cpp
  src/builtins/builtins_fn.cpp
  src/builtins/builtins_meta.cpp
  src/builtins/builtins_deque.cpp
  src/builtins/builtins_heap.cpp
  src/builtins/builtins_set.cpp
  src/builtins/compress_builtin.cpp
  src/builtins/compression.cpp
  src/builtins/cookie.cpp
  src/builtins/crypto_builtin.cpp
  src/builtins/env_builtin.cpp
  src/builtins/os_info_builtin.cpp
  src/builtins/error.cpp
  src/builtins/log.cpp
  src/builtins/builders.cpp
  src/builtins/capability_handle.cpp
  src/builtins/filetype.cpp
  src/builtins/fs_extra.cpp
  src/builtins/fs_watch.cpp
  src/builtins/kv_rocks.cpp
  src/builtins/kv_leveldb.cpp
  src/builtins/io.cpp
  src/builtins/password.cpp
  src/builtins/process_builtin.cpp
  src/builtins/process_spawn.cpp
  src/builtins/process_io.cpp
  src/builtins/ipc_shared.cpp
  src/builtins/random_builtin.cpp
  src/builtins/regex_builtin.cpp
  src/builtins/result.cpp
  src/builtins/time_builtin.cpp
  src/builtins/thread_channel.cpp
  src/builtins/thread_locked.cpp
  src/builtins/thread_endpoint.cpp
  src/builtins/thread_message.cpp
  src/builtins/thread_spawn.cpp
  src/builtins/thread_pool.cpp
  src/builtins/thread_cycle.cpp
  src/builtins/worker_pool.cpp
  src/builtins/ffi/ffi_bindgen.cpp
)
if(SKI_ENABLE_NET)
  target_sources(ski_builtins PRIVATE
    src/builtins/net.cpp
    src/builtins/net_address.cpp
    src/builtins/net_udp.cpp
    src/builtins/net_tcp.cpp
    src/builtins/net_tcp_async.cpp
    src/builtins/net_registry.cpp
  )
endif()
if(SKI_ENABLE_HTTP)
  target_sources(ski_builtins PRIVATE
    src/builtins/http.cpp
    src/builtins/http_server_bridge.cpp
    src/builtins/http_dispatch.cpp
    src/builtins/http_url.cpp
    src/builtins/http_header.cpp
    src/builtins/http_cookie.cpp
    src/builtins/http_async.cpp
    src/builtins/http_body.cpp
    src/builtins/http_response.cpp
    src/builtins/http_capabilities.cpp
    src/builtins/http_enum.cpp
    src/builtins/http_message.cpp
    src/builtins/http1_message.cpp
    src/builtins/http1_client_util.cpp
    src/builtins/http1_client_sync.cpp
    src/builtins/http1_client_async.cpp
    src/builtins/http1_server_io.cpp
    src/builtins/http1_server_host.cpp
    src/builtins/http1_pool.cpp
    src/builtins/http_multipart.cpp
    src/builtins/http_server.cpp
    src/builtins/http_server_unified.cpp
    src/builtins/http_server_threads.cpp
    src/builtins/http_server_processes.cpp
    src/builtins/http_client.cpp
    src/builtins/http1_parser.cpp
  )
endif()
if(SKI_ENABLE_TENSOR)
  target_sources(ski_builtins PRIVATE
    src/builtins/builtins_tensor.cpp
    src/builtins/builtins_tensor_storage.cpp
    src/builtins/builtins_tensor_ops.cpp
    src/builtins/builtins_tensor_core.cpp
    src/builtins/builtins_linalg.cpp
  )
endif()
if(SKI_ENABLE_WEBSOCKET)
  target_sources(ski_builtins PRIVATE src/builtins/websocket.cpp)
endif()
set_target_properties(ski_builtins PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_builtins PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
  ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins/ffi
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(ski_builtins PUBLIC
  ski_vm_support
  ski_value_runtime
  ski_runtime
  ski_llhttp
  ski_argon2
  ${SKI_LIBUV_TARGET}
  ${SKI_PCRE2_TARGET}
  Boost::context
  Threads::Threads
)

option(SKI_BUILD_SHARED_ENGINE
  "Build ski_engine as one shared library that bundles the runtime" OFF)

if(SKI_BUILD_SHARED_ENGINE)
  add_library(ski_engine SHARED src/engine/ski_engine.cpp)
  target_compile_definitions(ski_engine PRIVATE SKI_ENGINE_BUILD=1)
else()
  add_library(ski_engine STATIC src/engine/ski_engine.cpp)
endif()
set_target_properties(ski_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ski_engine PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
)
if(SKI_BUILD_SHARED_ENGINE)
  target_include_directories(ski_engine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
    ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins/ffi
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    ${CMAKE_CURRENT_BINARY_DIR}
  )
  # Everything is inside the shared library: the host only sees the C API.
  target_link_libraries(ski_engine PRIVATE ski_builtins ski_interpreter)
  set_target_properties(ski_engine PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    SOVERSION 1
  )
  if(UNIX AND NOT APPLE)
    # Hide third-party symbols and export only the embedding API.
    target_link_options(ski_engine PRIVATE
      "-Wl,--exclude-libs,ALL"
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/cmake/ski_engine.map")
  elseif(APPLE)
    target_link_options(ski_engine PRIVATE
      "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/cmake/ski_engine.exports")
  endif()
else()
  target_include_directories(ski_engine PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
    ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins/ffi
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    ${CMAKE_CURRENT_BINARY_DIR}
  )
  target_link_libraries(ski_engine PUBLIC ski_builtins ski_interpreter)
endif()
if(WIN32 AND MINGW)
  if(SKI_BUILD_SHARED_ENGINE)
    # Embedded runtime is self-contained on Windows: statically link the
    # MinGW compiler runtime (libgcc/libstdc++/libwinpthread) as well as the
    # third-party libraries selected by SKI_STATIC_RUNTIME_DEPS.
    target_link_options(ski_engine PRIVATE -static)
  endif()
endif()

if(SKI_BUILD_FUZZERS)
  add_executable(fuzz_http1_parser
    fuzz/fuzz_http1_parser.cpp
    src/builtins/http1_parser.cpp
  )
  target_include_directories(fuzz_http1_parser PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
  )
  target_link_libraries(fuzz_http1_parser PRIVATE ski_llhttp)
  set_target_properties(fuzz_http1_parser PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )

  add_executable(fuzz_type_text_parser fuzz/fuzz_type_text_parser.cpp)
  target_link_libraries(fuzz_type_text_parser PRIVATE ski_interpreter)
  set_target_properties(fuzz_type_text_parser PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )

  add_executable(fuzz_bytecode_ir_store fuzz/fuzz_bytecode_ir_store.cpp)
  target_link_libraries(fuzz_bytecode_ir_store PRIVATE ski_interpreter)
  set_target_properties(fuzz_bytecode_ir_store PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )

  add_executable(fuzz_embed_image fuzz/fuzz_embed_image.cpp)
  target_link_libraries(fuzz_embed_image PRIVATE ski_interpreter)
  set_target_properties(fuzz_embed_image PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )

  add_executable(fuzz_embed_manifest fuzz/fuzz_embed_manifest.cpp)
  target_link_libraries(fuzz_embed_manifest PRIVATE ski_interpreter)
  set_target_properties(fuzz_embed_manifest PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )

  add_executable(fuzz_thread_transfer fuzz/fuzz_thread_transfer.cpp)
  target_link_libraries(fuzz_thread_transfer PRIVATE ski_interpreter)
  set_target_properties(fuzz_thread_transfer PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )

  add_executable(fuzz_sknp fuzz/fuzz_sknp.cpp)
  target_link_libraries(fuzz_sknp PRIVATE ski_interpreter)
  set_target_properties(fuzz_sknp PROPERTIES
    LINK_FLAGS "-fsanitize=fuzzer"
  )
endif()

add_executable(${PROJECT_NAME}
  src/app/main.cpp
  src/app/packed_image.cpp
  src/app/watch.cpp
  src/app/tools/build_tool.cpp
  src/app/tools/format_tool.cpp
  src/app/tools/get_tool.cpp
  src/app/tools/lex_tool.cpp
  src/app/tools/lex_tool.cpp
  src/app/tools/lint_tool.cpp
  src/app/tools/image_tool.cpp
  src/app/tools/seed_frontend.cpp
  src/app/tools/embed_tool.cpp
  src/app/tools/embed_pack.cpp
  src/app/tools/lsp/json_rpc.cpp
  src/app/tools/lsp/lsp_json.cpp
  src/app/tools/lsp/lsp_server.cpp
  src/app/tools/lsp/position.cpp
  src/app/tools/lsp/document_store.cpp
  src/app/tools/lsp/workspace_index.cpp
  src/app/tools/lsp_tool.cpp
  src/app/tools/test_tool.cpp
  src/app/tools/tool_analysis.cpp
)
target_include_directories(${PROJECT_NAME} PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/app
  ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
  ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins/ffi
  ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
  ${SKI_EMBEDDED_DIR}
)
target_link_libraries(${PROJECT_NAME} PRIVATE ski_builtins ski_interpreter)
if(WIN32 AND MINGW)
  # Windows defaults to a 1 MiB main-thread stack, which is exhausted before
  # the interpreter's recursion limit.  Debug frames are large enough that a
  # 1000-level recursion chain needs more than 8 MiB, so reserve 16 MiB and
  # let the interpreter's depth check fire first.
  set_property(TARGET ${PROJECT_NAME} APPEND_STRING PROPERTY
    LINK_FLAGS " -Wl,--stack,16777216")
endif()

if(SKI_COPY_RUNTIME_DLLS)
  get_filename_component(SKI_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
  # The MSYS2 runtime and third-party DLLs are not on the default DLL search
  # path, so copy everything the executable needs next to it.  The script
  # skips DLLs that ship with Windows.
  add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND}
      "-DBINARY=$<TARGET_FILE:${PROJECT_NAME}>"
      "-DDESTINATION=$<TARGET_FILE_DIR:${PROJECT_NAME}>"
      "-DEXTRA_DIRS=${SKI_COMPILER_DIR}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/copy_windows_dlls.cmake"
    COMMENT "Copying runtime DLLs next to ${PROJECT_NAME}"
    VERBATIM)
endif()

# Standalone runtimes compile the exec-host sources without the source
# frontend; these typechecker state definitions are referenced by the shared
# type/runtime helpers and normally provided by the frontend archive.
set(SKI_STANDALONE_TYPECHECK_SOURCES
  src/interpreter/typecheck_state.cpp
  src/interpreter/typecheck_generic.cpp
)

# Standalone runtimes are built alongside the CLI for every build and are
# installed with it, so `ski image pack` can always pick the matching host.
set(SKI_RUNTIME_TARGET_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/src/app
  ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
  ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins/ffi
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}
)

  # Proto / .skim runtime: runs compiled Proto images through the VM (and the
  # JIT when the main build has SKI_ENABLE_JIT=ON).  The source frontend is
  # compiled out with SKI_NO_SOURCE_FALLBACK; the SKPR Bytecode Entry
  # Transport compatibility path remains available unless disabled by env.
  add_executable(ski_bytecode_runtime
    src/app/standalone_main.cpp
    src/app/packed_image.cpp
  )
  target_include_directories(ski_bytecode_runtime PRIVATE
    ${SKI_RUNTIME_TARGET_INCLUDE_DIRS})
  target_compile_definitions(ski_bytecode_runtime PRIVATE
    SKI_NO_SOURCE_FALLBACK=1)
  add_library(ski_bytecode_runtime_objects OBJECT
    ${SKI_EXEC_HOST_SOURCES}
    ${SKI_STANDALONE_TYPECHECK_SOURCES}
  )
  target_include_directories(ski_bytecode_runtime_objects PRIVATE
    ${SKI_INTERPRETER_INCLUDE_DIRS})
  target_link_libraries(ski_bytecode_runtime_objects PRIVATE
    ski_vm
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context
  )
  target_compile_definitions(ski_bytecode_runtime_objects PRIVATE
    SKI_NO_SOURCE_FALLBACK=1)
  set_target_properties(ski_bytecode_runtime_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON)
  target_sources(ski_bytecode_runtime PRIVATE
    $<TARGET_OBJECTS:ski_bytecode_runtime_objects>)
  target_link_libraries(ski_bytecode_runtime PRIVATE
    ski_builtins
    ski_vm
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context
  )
  if(ZLIB_FOUND)
    target_link_libraries(ski_bytecode_runtime PRIVATE ZLIB::ZLIB)
  endif()

  # Native-AOT runtime: no VM interpreter and no JIT even when the build has
  # them enabled for the CLI/proto runtime.  Its entry loop requires a native
  # provider and refuses VM execution for image entry Protos.
  add_executable(ski_native_runtime
    src/app/standalone_main.cpp
    src/app/packed_image.cpp
  )
  target_include_directories(ski_native_runtime PRIVATE
    ${SKI_RUNTIME_TARGET_INCLUDE_DIRS})
  target_compile_definitions(ski_native_runtime PRIVATE
    SKI_NO_SOURCE_FALLBACK=1
    SKI_NATIVE_AOT_RUNTIME=1)
  add_library(ski_native_runtime_objects OBJECT
    ${SKI_EXEC_HOST_SOURCES}
    ${SKI_STANDALONE_TYPECHECK_SOURCES}
  )
  target_include_directories(ski_native_runtime_objects PRIVATE
    ${SKI_INTERPRETER_INCLUDE_DIRS})
  target_link_libraries(ski_native_runtime_objects PRIVATE
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context
  )
  target_compile_definitions(ski_native_runtime_objects PRIVATE
    SKI_NO_SOURCE_FALLBACK=1
    SKI_NATIVE_AOT_RUNTIME=1)
  set_target_properties(ski_native_runtime_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON)
  target_sources(ski_native_runtime PRIVATE
    $<TARGET_OBJECTS:ski_native_runtime_objects>)
  target_link_libraries(ski_native_runtime PRIVATE
    ski_builtins
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context
  )
  if(ZLIB_FOUND)
    target_link_libraries(ski_native_runtime PRIVATE ZLIB::ZLIB)
  endif()

  foreach(runtime_target IN ITEMS ski_bytecode_runtime ski_native_runtime)
    install(TARGETS ${runtime_target}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(UNIX)
      if(APPLE)
        set(_ski_sa_rpath "@executable_path;@executable_path/../lib/ski")
      else()
        set(_ski_sa_rpath "$ORIGIN;$ORIGIN/../lib/ski")
        target_link_options(${runtime_target} PRIVATE
          -Wl,--disable-new-dtags)
      endif()
      set_target_properties(${runtime_target} PROPERTIES
        BUILD_RPATH "${_ski_sa_rpath}"
        INSTALL_RPATH "${_ski_sa_rpath}")
    endif()
    if(WIN32 AND MINGW)
      set_property(TARGET ${runtime_target} APPEND_STRING PROPERTY
        LINK_FLAGS " -Wl,--stack,16777216")
    endif()
  endforeach()
  add_dependencies(${PROJECT_NAME} ski_bytecode_runtime ski_native_runtime)

  # Embedded engine object targets reuse the CLI-free exec-host objects above
  # (no source frontend); only ski_engine.cpp needs an embedded-specific build.
  set(SKI_EMBED_ENGINE_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
    ${CMAKE_CURRENT_SOURCE_DIR}/backends/common/include
    ${SKI_RUNTIME_TARGET_INCLUDE_DIRS}
  )
  add_library(ski_embed_engine_bytecode_objects OBJECT
    src/engine/ski_engine.cpp
  )
  target_include_directories(ski_embed_engine_bytecode_objects PRIVATE
    ${SKI_EMBED_ENGINE_INCLUDE_DIRS})
  target_link_libraries(ski_embed_engine_bytecode_objects PRIVATE
    ski_builtins
    ${SKI_LIBUV_TARGET}
    Boost::context)
  target_compile_definitions(ski_embed_engine_bytecode_objects PRIVATE
    SKI_ENGINE_BUILD=1
    SKI_ENGINE_EMBEDDED=1
    SKI_NO_SOURCE_FALLBACK=1)
  set_target_properties(ski_embed_engine_bytecode_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

  add_library(ski_embed_engine_native_objects OBJECT
    src/engine/ski_engine.cpp
  )
  target_include_directories(ski_embed_engine_native_objects PRIVATE
    ${SKI_EMBED_ENGINE_INCLUDE_DIRS})
  target_link_libraries(ski_embed_engine_native_objects PRIVATE
    ski_builtins
    ${SKI_LIBUV_TARGET}
    Boost::context)
  target_compile_definitions(ski_embed_engine_native_objects PRIVATE
    SKI_ENGINE_BUILD=1
    SKI_ENGINE_EMBEDDED=1
    SKI_NO_SOURCE_FALLBACK=1
    SKI_NATIVE_AOT_RUNTIME=1)
  set_target_properties(ski_embed_engine_native_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

  # The embedded native runtime statically attaches its provider and must not
  # link the dynamic provider loader.  Standalone `ski_native_runtime` keeps
  # the loader for `.skim` native images; both share the same sources.
  add_library(ski_embed_native_exec_objects OBJECT
    ${SKI_EXEC_HOST_SOURCES}
    ${SKI_STANDALONE_TYPECHECK_SOURCES}
  )
  target_include_directories(ski_embed_native_exec_objects PRIVATE
    ${SKI_INTERPRETER_INCLUDE_DIRS})
  target_link_libraries(ski_embed_native_exec_objects PRIVATE
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context
  )
  target_compile_definitions(ski_embed_native_exec_objects PRIVATE
    SKI_NO_SOURCE_FALLBACK=1
    SKI_NATIVE_AOT_RUNTIME=1
    SKI_ENGINE_EMBEDDED=1)
  set_target_properties(ski_embed_native_exec_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

  # Internal private runtime archives linked by `ski embed pack` after the
  # generated image binding / AOT provider objects.  They are never installed
  # as host-facing static libraries.
  add_library(ski_embed_runtime_bytecode STATIC
    $<TARGET_OBJECTS:ski_embed_engine_bytecode_objects>
    $<TARGET_OBJECTS:ski_bytecode_runtime_objects>)
  target_link_libraries(ski_embed_runtime_bytecode PUBLIC
    ski_builtins
    ski_vm
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context)
  add_dependencies(ski_embed_runtime_bytecode
    ski_embed_engine_bytecode_objects
    ski_bytecode_runtime_objects)

  add_library(ski_embed_runtime_native STATIC
    $<TARGET_OBJECTS:ski_embed_engine_native_objects>
    $<TARGET_OBJECTS:ski_embed_native_exec_objects>)
  target_link_libraries(ski_embed_runtime_native PUBLIC
    ski_builtins
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context)

  # Prebuilt bytecode embed runtime (no linked-in image).  Users can append a
  # .skie payload (`ski embed append`) for no-LLVM/no-linker delivery.
  set(_ski_embed_bc_exports "${CMAKE_CURRENT_BINARY_DIR}/ski_embed_bytecode_runtime.exports")
  file(WRITE "${_ski_embed_bc_exports}" "SKI_ENGINE_1 {\n  global:\n    ski_engine_*;\n  local:\n    *;\n};\n")
  add_library(ski_embed_bytecode_runtime SHARED
    $<TARGET_OBJECTS:ski_embed_engine_bytecode_objects>
    $<TARGET_OBJECTS:ski_bytecode_runtime_objects>)
  target_link_libraries(ski_embed_bytecode_runtime PRIVATE
    ski_builtins
    ski_vm
    ski_vm_support
    ski_bytecode
    ski_value_runtime
    ski_runtime
    ${SKI_LIBUV_TARGET}
    Boost::context)
  if(ZLIB_FOUND)
    target_link_libraries(ski_embed_bytecode_runtime PRIVATE ZLIB::ZLIB)
  endif()
  add_dependencies(ski_embed_bytecode_runtime
    ski_embed_engine_bytecode_objects
    ski_bytecode_runtime_objects)
  set_target_properties(ski_embed_bytecode_runtime PROPERTIES
    OUTPUT_NAME ski_embed_bytecode_runtime-${SKI_EMBED_PROFILE}
    POSITION_INDEPENDENT_CODE ON)
  if(WIN32)
    target_link_options(ski_embed_bytecode_runtime PRIVATE -static)
  elseif(APPLE)
    target_link_options(ski_embed_bytecode_runtime PRIVATE
      -Wl,-exported_symbols_list,${_ski_embed_bc_exports}.list)
    file(WRITE "${_ski_embed_bc_exports}.list" "_ski_engine_*\n")
  else()
    target_link_options(ski_embed_bytecode_runtime PRIVATE
      -Wl,--exclude-libs,ALL
      -Wl,--version-script,${_ski_embed_bc_exports})
  endif()
  add_dependencies(ski_embed_runtime_native
    ski_embed_engine_native_objects
    ski_embed_native_exec_objects)

  if(ZLIB_FOUND)
    target_link_libraries(ski_embed_runtime_bytecode PUBLIC ZLIB::ZLIB)
    target_link_libraries(ski_embed_runtime_native PUBLIC ZLIB::ZLIB)
  endif()

if(WIN32)
  target_sources(${PROJECT_NAME} PRIVATE src/app/ski.rc)
  if(TARGET ski_bytecode_runtime)
    target_sources(ski_bytecode_runtime PRIVATE src/app/ski.rc)
  endif()
  if(TARGET ski_native_runtime)
    target_sources(ski_native_runtime PRIVATE src/app/ski.rc)
  endif()
endif()

# Embedded Ski standard-library packages.  Each .ski source is turned into
# a C string at build time and imported in memory by package.cpp.
set(SKI_EMBEDDED_SOURCES
  server.ski:kStdServerSource:std_server_source.inc
  cache.ski:kStdCacheSource:std_cache_source.inc
  kv.ski:kStdKvSource:std_kv_source.inc
  metrics.ski:kStdMetricsSource:std_metrics_source.inc
  inplace.ski:kStdInplaceSource:std_inplace_source.inc
  path.ski:kStdPathSource:std_path_source.inc
  dict_key.ski:kStdDictKeySource:std_dict_key_source.inc
  ops.ski:kStdOpsSource:std_ops_source.inc
  traits.ski:kStdTraitsSource:std_traits_source.inc
  ipc.ski:kStdIpcSource:std_ipc_source.inc
  rpc.ski:kStdRpcSource:std_rpc_source.inc
  config.ski:kStdConfigSource:std_config_source.inc
  test.ski:kStdTestSource:std_test_source.inc
  syntax.ski:kStdSyntaxSource:std_syntax_source.inc
)
if(SKI_ENABLE_TENSOR)
  list(APPEND SKI_EMBEDDED_SOURCES
    array.ski:kStdArraySource:std_array_source.inc
    complex.ski:kStdComplexSource:std_complex_source.inc
    grad.ski:kStdGradSource:std_grad_source.inc
    matrix.ski:kStdMatrixSource:std_matrix_source.inc
    linalg.ski:kStdLinalgSource:std_linalg_source.inc
    vector.ski:kStdVectorSource:std_vector_source.inc
    nn.ski:kStdNnSource:std_nn_source.inc
    train.ski:kStdTrainSource:std_train_source.inc
  )
endif()
set(SKI_EMBEDDED_OUTPUTS)
foreach(entry IN LISTS SKI_EMBEDDED_SOURCES)
  string(REPLACE ":" ";" parts "${entry}")
  list(GET parts 0 source_name)
  list(GET parts 1 symbol)
  list(GET parts 2 output_name)
  set(source_path ${CMAKE_CURRENT_SOURCE_DIR}/lib/std/${source_name})
  set(output_path ${SKI_EMBEDDED_DIR}/${output_name})
  add_custom_command(
    OUTPUT ${output_path}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SKI_EMBEDDED_DIR}
    COMMAND ${CMAKE_COMMAND}
      -DINPUT=${source_path}
      -DOUTPUT=${output_path}
      -DSYMBOL=${symbol}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_source.cmake
    DEPENDS
      ${source_path}
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_source.cmake
    VERBATIM
  )
  list(APPEND SKI_EMBEDDED_OUTPUTS ${output_path})
endforeach()
add_custom_target(ski_embedded_sources DEPENDS ${SKI_EMBEDDED_OUTPUTS})
# The bytecode/image cache fingerprint must follow the actual std sources so
# editing any lib/std file invalidates stale cached artifacts.
file(GLOB_RECURSE SKI_STD_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/lib/std/*.ski)
set(SKI_STD_FINGERPRINT_OUTPUT ${SKI_EMBEDDED_DIR}/std_fingerprint.inc)
add_custom_command(
  OUTPUT ${SKI_STD_FINGERPRINT_OUTPUT}
  COMMAND ${CMAKE_COMMAND}
    -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/lib/std
    -DOUTPUT=${SKI_STD_FINGERPRINT_OUTPUT}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/std_fingerprint.cmake
  DEPENDS
    ${SKI_STD_SOURCES}
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/std_fingerprint.cmake
  VERBATIM
)
add_custom_target(ski_std_fingerprint DEPENDS ${SKI_STD_FINGERPRINT_OUTPUT})
add_dependencies(ski_exec_host ski_std_fingerprint)
set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter/bytecode_ir_store.cpp
  APPEND PROPERTY OBJECT_DEPENDS "${SKI_STD_FINGERPRINT_OUTPUT}")
# package.cpp includes the generated .inc files directly; make sure editing a
# lib/std/*.ski source rebuilds the object instead of reusing a stale string.
set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter/package.cpp
  APPEND PROPERTY OBJECT_DEPENDS "${SKI_EMBEDDED_OUTPUTS}")

# Private embedded sources are implementation details (not public packages),
# so they are intentionally excluded from check_docs_sync's package list.
set(SKI_PRIVATE_EMBEDDED_SOURCES
  internal/container_adapter.ski:kStdContainerAdapterSource:std_container_adapter_source.inc
  modules.ski:kStdModulesSource:std_modules_source.inc
)
set(SKI_PRIVATE_EMBEDDED_OUTPUTS)
foreach(entry IN LISTS SKI_PRIVATE_EMBEDDED_SOURCES)
  string(REPLACE ":" ";" parts "${entry}")
  list(GET parts 0 source_name)
  list(GET parts 1 symbol)
  list(GET parts 2 output_name)
  set(source_path ${CMAKE_CURRENT_SOURCE_DIR}/lib/std/${source_name})
  set(output_path ${SKI_EMBEDDED_DIR}/${output_name})
  add_custom_command(
    OUTPUT ${output_path}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SKI_EMBEDDED_DIR}
    COMMAND ${CMAKE_COMMAND}
      -DINPUT=${source_path}
      -DOUTPUT=${output_path}
      -DSYMBOL=${symbol}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_source.cmake
    DEPENDS
      ${source_path}
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_source.cmake
    VERBATIM
  )
  list(APPEND SKI_PRIVATE_EMBEDDED_OUTPUTS ${output_path})
endforeach()
add_custom_target(ski_private_embedded_sources
  DEPENDS ${SKI_PRIVATE_EMBEDDED_OUTPUTS})
add_dependencies(ski_exec_host ski_private_embedded_sources)
set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter/std_namespace.cpp
  APPEND PROPERTY OBJECT_DEPENDS "${SKI_PRIVATE_EMBEDDED_OUTPUTS}")

# Embedded include fragments (not standalone packages).  A package source can
# use include "path" to splice these declarations into its own scope.
set(SKI_INCLUDED_EMBEDDED_SOURCES)
set(SKI_INCLUDED_EMBEDDED_OUTPUTS)
foreach(entry IN LISTS SKI_INCLUDED_EMBEDDED_SOURCES)
  string(REPLACE ":" ";" parts "${entry}")
  list(GET parts 0 source_name)
  list(GET parts 1 symbol)
  list(GET parts 2 output_name)
  set(source_path ${CMAKE_CURRENT_SOURCE_DIR}/lib/std/${source_name})
  set(output_path ${SKI_EMBEDDED_DIR}/${output_name})
  add_custom_command(
    OUTPUT ${output_path}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SKI_EMBEDDED_DIR}
    COMMAND ${CMAKE_COMMAND}
      -DINPUT=${source_path}
      -DOUTPUT=${output_path}
      -DSYMBOL=${symbol}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_source.cmake
    DEPENDS
      ${source_path}
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_source.cmake
    VERBATIM
  )
  list(APPEND SKI_INCLUDED_EMBEDDED_OUTPUTS ${output_path})
endforeach()
add_custom_target(ski_included_embedded_sources
  DEPENDS ${SKI_INCLUDED_EMBEDDED_OUTPUTS})
add_dependencies(ski_exec_host ski_included_embedded_sources)
set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter/embedded_includes.cpp
  APPEND PROPERTY OBJECT_DEPENDS "${SKI_INCLUDED_EMBEDDED_OUTPUTS}")

option(SKI_ENABLE_TLS "Enable TLS support (requires OpenSSL)" ON)
if(SKI_ENABLE_TLS)
  find_package(OpenSSL QUIET)
  if(OpenSSL_FOUND)
    target_sources(ski_builtins PRIVATE src/builtins/tls.cpp)
    target_compile_definitions(ski_builtins PRIVATE SKI_ENABLE_TLS=1)
    target_compile_definitions(ski_frontend PRIVATE SKI_ENABLE_TLS=1)
    target_compile_definitions(ski_exec_host PRIVATE SKI_ENABLE_TLS=1)
    target_link_libraries(ski_builtins PUBLIC
      OpenSSL::SSL
      OpenSSL::Crypto
    )
  else()
    message(STATUS "OpenSSL not found; std.tls is disabled")
  endif()
endif()

if(SKI_ENABLE_COMPRESSION)
  find_package(ZLIB QUIET)
  if(ZLIB_FOUND)
    target_compile_definitions(ski_builtins PRIVATE SKI_ENABLE_ZLIB=1)
    target_link_libraries(ski_builtins PUBLIC ZLIB::ZLIB)
  else()
    message(STATUS "zlib not found; gzip/deflate decompression is disabled")
  endif()
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(BROTLIDEC QUIET IMPORTED_TARGET libbrotlidec)
  endif()
  if(BROTLIDEC_FOUND)
    target_compile_definitions(ski_builtins PRIVATE SKI_ENABLE_BROTLI=1)
    set(_ski_brotli_target PkgConfig::BROTLIDEC)
    if(_ski_win_static_deps)
      ski_pkg_static_target(BROTLIDEC ski_brotlidec_static)
      set(_ski_brotli_target ski_brotlidec_static)
    endif()
    target_link_libraries(ski_builtins PUBLIC ${_ski_brotli_target})
  else()
    message(STATUS "brotli decoder not found; br decompression is disabled")
  endif()
endif()

option(SKI_ENABLE_HTTP2 "Enable the HTTP/2 backend (requires nghttp2)" ON)
if(SKI_ENABLE_HTTP2)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(NGHTTP2 QUIET IMPORTED_TARGET libnghttp2)
  endif()
  if(NGHTTP2_FOUND)
    target_sources(ski_builtins PRIVATE
      src/builtins/http2.cpp
      src/builtins/http2_util.cpp
      src/builtins/http2_api.cpp
      src/builtins/http2_server.cpp
      src/builtins/http2_client.cpp)
    target_compile_definitions(ski_builtins PRIVATE SKI_ENABLE_HTTP2=1)
    if(_ski_win_static_deps)
      target_compile_definitions(ski_builtins PRIVATE NGHTTP2_STATICLIB=1)
    endif()
    target_compile_definitions(ski_frontend PRIVATE SKI_ENABLE_HTTP2=1)
    target_compile_definitions(ski_exec_host PRIVATE SKI_ENABLE_HTTP2=1)
    set(_ski_http2_target PkgConfig::NGHTTP2)
    if(_ski_win_static_deps)
      ski_pkg_static_target(NGHTTP2 ski_nghttp2_static)
      set(_ski_http2_target ski_nghttp2_static)
    endif()
    target_link_libraries(ski_builtins PUBLIC ${_ski_http2_target})
  else()
    message(STATUS "nghttp2 not found; HTTP/2 client support is disabled")
  endif()
endif()

option(SKI_ENABLE_FFI "Enable the optional std.ffi module (requires libffi)" ON)
if(SKI_ENABLE_FFI)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(LIBFFI QUIET IMPORTED_TARGET libffi)
  endif()
  if(LIBFFI_FOUND)
    if(LIBFFI_VERSION VERSION_LESS 3.3)
      message(FATAL_ERROR
        "std.ffi requires libffi >= 3.3 for layout validation; "
        "use -DSKI_ENABLE_FFI=OFF or install a newer libffi")
    endif()
    target_sources(ski_builtins PRIVATE
                   src/builtins/ffi/ffi.cpp
                   src/builtins/ffi/ffi_types.cpp
                   src/builtins/ffi/ffi_value.cpp
                   src/builtins/ffi/ffi_marshal.cpp
                   src/builtins/ffi/ffi_callbacks.cpp
                   src/builtins/ffi/ffi_manifest.cpp
                   src/builtins/ffi/ffi_check.cpp)
    target_compile_definitions(ski_builtins PRIVATE SKI_ENABLE_FFI=1)
    target_compile_definitions(ski_frontend PRIVATE SKI_ENABLE_FFI=1)
    target_compile_definitions(ski_exec_host PRIVATE SKI_ENABLE_FFI=1)
    target_compile_definitions(${PROJECT_NAME} PRIVATE SKI_ENABLE_FFI=1)
    set(_ski_ffi_target PkgConfig::LIBFFI)
    if(_ski_win_static_deps)
      ski_pkg_static_target(LIBFFI ski_libffi_static)
      set(_ski_ffi_target ski_libffi_static)
    endif()
    target_link_libraries(ski_builtins PUBLIC ${_ski_ffi_target})
  else()
    message(STATUS "libffi not found; std.ffi is disabled")
  endif()
endif()

option(SKI_ENABLE_ROCKSDB
  "Enable the optional std.kv RocksDB backend when the client library is available" ON)
option(SKI_ENABLE_LEVELDB
  "Enable the optional std.kv LevelDB backend when the client library is available" ON)
option(SKI_ENABLE_SQLITE "Enable the optional std.db SQLite driver" ON)
option(SKI_ENABLE_POSTGRES
  "Enable the optional std.db PostgreSQL driver when libpq is available" ON)
option(SKI_ENABLE_MYSQL
  "Enable the optional std.db MySQL/MariaDB driver when a client is available" ON)

if(SKI_ENABLE_ROCKSDB)
  find_path(ROCKSDB_INCLUDE_DIR NAMES rocksdb/db.h)
  find_library(ROCKSDB_LIBRARY NAMES rocksdb)
  if(ROCKSDB_INCLUDE_DIR AND ROCKSDB_LIBRARY)
    target_include_directories(ski_builtins PRIVATE
      ${ROCKSDB_INCLUDE_DIR})
    target_compile_definitions(ski_builtins PRIVATE
      SKI_ENABLE_ROCKSDB=1)
    target_link_libraries(ski_builtins PUBLIC ${ROCKSDB_LIBRARY})
    message(STATUS "RocksDB backend enabled (${ROCKSDB_LIBRARY})")
  else()
    message(STATUS
      "RocksDB not found; std.kv rocksdb backend is disabled")
  endif()
endif()

if(SKI_ENABLE_LEVELDB)
  find_path(LEVELDB_INCLUDE_DIR NAMES leveldb/db.h)
  find_library(LEVELDB_LIBRARY NAMES leveldb)
  if(LEVELDB_INCLUDE_DIR AND LEVELDB_LIBRARY)
    target_include_directories(ski_builtins PRIVATE
      ${LEVELDB_INCLUDE_DIR})
    target_compile_definitions(ski_builtins PRIVATE
      SKI_ENABLE_LEVELDB=1)
    target_link_libraries(ski_builtins PUBLIC ${LEVELDB_LIBRARY})
    message(STATUS "LevelDB backend enabled (${LEVELDB_LIBRARY})")
  else()
    message(STATUS
      "LevelDB not found; std.kv leveldb backend is disabled")
  endif()
endif()

set(SKI_DB_ENABLED OFF)
if(SKI_ENABLE_SQLITE)
  find_path(SQLITE3_INCLUDE_DIR NAMES sqlite3.h)
  find_library(SQLITE3_LIBRARY NAMES sqlite3 libsqlite3)
  if(SQLITE3_INCLUDE_DIR AND SQLITE3_LIBRARY)
    target_sources(ski_builtins PRIVATE src/builtins/db_sqlite.cpp)
    target_include_directories(ski_builtins PRIVATE
      ${SQLITE3_INCLUDE_DIR})
    target_compile_definitions(ski_builtins PRIVATE
      SKI_ENABLE_SQLITE=1)
    target_link_libraries(ski_builtins PUBLIC ${SQLITE3_LIBRARY})
    set(SKI_DB_ENABLED ON)
  else()
    message(STATUS "sqlite3 not found; std.db SQLite driver is disabled")
  endif()
endif()

if(SKI_ENABLE_POSTGRES)
  find_package(PostgreSQL QUIET)
  if(PostgreSQL_FOUND)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES "${PostgreSQL_INCLUDE_DIRS}")
    set(CMAKE_REQUIRED_LIBRARIES "${PostgreSQL_LIBRARIES}")
    check_cxx_source_compiles([[
      #include <libpq-fe.h>
      int main() {
        PQconninfoOption *options = PQconndefaults();
        if (options)
          PQconninfoFree(options);
        return 0;
      }
    ]] SKI_POSTGRES_LINKABLE)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(SKI_POSTGRES_LINKABLE)
      target_sources(ski_builtins PRIVATE src/builtins/db_postgres.cpp)
      target_include_directories(ski_builtins PRIVATE
        ${PostgreSQL_INCLUDE_DIRS})
      target_compile_definitions(ski_builtins PRIVATE
        SKI_ENABLE_POSTGRES=1)
      target_link_libraries(ski_builtins PUBLIC
        ${PostgreSQL_LIBRARIES})
      set(SKI_DB_ENABLED ON)
    else()
      message(STATUS
        "PostgreSQL client is not linkable with this toolchain; "
        "std.db PostgreSQL driver is disabled")
    endif()
  else()
    message(STATUS
      "PostgreSQL client not found; std.db PostgreSQL driver is disabled")
  endif()
endif()

if(SKI_ENABLE_MYSQL)
  find_path(MYSQL_INCLUDE_DIR NAMES mysql.h PATH_SUFFIXES mysql mariadb)
  find_library(MYSQL_CLIENT_LIBRARY NAMES mariadb mysqlclient libmysql)
  if(MYSQL_INCLUDE_DIR AND MYSQL_CLIENT_LIBRARY)
    target_sources(ski_builtins PRIVATE src/builtins/db_mysql.cpp)
    target_include_directories(ski_builtins PRIVATE
      ${MYSQL_INCLUDE_DIR})
    target_compile_definitions(ski_builtins PRIVATE
      SKI_ENABLE_MYSQL=1)
    target_link_libraries(ski_builtins PUBLIC
      ${MYSQL_CLIENT_LIBRARY})
    set(SKI_DB_ENABLED ON)
  else()
    message(STATUS
      "MySQL/MariaDB client not found; std.db MySQL driver is disabled")
  endif()
endif()

if(SKI_DB_ENABLED)
  target_sources(ski_builtins PRIVATE src/builtins/db.cpp)
  target_compile_definitions(ski_builtins PRIVATE SKI_ENABLE_DB=1)
  target_compile_definitions(ski_frontend PRIVATE SKI_ENABLE_DB=1)
  target_compile_definitions(ski_exec_host PRIVATE SKI_ENABLE_DB=1)
endif()

# Optional example native module used to validate the plugin ABI against a
# real C library.  It is never required to build or run Ski itself.
set(SKI_MYSQL_PLUGIN_FOUND OFF)
if(SKI_BUILD_MYSQL_PLUGIN AND UNIX)
  find_path(MYSQL_INCLUDE_DIR NAMES mysql.h PATH_SUFFIXES mysql mariadb)
  find_library(MYSQL_CLIENT_LIBRARY NAMES mysqlclient mariadb libmysql)
  if(MYSQL_INCLUDE_DIR AND MYSQL_CLIENT_LIBRARY)
    add_library(ski_mysql_module SHARED
      examples/mysql/native/mysql_module.cpp
    )
    target_include_directories(ski_mysql_module PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
      ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
      ${MYSQL_INCLUDE_DIR}
    )
    target_link_libraries(ski_mysql_module PRIVATE ${MYSQL_CLIENT_LIBRARY})
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(ski_mysql_module PRIVATE -Wall -Wextra)
    endif()
    set_target_properties(ski_mysql_module PROPERTIES
      OUTPUT_NAME ski_mysql_module
    )
    set(SKI_MYSQL_PLUGIN_FOUND ON)
    message(STATUS "MySQL example plugin enabled (${MYSQL_CLIENT_LIBRARY})")
  else()
    message(WARNING
      "SKI_BUILD_MYSQL_PLUGIN is ON but MySQL client headers/library "
      "were not found; the example plugin and its test are disabled")
  endif()
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  foreach(ski_target ski_platform ski_runtime ski_bytecode
                       ski_value_runtime ski_vm_support ski_frontend
                       ski_exec_host ski_builtins ${PROJECT_NAME})
    target_compile_options(${ski_target} PRIVATE -Wall -Wextra)
  endforeach()
  foreach(_runtime_objects IN ITEMS
            ski_bytecode_runtime_objects ski_native_runtime_objects)
    if(TARGET ${_runtime_objects})
      target_compile_options(${_runtime_objects} PRIVATE -Wall -Wextra)
    endif()
  endforeach()
endif()

# Both runtime exec hosts are compiled from the same sources as ski_exec_host,
# so they must see the same feature definitions (zlib, TLS, FFI, DB, ...) and
# generated sources.  The native-AOT runtime intentionally drops the JIT
# definitions even when the main build enables JIT.
if(TARGET ski_bytecode_runtime_objects OR TARGET ski_native_runtime_objects)
  get_target_property(_ski_eh_definitions ski_exec_host COMPILE_DEFINITIONS)
  if(TARGET ski_bytecode_runtime_objects)
    if(_ski_eh_definitions)
      target_compile_definitions(ski_bytecode_runtime_objects PRIVATE
        ${_ski_eh_definitions})
    endif()
    add_dependencies(ski_bytecode_runtime_objects
      ski_generated_parser
      ski_embedded_sources
      ski_private_embedded_sources
      ski_included_embedded_sources
      ski_std_fingerprint
    )
  endif()
  if(TARGET ski_embed_engine_bytecode_objects)
    if(_ski_eh_definitions)
      target_compile_definitions(ski_embed_engine_bytecode_objects PRIVATE
        ${_ski_eh_definitions})
    endif()
    add_dependencies(ski_embed_engine_bytecode_objects
      ski_generated_parser
      ski_embedded_sources
      ski_private_embedded_sources
      ski_included_embedded_sources
      ski_std_fingerprint)
  endif()
  if(TARGET ski_embed_engine_native_objects)
    if(_ski_eh_definitions)
      set(_ski_embed_native_definitions ${_ski_eh_definitions})
      list(REMOVE_ITEM _ski_embed_native_definitions "SKI_ENABLE_JIT=1")
      target_compile_definitions(ski_embed_engine_native_objects PRIVATE
        ${_ski_embed_native_definitions})
    endif()
    add_dependencies(ski_embed_engine_native_objects
      ski_generated_parser
      ski_embedded_sources
      ski_private_embedded_sources
      ski_included_embedded_sources
      ski_std_fingerprint)
  endif()
  if(TARGET ski_embed_native_exec_objects)
    if(_ski_eh_definitions)
      set(_ski_embed_native_exec_definitions ${_ski_eh_definitions})
      list(REMOVE_ITEM _ski_embed_native_exec_definitions
        "SKI_ENABLE_JIT=1")
      target_compile_definitions(ski_embed_native_exec_objects PRIVATE
        ${_ski_embed_native_exec_definitions})
    endif()
    add_dependencies(ski_embed_native_exec_objects
      ski_generated_parser
      ski_embedded_sources
      ski_private_embedded_sources
      ski_included_embedded_sources
      ski_std_fingerprint
    )
  endif()
  if(TARGET ski_native_runtime_objects)
    if(_ski_eh_definitions)
      set(_ski_native_runtime_definitions ${_ski_eh_definitions})
      list(REMOVE_ITEM _ski_native_runtime_definitions
        "SKI_ENABLE_JIT=1")
      target_compile_definitions(ski_native_runtime_objects PRIVATE
        ${_ski_native_runtime_definitions})
    endif()
    add_dependencies(ski_native_runtime_objects
      ski_generated_parser
      ski_embedded_sources
      ski_private_embedded_sources
      ski_included_embedded_sources
      ski_std_fingerprint
    )
  endif()
endif()

if(UNIX)
  target_link_libraries(ski_runtime PUBLIC m)
endif()

if(WIN32)
  target_link_libraries(ski_builtins PUBLIC ws2_32 shell32)
  if(_ski_win_static_deps)
    # Static OpenSSL / Windows libraries need the system crypto providers.
    target_link_libraries(ski_builtins PUBLIC bcrypt crypt32)
  endif()
endif()

if(APPLE)
  find_library(SKI_CORE_SERVICES_LIBRARY CoreServices REQUIRED)
  find_library(SKI_CORE_FOUNDATION_LIBRARY CoreFoundation REQUIRED)
  target_link_libraries(ski_builtins PUBLIC
    ${SKI_CORE_SERVICES_LIBRARY}
    ${SKI_CORE_FOUNDATION_LIBRARY}
  )
endif()

# ---------------------------------------------------------------------------
# Private embedded runtime payload for `ski embed pack`
# ---------------------------------------------------------------------------
set(SKI_EMBED_SDK_HEADER_INC
  ${SKI_EMBEDDED_DIR}/ski_engine_header.inc)
set(SKI_EMBED_SDK_LICENSE_INC
  ${SKI_EMBEDDED_DIR}/ski_license_text.inc)
add_custom_command(
  OUTPUT ${SKI_EMBED_SDK_HEADER_INC}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${SKI_EMBEDDED_DIR}
  COMMAND ${CMAKE_COMMAND}
    -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/src/engine/ski_engine.h
    -DOUTPUT=${SKI_EMBED_SDK_HEADER_INC}
    -DSYMBOL=kSkiEnginePublicHeader
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_asset.cmake
  DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/engine/ski_engine.h
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_asset.cmake
  VERBATIM)
add_custom_command(
  OUTPUT ${SKI_EMBED_SDK_LICENSE_INC}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${SKI_EMBEDDED_DIR}
  COMMAND ${CMAKE_COMMAND}
    -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
    -DOUTPUT=${SKI_EMBED_SDK_LICENSE_INC}
    -DSYMBOL=kSkiEmbeddedLicenseText
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_asset.cmake
  DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_asset.cmake
  VERBATIM)
add_custom_target(ski_embed_sdk_assets
  DEPENDS ${SKI_EMBED_SDK_HEADER_INC} ${SKI_EMBED_SDK_LICENSE_INC})
add_dependencies(${PROJECT_NAME} ski_embed_sdk_assets)
set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/app/tools/embed_pack.cpp
  APPEND PROPERTY OBJECT_DEPENDS
  "${SKI_EMBED_SDK_HEADER_INC};${SKI_EMBED_SDK_LICENSE_INC}")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(SKI_EMBED_ARCH "arm64")
else()
  set(SKI_EMBED_ARCH "x86_64")
endif()
if(WIN32)
  set(SKI_EMBED_OS "windows")
elseif(APPLE)
  set(SKI_EMBED_OS "macos")
else()
  set(SKI_EMBED_OS "linux")
endif()
set(SKI_EMBED_PLATFORM_TAG "${SKI_EMBED_OS}-${SKI_EMBED_ARCH}")
set(SKI_EMBED_TOOLCHAIN "${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}")

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_runtime_collect.cmake)

add_executable(ski_embed_runtime_metadata
  src/app/embed_runtime_metadata.cpp
  src/runtime/sha256.cpp
)
target_include_directories(ski_embed_runtime_metadata PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/backends/common/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
  ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  ${CMAKE_CURRENT_BINARY_DIR}/embedded
)
target_compile_definitions(ski_embed_runtime_metadata PRIVATE
  SKI_BUILD_VERSION="${SKI_VERSION}"
  SKI_PROFILE_NAME="${SKI_EMBED_PROFILE}"
  SKI_PROFILE_ID=${SKI_PROFILE_ID}
  ${SKI_FEATURE_DEFINITIONS}
)
if(DEFINED _ski_eh_definitions)
  target_compile_definitions(ski_embed_runtime_metadata PRIVATE
    ${_ski_eh_definitions})
endif()
add_dependencies(ski_embed_runtime_metadata ski_std_fingerprint)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(ski_embed_runtime_metadata PRIVATE -Wall -Wextra)
endif()

if(TARGET ski_embed_runtime_bytecode AND TARGET ski_embed_runtime_native)
  ski_embed_collect_runtime_links(
    _ski_embed_bc_tokens _ski_embed_bc_targets _ski_embed_bc_paths
    ski_embed_runtime_bytecode)
  ski_embed_collect_runtime_links(
    _ski_embed_na_tokens _ski_embed_na_targets _ski_embed_na_paths
    ski_embed_runtime_native)

  set(_ski_embed_all_targets
    ${_ski_embed_bc_targets} ${_ski_embed_na_targets})
  list(REMOVE_DUPLICATES _ski_embed_all_targets)
  set(_ski_embed_all_paths
    ${_ski_embed_bc_paths} ${_ski_embed_na_paths})
  list(REMOVE_DUPLICATES _ski_embed_all_paths)

  set(_ski_embed_plan "")
  foreach(_tgt IN LISTS _ski_embed_all_targets)
    string(APPEND _ski_embed_plan
      "copy_target\t${_tgt}\t$<TARGET_FILE:${_tgt}>\n")
  endforeach()
  foreach(_path IN LISTS _ski_embed_all_paths)
    string(APPEND _ski_embed_plan "copy_path\t${_path}\n")
  endforeach()
  foreach(_token IN LISTS _ski_embed_bc_tokens)
    string(APPEND _ski_embed_plan "link_bytecode\t${_token}\n")
  endforeach()
  foreach(_token IN LISTS _ski_embed_na_tokens)
    string(APPEND _ski_embed_plan "link_native\t${_token}\n")
  endforeach()

  set(SKI_EMBED_RUNTIME_ROOT
    ${CMAKE_CURRENT_BINARY_DIR}/embed-runtime)
  set(SKI_EMBED_RUNTIME_DIR
    ${SKI_EMBED_RUNTIME_ROOT}/${SKI_EMBED_PLATFORM_TAG}/${SKI_EMBED_PROFILE})
  set(SKI_EMBED_RUNTIME_PLAN
    ${CMAKE_CURRENT_BINARY_DIR}/embed-runtime-plan-${SKI_EMBED_PROFILE}.txt)
  set(SKI_EMBED_RUNTIME_METADATA
    ${CMAKE_CURRENT_BINARY_DIR}/embed-runtime-metadata-${SKI_EMBED_PROFILE}.txt)
  set(SKI_EMBED_RUNTIME_MANIFEST
    ${SKI_EMBED_RUNTIME_DIR}/runtime-manifest.json)
  file(GENERATE OUTPUT "${SKI_EMBED_RUNTIME_PLAN}"
       CONTENT "${_ski_embed_plan}")

  set(_ski_embed_payload_deps ski_embed_runtime_metadata)
  foreach(_tgt IN LISTS _ski_embed_all_targets)
    get_target_property(_imported "${_tgt}" IMPORTED)
    if(NOT _imported)
      list(APPEND _ski_embed_payload_deps "${_tgt}")
    endif()
  endforeach()

  add_custom_command(
    OUTPUT "${SKI_EMBED_RUNTIME_MANIFEST}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SKI_EMBED_RUNTIME_DIR}"
    COMMAND $<TARGET_FILE:ski_embed_runtime_metadata>
            "${SKI_EMBED_RUNTIME_METADATA}"
    COMMAND ${CMAKE_COMMAND}
      -DPAYLOAD_DIR=${SKI_EMBED_RUNTIME_DIR}
      -DPLAN_FILE=${SKI_EMBED_RUNTIME_PLAN}
      -DMETADATA_FILE=${SKI_EMBED_RUNTIME_METADATA}
      -DPROFILE=${SKI_EMBED_PROFILE}
      -DTARGET_OS=${SKI_EMBED_OS}
      -DTARGET_ARCH=${SKI_EMBED_ARCH}
      -DTARGET_TAG=${SKI_EMBED_PLATFORM_TAG}
      -DTOOLCHAIN=${SKI_EMBED_TOOLCHAIN}
      -DOBJCOPY=${CMAKE_OBJCOPY}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_runtime_payload.cmake
    DEPENDS
      ${_ski_embed_payload_deps}
      ${SKI_EMBED_RUNTIME_PLAN}
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_runtime_payload.cmake
    VERBATIM)
  add_custom_target(ski_embed_runtime_payload
    DEPENDS "${SKI_EMBED_RUNTIME_MANIFEST}")
  add_dependencies(${PROJECT_NAME} ski_embed_runtime_payload)
endif()

# Optional host-op backends.  OpenBLAS uses the same toolchain as the main
# program; CUDA is a standalone MSVC+nvcc subproject under backends/cuda.
if(SKI_BUILD_OPENBLAS_PLUGIN)
  add_subdirectory(backends/openblas)
endif()

include(CTest)
if(BUILD_TESTING)
  # Static native-module example used by the ABI regression tests.  Keep it
  # out of production builds; it is only linked when tests are enabled.
  target_sources(ski_builtins PRIVATE
    tests/native/example_binding.cpp
  )
  target_include_directories(ski_builtins PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/native
  )
  target_compile_definitions(ski_builtins PRIVATE
    SKI_ENABLE_EXAMPLE_MODULE=1
  )

  add_executable(http1_parser_test
    tests/test_http1_parser.cpp
    src/builtins/http1_parser.cpp
  )
  target_link_libraries(http1_parser_test PRIVATE ski_llhttp)
  target_include_directories(http1_parser_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(http1_parser_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME http1_parser_test COMMAND http1_parser_test)
  set_tests_properties(http1_parser_test PROPERTIES LABELS "core")

  add_executable(repl_ui_test
    tests/test_repl_ui.cpp
    src/interpreter/completion_index.cpp
    src/interpreter/repl_ui.cpp
  )
  target_include_directories(repl_ui_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/backends/common/include
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(repl_ui_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME repl_ui_test COMMAND repl_ui_test)
  set_tests_properties(repl_ui_test PROPERTIES LABELS "core")

  add_executable(lexer_test
    tests/test_lexer.cpp
  )
  target_link_libraries(lexer_test PRIVATE ski_interpreter)
  target_include_directories(lexer_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(lexer_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME lexer_test COMMAND lexer_test)
  set_tests_properties(lexer_test PROPERTIES LABELS "core")

  add_executable(frame_values_test
    tests/test_frame_values.cpp
  )
  target_link_libraries(frame_values_test PRIVATE ski_value_runtime)
  target_include_directories(frame_values_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(frame_values_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME frame_values_test COMMAND frame_values_test)
  set_tests_properties(frame_values_test PROPERTIES LABELS "core")

  add_executable(static_type_test
    tests/test_static_type.cpp
  )
  target_link_libraries(static_type_test PRIVATE ski_interpreter)
  target_include_directories(static_type_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(static_type_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME static_type_test COMMAND static_type_test)
  set_tests_properties(static_type_test PROPERTIES LABELS "core")

  add_executable(builtin_registry_test
    tests/test_builtin_registry.cpp
  )
  target_link_libraries(builtin_registry_test PRIVATE ski_interpreter)
  target_include_directories(builtin_registry_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(builtin_registry_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME builtin_registry_test COMMAND builtin_registry_test)
  set_tests_properties(builtin_registry_test PROPERTIES LABELS "core")

  add_executable(type_text_parser_test
    tests/test_type_text_parser.cpp
  )
  target_link_libraries(type_text_parser_test PRIVATE ski_interpreter)
  target_include_directories(type_text_parser_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(type_text_parser_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME type_text_parser_test COMMAND type_text_parser_test)
  set_tests_properties(type_text_parser_test PROPERTIES LABELS "core")

  add_executable(bytecode_verifier_test
    tests/test_bytecode_verifier.cpp
  )
  target_link_libraries(bytecode_verifier_test PRIVATE ski_bytecode)
  target_include_directories(bytecode_verifier_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bytecode_verifier_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME bytecode_verifier_test COMMAND bytecode_verifier_test)
  set_tests_properties(bytecode_verifier_test PROPERTIES LABELS "core")

  add_executable(ir_type_analysis_test
    tests/test_ir_type_analysis.cpp
  )
  target_link_libraries(ir_type_analysis_test PRIVATE ski_bytecode)
  target_include_directories(ir_type_analysis_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ir_type_analysis_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME ir_type_analysis_test COMMAND ir_type_analysis_test)
  set_tests_properties(ir_type_analysis_test PROPERTIES LABELS "core")

  add_executable(runtime_link_test
    tests/test_runtime_link.cpp
  )
  target_link_libraries(runtime_link_test PRIVATE ski_runtime)
  target_include_directories(runtime_link_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(runtime_link_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME runtime_link_test COMMAND runtime_link_test)
  set_tests_properties(runtime_link_test PROPERTIES LABELS "core")

  add_executable(gc_roots_test
    tests/test_gc_roots.cpp
  )
  target_link_libraries(gc_roots_test PRIVATE ski_value_runtime)
  target_include_directories(gc_roots_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gc_roots_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME gc_roots_test COMMAND gc_roots_test)
  set_tests_properties(gc_roots_test PROPERTIES LABELS "core")

  add_executable(vm_link_test
    tests/test_vm_link.cpp
  )
  target_link_libraries(vm_link_test PRIVATE ski_vm)
  target_include_directories(vm_link_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(vm_link_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME vm_link_test COMMAND vm_link_test)
  set_tests_properties(vm_link_test PROPERTIES LABELS "core")

  # Minimal native-provider experiment: Proto -> LLVM IR -> relocatable
  # object, loaded by native_provider's in-process object loader.
  # Only runs where a clang driver is available; LLVM itself is not linked.
  # Minimal native-provider experiment: Proto -> LLVM IR -> relocatable
  # object, loaded by native_provider's in-process object loader.
  # Only runs where a clang driver is available; LLVM itself is not linked.
  find_program(SKI_CLANG_EXECUTABLE NAMES clang)
  find_program(SKI_OPT_EXECUTABLE NAMES opt)
  find_program(SKI_LLC_EXECUTABLE NAMES llc)
  if(SKI_CLANG_EXECUTABLE AND NOT WIN32)
    add_executable(aot_probe_test
      tests/test_aot_probe.cpp
    )
    target_link_libraries(aot_probe_test PRIVATE
      ski_builtins
      ski_interpreter
      ${CMAKE_DL_LIBS}
    )
    target_include_directories(aot_probe_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/builtins
      ${CMAKE_CURRENT_SOURCE_DIR}/src/interpreter
      ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
      ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    )
    target_compile_definitions(aot_probe_test PRIVATE
      SKI_CLANG_PATH="${SKI_CLANG_EXECUTABLE}")
    if(SKI_OPT_EXECUTABLE)
      target_compile_definitions(aot_probe_test PRIVATE
        SKI_OPT_PATH="${SKI_OPT_EXECUTABLE}")
    endif()
    if(SKI_LLC_EXECUTABLE)
      target_compile_definitions(aot_probe_test PRIVATE
        SKI_LLC_PATH="${SKI_LLC_EXECUTABLE}")
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(aot_probe_test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME aot_probe_test COMMAND aot_probe_test)
    set_tests_properties(aot_probe_test PROPERTIES LABELS "core")
  endif()

  add_executable(tensor_kernel_test
    tests/test_tensor_kernels.cpp
  )
  target_link_libraries(tensor_kernel_test PRIVATE ski_runtime)
  target_include_directories(tensor_kernel_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    ${CMAKE_CURRENT_BINARY_DIR}
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(tensor_kernel_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME tensor_kernel_test COMMAND tensor_kernel_test)
  set_tests_properties(tensor_kernel_test PROPERTIES LABELS "core")

  add_executable(tensor_view_abi_test
    tests/test_tensor_view_abi.cpp
    tests/test_tensor_view_abi_c.c
  )
  target_link_libraries(tensor_view_abi_test PRIVATE ski_runtime)
  target_include_directories(tensor_view_abi_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/backends/common/include
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(tensor_view_abi_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME tensor_view_abi_test COMMAND tensor_view_abi_test)
  set_tests_properties(tensor_view_abi_test PROPERTIES LABELS "core")

  add_executable(engine_c_api_test
    tests/test_engine_c_api.cpp
    tests/test_engine_c_header.c
  )
  target_link_libraries(engine_c_api_test PRIVATE ski_engine)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(engine_c_api_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME engine_c_api_test COMMAND engine_c_api_test)
  set_tests_properties(engine_c_api_test PROPERTIES
    LABELS "core"
    ENVIRONMENT "SKI_VM=0"
  )
  add_test(NAME engine_c_api_test_vm COMMAND engine_c_api_test)
  set_tests_properties(engine_c_api_test_vm PROPERTIES
    LABELS "core"
    ENVIRONMENT "SKI_VM=1"
  )

  add_executable(embed_image_test
    tests/test_embed_image.cpp
  )
  target_link_libraries(embed_image_test PRIVATE ski_interpreter)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(embed_image_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME embed_image_test COMMAND embed_image_test)
  set_tests_properties(embed_image_test PROPERTIES LABELS "core")

  if(TARGET ski_embed_engine_bytecode_objects)
    set(SKI_EMBED_ENGINE_TEST_IMAGE
      ${CMAKE_CURRENT_BINARY_DIR}/embed_engine_test.skie)
    add_custom_command(
      OUTPUT ${SKI_EMBED_ENGINE_TEST_IMAGE}
      COMMAND $<TARGET_FILE:${PROJECT_NAME}> embed build
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/embed_engine_app.ski
        --entry main -o ${SKI_EMBED_ENGINE_TEST_IMAGE}
      DEPENDS
        ${PROJECT_NAME}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/embed_engine_app.ski
      VERBATIM)
    add_custom_target(ski_embed_engine_test_image
      DEPENDS ${SKI_EMBED_ENGINE_TEST_IMAGE})
    add_executable(embed_engine_bytecode_test
      tests/test_embed_engine.cpp)
    target_include_directories(embed_engine_bytecode_test PRIVATE
      ${SKI_EMBED_ENGINE_INCLUDE_DIRS})
    target_sources(embed_engine_bytecode_test PRIVATE
      $<TARGET_OBJECTS:ski_embed_engine_bytecode_objects>
      $<TARGET_OBJECTS:ski_bytecode_runtime_objects>)
    target_link_libraries(embed_engine_bytecode_test PRIVATE
      ski_builtins
      ski_vm
      ski_bytecode
      ski_value_runtime
      ski_runtime
      ${SKI_LIBUV_TARGET}
      Boost::context)
    if(ZLIB_FOUND)
      target_link_libraries(embed_engine_bytecode_test PRIVATE ZLIB::ZLIB)
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(embed_engine_bytecode_test PRIVATE -Wall -Wextra)
    endif()
    add_dependencies(embed_engine_bytecode_test ski_embed_engine_test_image)
    add_test(NAME embed_engine_bytecode_test
      COMMAND embed_engine_bytecode_test ${SKI_EMBED_ENGINE_TEST_IMAGE})
    set_tests_properties(embed_engine_bytecode_test PROPERTIES
      LABELS "core"
      ENVIRONMENT "SKI_VM=1")

    if(TARGET ski_embed_engine_native_objects AND TARGET ski_embed_native_exec_objects
       AND SKI_OPT_EXECUTABLE AND SKI_LLC_EXECUTABLE)
      add_executable(embed_native_provider_builder
        tests/embed_native_provider_builder.cpp)
      target_link_libraries(embed_native_provider_builder PRIVATE
        ski_interpreter)
      if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embed_native_provider_builder PRIVATE
          -Wall -Wextra)
      endif()
      set(SKI_EMBED_NATIVE_PROVIDER_OBJECT
        ${CMAKE_CURRENT_BINARY_DIR}/embed_engine_test_provider.o)
      set(SKI_EMBED_NATIVE_BINDING_SOURCE
        ${CMAKE_CURRENT_BINARY_DIR}/embed_engine_test_binding.cpp)
      add_custom_command(
        OUTPUT
          ${SKI_EMBED_NATIVE_PROVIDER_OBJECT}
          ${SKI_EMBED_NATIVE_BINDING_SOURCE}
        COMMAND $<TARGET_FILE:embed_native_provider_builder>
          ${SKI_EMBED_ENGINE_TEST_IMAGE}
          ${SKI_EMBED_NATIVE_PROVIDER_OBJECT}
          ${SKI_EMBED_NATIVE_BINDING_SOURCE}
          main
        DEPENDS
          embed_native_provider_builder
          ${SKI_EMBED_ENGINE_TEST_IMAGE}
        VERBATIM)
      add_custom_target(ski_embed_native_provider_fixture
        DEPENDS
          ${SKI_EMBED_NATIVE_PROVIDER_OBJECT}
          ${SKI_EMBED_NATIVE_BINDING_SOURCE})
      set_source_files_properties(${SKI_EMBED_NATIVE_BINDING_SOURCE}
        PROPERTIES GENERATED TRUE)
      add_library(embed_native_engine_test SHARED
        ${SKI_EMBED_NATIVE_BINDING_SOURCE})
      target_include_directories(embed_native_engine_test PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/engine)
      target_include_directories(embed_native_engine_test PRIVATE
        ${SKI_EMBED_ENGINE_INCLUDE_DIRS})
      target_sources(embed_native_engine_test PRIVATE
        $<TARGET_OBJECTS:ski_embed_engine_native_objects>
        $<TARGET_OBJECTS:ski_embed_native_exec_objects>)
      target_link_libraries(embed_native_engine_test PRIVATE
        ${SKI_EMBED_NATIVE_PROVIDER_OBJECT}
        ski_builtins
        ski_vm_support
        ski_bytecode
        ski_value_runtime
        ski_runtime
        ${SKI_LIBUV_TARGET}
        Boost::context)
      if(ZLIB_FOUND)
        target_link_libraries(embed_native_engine_test PRIVATE ZLIB::ZLIB)
      endif()
      if(WIN32 AND MINGW)
        target_link_options(embed_native_engine_test PRIVATE -static)
      endif()
      add_dependencies(embed_native_engine_test
        ski_embed_native_provider_fixture)
      add_executable(embed_native_host_test tests/test_embed_native_host.cpp)
      target_include_directories(embed_native_host_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/engine)
      target_link_libraries(embed_native_host_test PRIVATE
        embed_native_engine_test)
      if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embed_native_host_test PRIVATE -Wall -Wextra)
      endif()
      add_test(NAME embed_native_engine_test
        COMMAND embed_native_host_test)
      set_tests_properties(embed_native_engine_test PROPERTIES
        LABELS "core")
    endif()
  endif()

  add_executable(bytecode_ir_codec_test
    tests/test_bytecode_ir_codec.cpp
  )
  # The test exercises interpreter internals (proto/image codec), not the
  # public embedding API.
  target_link_libraries(bytecode_ir_codec_test PRIVATE ski_interpreter)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bytecode_ir_codec_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME bytecode_ir_codec_test COMMAND bytecode_ir_codec_test)
  set_tests_properties(bytecode_ir_codec_test PROPERTIES LABELS "core")

  add_executable(bytecode_compat_test
    tests/test_bytecode_compat.cpp
  )
  target_link_libraries(bytecode_compat_test PRIVATE ski_interpreter)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bytecode_compat_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME bytecode_compat_test
    COMMAND bytecode_compat_test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/bytecode)
  set_tests_properties(bytecode_compat_test PROPERTIES LABELS "core")

  add_executable(ipc_native_protocol_test
    tests/test_ipc_native_protocol.cpp
  )
  target_link_libraries(ipc_native_protocol_test PRIVATE ski_interpreter)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ipc_native_protocol_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME ipc_native_protocol_test COMMAND ipc_native_protocol_test)
  set_tests_properties(ipc_native_protocol_test PROPERTIES LABELS "core")

  # Regression: destroying unstarted/suspended generator fibers must survive
  # Boost.Context forced unwind under the normal Release -O3 build on Windows.
  add_test(NAME fiber_teardown_test
    COMMAND $<TARGET_FILE:${PROJECT_NAME}>
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/fiber_teardown.ski)
  set_tests_properties(fiber_teardown_test PROPERTIES
    LABELS "core"
    ENVIRONMENT "SKI_VM=1"
  )

  add_executable(scalar_contract_test
    tests/test_scalar_contract.cpp
  )
  target_link_libraries(scalar_contract_test PRIVATE ski_interpreter)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(scalar_contract_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME scalar_contract_test COMMAND scalar_contract_test)
  set_tests_properties(scalar_contract_test PROPERTIES LABELS "core")

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    if(SKI_ENABLE_FFI AND LIBFFI_FOUND)
      add_library(ski_ffi_shim SHARED tests/ffi_shim.cpp)
    endif()
    add_library(ski_native_module SHARED tests/native_module.cpp)
    target_include_directories(ski_native_module PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
      ${CMAKE_CURRENT_SOURCE_DIR}/src/platform
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(ski_native_module PRIVATE -Wall -Wextra)
    endif()
    add_library(ski_tensor_plugin SHARED tests/native/tensor_plugin.cpp)
    target_include_directories(ski_tensor_plugin PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime
      ${CMAKE_CURRENT_SOURCE_DIR}/backends/common/include
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(ski_tensor_plugin PRIVATE -Wall -Wextra)
    endif()
    set(SKI_TEST_COMMAND
      ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ski.py
      $<TARGET_FILE:${PROJECT_NAME}>
    )
    if(TARGET ski_ffi_shim)
      list(APPEND SKI_TEST_COMMAND $<TARGET_FILE:ski_ffi_shim>)
    endif()
    set(SKI_AST_TEST_ENV "SKI_VM=0")
    if(SKI_SANITIZE)
      list(APPEND SKI_AST_TEST_ENV "SKI_TEST_TIMEOUT=120")
      list(APPEND SKI_AST_TEST_ENV "ASAN_OPTIONS=detect_leaks=0")
      list(APPEND SKI_AST_TEST_ENV "SKI_FIBER_STACK_KB=8192")
      # Sanitizer frames are much larger; keep deep recursion under the
      # process stack limit while still exercising the error path.
      list(APPEND SKI_AST_TEST_ENV "SKI_MAX_CALL_DEPTH=128")
    endif()
    # The VM suite runs with strict fallback: any AST fallback is an error,
    # so a new unsupported construct fails CI instead of silently degrading.
    set(SKI_VM_TEST_ENV "SKI_VM=1;SKI_VM_STRICT=1")
    if(SKI_SANITIZE)
      # Sanitizer frames are much larger; keep deep recursion below the
      # process stack limit while still exercising the VM error path.
      list(APPEND SKI_VM_TEST_ENV "SKI_VM_MAX_DEPTH=128")
      list(APPEND SKI_VM_TEST_ENV "SKI_TEST_TIMEOUT=120")
      # Keep the regular sanitizer run focused on ASan/UBSan; leaks are
      # covered by the LSan shards below.
      list(APPEND SKI_VM_TEST_ENV "ASAN_OPTIONS=detect_leaks=0")
      list(APPEND SKI_VM_TEST_ENV "SKI_FIBER_STACK_KB=8192")
    endif()

    if(SKI_SANITIZE)
      # The Python suite is the dominant sanitizer cost.  Split it into
      # independent module groups so ctest -j can overlap ASan/UBSan/LSan
      # passes instead of running three ~5 minute serial jobs.
      set(SKI_SANITIZE_GROUPS
        "language_core,match_types,meta,modules,decorators"
        "task_methods,collections,diagnostics,task_errors"
        "stdlib_builtins,tensor,paths,route,runtime,assertions,macros"
        "typecheck,inference_accuracy"
        "lint,fmt,lsp,get")
      # net/io_scripts use probe-then-bind fixed ports; run them in a single
      # LSan shard to avoid cross-process port races while still covering them
      # under ASan + LeakSanitizer.
      set(SKI_LSAN_GROUPS
        "language_core,match_types,meta,modules,decorators"
        "task_methods,collections,diagnostics,task_errors"
        "stdlib_builtins,tensor,paths,route,runtime,assertions,macros"
        "typecheck,inference_accuracy,lint,fmt,lsp,get,net,io_scripts")
      set(SKI_SANITIZE_SHARD 0)
      foreach(group IN LISTS SKI_SANITIZE_GROUPS)
        math(EXPR SKI_SANITIZE_SHARD "${SKI_SANITIZE_SHARD}+1")
        add_test(NAME ski_tests_shard${SKI_SANITIZE_SHARD}
                 COMMAND ${SKI_TEST_COMMAND})
        set_tests_properties(ski_tests_shard${SKI_SANITIZE_SHARD} PROPERTIES
          ENVIRONMENT
            "${SKI_AST_TEST_ENV};SKI_TEST_ONLY_MODULES=${group}"
          LABELS "core;sanitize-shard"
          TIMEOUT 600
        )
        add_test(NAME ski_vm_tests_shard${SKI_SANITIZE_SHARD}
                 COMMAND ${SKI_TEST_COMMAND})
        set_tests_properties(ski_vm_tests_shard${SKI_SANITIZE_SHARD} PROPERTIES
          ENVIRONMENT
            "${SKI_VM_TEST_ENV};SKI_TEST_ONLY_MODULES=${group}"
          LABELS "core;sanitize-shard"
          TIMEOUT 600
        )
      endforeach()
    else()
      add_test(NAME ski_tests COMMAND ${SKI_TEST_COMMAND})
      add_test(NAME ski_vm_tests COMMAND ${SKI_TEST_COMMAND})
      set_tests_properties(ski_tests PROPERTIES
        ENVIRONMENT "${SKI_AST_TEST_ENV}"
        LABELS "core"
        RUN_SERIAL TRUE
        TIMEOUT 600
      )
      set_tests_properties(ski_vm_tests PROPERTIES
        ENVIRONMENT "${SKI_VM_TEST_ENV}"
        LABELS "core"
        RUN_SERIAL TRUE
        TIMEOUT 600
      )
    endif()
    set(SKI_SCALAR_STRESS_COMMAND
      ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/scalar_stress.py
      $<TARGET_FILE:${PROJECT_NAME}>
    )
    if(SKI_ENABLE_JIT)
      list(APPEND SKI_SCALAR_STRESS_COMMAND --require-jit)
    endif()
    if(NOT WIN32 AND SKI_CLANG_EXECUTABLE AND SKI_OPT_EXECUTABLE
       AND SKI_LLC_EXECUTABLE)
      list(APPEND SKI_SCALAR_STRESS_COMMAND --require-aot)
    endif()
    if(SKI_SANITIZE)
      add_test(
        NAME scalar_stress_sanitize_test
        COMMAND ${SKI_SCALAR_STRESS_COMMAND}
      )
      set_tests_properties(scalar_stress_sanitize_test PROPERTIES
        ENVIRONMENT
          "ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;SKI_FIBER_STACK_KB=8192"
        LABELS "core;sanitize;sanitize-shard"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      add_test(
        NAME scalar_stress_lsan_test
        COMMAND ${SKI_SCALAR_STRESS_COMMAND}
      )
      set_tests_properties(scalar_stress_lsan_test PROPERTIES
        ENVIRONMENT
          "ASAN_OPTIONS=detect_leaks=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;SKI_FIBER_STACK_KB=8192"
        LABELS "sanitize;lsan"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
    elseif(SKI_TSAN)
      add_test(
        NAME scalar_stress_tsan_test
        COMMAND ${SKI_SCALAR_STRESS_COMMAND}
      )
      set_tests_properties(scalar_stress_tsan_test PROPERTIES
        ENVIRONMENT
          "TSAN_OPTIONS=halt_on_error=1:ignore_noninstrumented_modules=1"
        LABELS "sanitize;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
    else()
      add_test(
        NAME scalar_stress_test
        COMMAND ${SKI_SCALAR_STRESS_COMMAND}
      )
      set_tests_properties(scalar_stress_test PROPERTIES
        LABELS "core"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
    endif()
    if(NOT SKI_SANITIZE)
      foreach(tool_module IN ITEMS lint fmt lsp get build)
        if(tool_module STREQUAL "fmt")
          set(tool_test_name format_tests)
        else()
          set(tool_test_name ${tool_module}_tests)
        endif()
        add_test(NAME ${tool_test_name} COMMAND ${SKI_TEST_COMMAND})
        set_tests_properties(${tool_test_name} PROPERTIES
          ENVIRONMENT "SKI_TEST_ONLY_MODULES=${tool_module}"
          LABELS "tools"
          RUN_SERIAL TRUE
          TIMEOUT 600
        )
      endforeach()
    endif()
    if(NOT SKI_SANITIZE AND NOT SKI_TSAN)
      add_test(
        NAME native_strict_scan_unit_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_native_strict_scan.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(native_strict_scan_unit_test PROPERTIES
        LABELS "core;native"
        TIMEOUT 300
      )
    endif()
    if(NOT SKI_SANITIZE AND NOT SKI_TSAN AND NOT WIN32
       AND SKI_CLANG_EXECUTABLE AND SKI_OPT_EXECUTABLE
       AND SKI_LLC_EXECUTABLE)
      set(SKI_NATIVE_STRICT_SCAN_COMMAND
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/native_strict_scan.py
        --bin $<TARGET_FILE:${PROJECT_NAME}>
        --out $<TARGET_FILE_DIR:${PROJECT_NAME}>/native_strict_scan.json
        --serial
      )
      if(TARGET ski_openblas_plugin)
        list(APPEND SKI_NATIVE_STRICT_SCAN_COMMAND --exclude tests/ski/openblas_plugin.ski)
      endif()
      if(NOT SKI_NATIVE_STRICT_SCAN_REQUIRE_ENV)
        list(APPEND SKI_NATIVE_STRICT_SCAN_COMMAND --allow-env-skip)
      endif()
      add_test(
        NAME native_strict_scan_test
        COMMAND ${SKI_NATIVE_STRICT_SCAN_COMMAND}
      )
      set(SKI_NATIVE_STRICT_SCAN_ENV
        "SKI_TEST_TENSOR_PLUGIN=$<TARGET_FILE:ski_tensor_plugin>"
      )
      if(TARGET ski_openblas_plugin)
        list(APPEND SKI_NATIVE_STRICT_SCAN_ENV
          "SKI_TEST_OPENBLAS_PLUGIN=$<TARGET_FILE:ski_openblas_plugin>"
        )
      endif()
      set_tests_properties(native_strict_scan_test PROPERTIES
        ENVIRONMENT "${SKI_NATIVE_STRICT_SCAN_ENV}"
        LABELS "core;native"
        RUN_SERIAL TRUE
        TIMEOUT 900
      )

      if(TARGET ski_openblas_plugin)
        set(SKI_NATIVE_STRICT_SCAN_OPENBLAS_COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/tools/native_strict_scan.py
          --bin $<TARGET_FILE:${PROJECT_NAME}>
          --out $<TARGET_FILE_DIR:${PROJECT_NAME}>/native_strict_scan_openblas.json
          --serial
          --timeout 300
          ${CMAKE_CURRENT_SOURCE_DIR}/tests/ski/openblas_plugin.ski
        )
        if(NOT SKI_NATIVE_STRICT_SCAN_REQUIRE_ENV)
          list(APPEND SKI_NATIVE_STRICT_SCAN_OPENBLAS_COMMAND --allow-env-skip)
        endif()
        add_test(
          NAME native_strict_scan_openblas_plugin_test
          COMMAND ${SKI_NATIVE_STRICT_SCAN_OPENBLAS_COMMAND}
        )
        set_tests_properties(native_strict_scan_openblas_plugin_test PROPERTIES
          ENVIRONMENT "${SKI_NATIVE_STRICT_SCAN_ENV}"
          LABELS "core;native"
          RUN_SERIAL TRUE
          TIMEOUT 1200
        )
      endif()
    endif()
    if(NOT SKI_SANITIZE)
      add_test(
        NAME vm_differential_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/vm_differential.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(vm_differential_test PROPERTIES
        LABELS "core;differential"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      set(SKI_BACKEND_SWITCHES_COMMAND
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_backend_switches.py
        $<TARGET_FILE:${PROJECT_NAME}>
      )
      if(NOT WIN32 AND SKI_CLANG_EXECUTABLE AND SKI_OPT_EXECUTABLE
         AND SKI_LLC_EXECUTABLE)
        list(APPEND SKI_BACKEND_SWITCHES_COMMAND --require-aot)
      endif()
      add_test(
        NAME backend_switches_test
        COMMAND ${SKI_BACKEND_SWITCHES_COMMAND}
      )
      set_tests_properties(backend_switches_test PROPERTIES
        LABELS "core;differential"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      add_test(
        NAME value_stats_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/value_stats.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(value_stats_test PROPERTIES
        LABELS "core"
        RUN_SERIAL TRUE
        TIMEOUT 60
      )
      add_test(
        NAME opt_stats_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/opt_stats.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(opt_stats_test PROPERTIES
        LABELS "core"
        RUN_SERIAL TRUE
        TIMEOUT 60
      )
      add_test(
        NAME perf_baseline_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_baselines.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(perf_baseline_test PROPERTIES
        LABELS "core"
        RUN_SERIAL TRUE
        TIMEOUT 180
      )
      add_test(
        NAME frontend_diagnostics_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_frontend_diagnostics.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(frontend_diagnostics_test PROPERTIES
        LABELS "core;frontend"
        RUN_SERIAL TRUE
        TIMEOUT 600
      )
      add_test(
        NAME frontend_stage1_closure_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_stage1_frontend.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(frontend_stage1_closure_test PROPERTIES
        LABELS "core;frontend"
        RUN_SERIAL TRUE
        TIMEOUT 1200
      )
      add_test(
        NAME frontend_stage1_selfhost_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_stage1_selfhost.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(frontend_stage1_selfhost_test PROPERTIES
        LABELS "core;frontend"
        RUN_SERIAL TRUE
        TIMEOUT 600
      )
      add_test(
        NAME frontend_seed_cli_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_seed_frontend_cli.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(frontend_seed_cli_test PROPERTIES
        LABELS "core;frontend"
        RUN_SERIAL TRUE
        TIMEOUT 600
      )
      if(SKI_ENABLE_JIT)
        add_test(
          NAME jit_smoke_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/jit_smoke.py
                  --bin $<TARGET_FILE:${PROJECT_NAME}>
        )
        set_tests_properties(jit_smoke_test PROPERTIES
          LABELS "core;jit"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
        add_test(
          NAME jit_differential_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/jit_differential.py
                  $<TARGET_FILE:${PROJECT_NAME}>
        )
        set_tests_properties(jit_differential_test PROPERTIES
          LABELS "core;jit"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
      endif()
      if(NOT WIN32 AND SKI_CLANG_EXECUTABLE AND SKI_OPT_EXECUTABLE
         AND SKI_LLC_EXECUTABLE)
        add_test(
          NAME native_ipc_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/native_ipc.py
                  $<TARGET_FILE:${PROJECT_NAME}>
                  --native-runtime $<TARGET_FILE:ski_native_runtime>
        )
        set_tests_properties(native_ipc_test PROPERTIES
          LABELS "core;native"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
      endif()
      add_test(
        NAME gc_stress_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/gc_stress.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(gc_stress_test PROPERTIES
        LABELS "core"
        TIMEOUT 300
      )
      add_test(
        NAME thread_stress_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/thread_stress.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(thread_stress_test PROPERTIES
        LABELS "core"
        TIMEOUT 300
      )
      add_test(
        NAME worker_vm_stress_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/worker_vm_stress.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(worker_vm_stress_test PROPERTIES
        LABELS "core"
        TIMEOUT 300
      )
      add_test(
        NAME process_memory_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/process_memory.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(process_memory_test PROPERTIES
        LABELS "core"
        TIMEOUT 120
      )
      add_test(
        NAME sys_args_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/sys_args.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(sys_args_test PROPERTIES
        LABELS "core"
        TIMEOUT 120
      )
      add_test(
        NAME fs_helpers_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/fs_helpers.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(fs_helpers_test PROPERTIES
        LABELS "core"
        TIMEOUT 120
      )
      add_test(
        NAME watch_mode_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/watch_mode.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(watch_mode_test PROPERTIES
        LABELS "core"
        TIMEOUT 120
      )
      if(TARGET ski_ffi_shim)
        add_test(
          NAME env_ffi_stress_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/env_ffi_stress.py
                  $<TARGET_FILE:${PROJECT_NAME}>
                  $<TARGET_FILE:ski_ffi_shim>
        )
        set_tests_properties(env_ffi_stress_test PROPERTIES
          LABELS "core"
          TIMEOUT 300
        )
      endif()
      if(SKI_MYSQL_PLUGIN_FOUND)
        add_test(
          NAME mysql_plugin_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/mysql_plugin.py
                  $<TARGET_FILE:${PROJECT_NAME}>
                  $<TARGET_FILE:ski_mysql_module>
        )
        set_tests_properties(mysql_plugin_test PROPERTIES
          LABELS "plugin"
          TIMEOUT 120
          ENVIRONMENT "SKI_TEST_MYSQL_INCLUDE_DIR=${MYSQL_INCLUDE_DIR}"
        )
      endif()
      add_test(
        NAME http_stress_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/http_stress.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(http_stress_test PROPERTIES
        LABELS "core"
        TIMEOUT 300
      )
      add_test(
        NAME http_drain_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/http_drain.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(http_drain_test PROPERTIES
        LABELS "core"
        TIMEOUT 120
      )
      add_test(
        NAME memory_soak_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/soak_memory.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
                --mode both
                --rounds 80
                --http-rounds 40
                --http-requests 5
                --max-growth-mb 32
                --check
      )
      set_tests_properties(memory_soak_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      if(SKI_ENABLE_NIGHTLY)
        add_test(
          NAME nightly_soak_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tools/soak_memory.py
                  --bin $<TARGET_FILE:${PROJECT_NAME}>
                  --mode both
                  --rounds 600
                  --http-rounds 300
                  --http-requests 5
                  --max-growth-mb 64
                  --check
        )
        set_tests_properties(nightly_soak_test PROPERTIES
          LABELS "nightly;bench"
          RUN_SERIAL TRUE
          TIMEOUT 3600
        )
        if(TARGET ski_ffi_shim)
          add_test(
            NAME nightly_env_ffi_test
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/env_ffi_stress.py
                    $<TARGET_FILE:${PROJECT_NAME}>
                    $<TARGET_FILE:ski_ffi_shim>
          )
          set_tests_properties(nightly_env_ffi_test PROPERTIES
            ENVIRONMENT "SKI_STRESS_ROUNDS=200;SKI_STRESS_WORKERS=8"
            LABELS "nightly"
            RUN_SERIAL TRUE
            TIMEOUT 3600
          )
        endif()
      endif()
      add_test(
        NAME repl_flush_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_flush.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(repl_flush_test PROPERTIES
        LABELS "core"
        TIMEOUT 60
      )
      add_test(
        NAME repl_prompt_placement_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_prompt_placement.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(repl_prompt_placement_test PROPERTIES
        LABELS "core"
        TIMEOUT 60
      )
      add_test(
        NAME repl_popup_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_popup_test.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(repl_popup_test PROPERTIES
        LABELS "core"
        TIMEOUT 60
        # POSIX drives the REPL through a pty and Windows through ConPTY.
        # Platforms with neither skip explicitly; repl_ui_test still covers
        # the popup logic everywhere.
        SKIP_RETURN_CODE 77
      )
      add_test(
        NAME repl_block_end_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_block_end.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(repl_block_end_test PROPERTIES
        LABELS "core"
        TIMEOUT 60
      )
      add_test(
        NAME vm_bench_test
        COMMAND $<TARGET_FILE:${PROJECT_NAME}>
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_vm.ski
                --bin $<TARGET_FILE:${PROJECT_NAME}>
                --check
      )
      set_tests_properties(vm_bench_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      if(SKI_ENABLE_JIT AND NOT WIN32 AND NOT SKI_SANITIZE
         AND SKI_CLANG_EXECUTABLE AND SKI_OPT_EXECUTABLE
         AND SKI_LLC_EXECUTABLE)
        add_test(
          NAME backend_bench_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_backends.py
                  --bin $<TARGET_FILE:${PROJECT_NAME}>
                  --backends vm,jit,aot
                  --benchmarks scalar_loop_bench compiler_state_bench
                              lexer_byte_bench scalar_call_bench
                  --repeats 1
                  --rss
                  --check
        )
        set_tests_properties(backend_bench_test PROPERTIES
          LABELS "bench"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
        add_test(
          NAME compiler_bench_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_backends.py
                  --bin $<TARGET_FILE:${PROJECT_NAME}>
                  --backends vm,jit,aot
                  --suite compiler
                  --repeats 1
                  --rss
                  --check
        )
        set_tests_properties(compiler_bench_test PROPERTIES
          LABELS "bench"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
        add_test(
          NAME micro_bench_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_backends.py
                  --bin $<TARGET_FILE:${PROJECT_NAME}>
                  --backends vm,jit,aot
                  --suite micro
                  --repeats 1
                  --check
        )
        set_tests_properties(micro_bench_test PROPERTIES
          LABELS "bench"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
        add_test(
          NAME native_ipc_bench_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_native_ipc.py
                  --bin $<TARGET_FILE:${PROJECT_NAME}>
                  --samples 1
                  --iterations 5
                  --check
        )
        set_tests_properties(native_ipc_bench_test PROPERTIES
          LABELS "bench"
          RUN_SERIAL TRUE
          TIMEOUT 120
        )
      endif()
      add_test(
        NAME nn_bench_test
        COMMAND $<TARGET_FILE:${PROJECT_NAME}>
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_nn.ski
                --iterations 20
                --check
      )
      set_tests_properties(nn_bench_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 120
      )
      add_test(
        NAME ml_bench_test
        COMMAND $<TARGET_FILE:${PROJECT_NAME}>
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_ml.ski
                --iterations 5
                --check
      )
      set_tests_properties(ml_bench_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      add_test(
        NAME http_dispatch_bench_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_http.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
                --mode threads
                --strategy dispatch
                --requests 400
                --concurrency 8
                --workers 4
                --check-rate 1000
                --baseline
                ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/bench_http_baseline.json
                --max-regression 0.5
      )
      set_tests_properties(http_dispatch_bench_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 120
      )
      add_test(
        NAME server_protocol_bench_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_server_protocol.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
                --mode fiber
                --requests 200
                --concurrency 4
                --check-rate 200
                --baseline
                ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/bench_server_protocol_baseline.json
                --max-regression 0.8
      )
      set_tests_properties(server_protocol_bench_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 120
      )
      add_test(
        NAME thread_bench_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_threads.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
                --check
                --max-regression 0.8
      )
      set_tests_properties(thread_bench_test PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
    endif()
    if(SKI_SANITIZE)
      # LeakSanitizer run.  Known non-VM leaks are excluded:
      # - deep recursive struct print relies on freeval's depth guard;
      # - the optional FFI module has its own memory-block lifecycle.
      set(SKI_VM_LSAN_ENV
        "SKI_VM=1"
        "SKI_VM_MAX_DEPTH=128"
        "SKI_TEST_TIMEOUT=120"
        "SKI_TEST_SKIP=deep recursive struct print"
        "SKI_TEST_SKIP_SOURCE=std.ffi"
        "SKI_TEST_SKIP_MODULES=ffi_real"
        "ASAN_OPTIONS=detect_leaks=1"
        "SKI_FIBER_STACK_KB=8192"
        "SKI_MAX_CALL_DEPTH=128"
      )
      set(SKI_LSAN_SHARD 0)
      foreach(group IN LISTS SKI_LSAN_GROUPS)
        math(EXPR SKI_LSAN_SHARD "${SKI_LSAN_SHARD}+1")
        add_test(NAME ski_vm_lsan_tests_shard${SKI_LSAN_SHARD}
                 COMMAND ${SKI_TEST_COMMAND})
        set_tests_properties(
          ski_vm_lsan_tests_shard${SKI_LSAN_SHARD} PROPERTIES
          ENVIRONMENT
            "${SKI_VM_LSAN_ENV};SKI_TEST_ONLY_MODULES=${group}"
          LABELS "sanitize;lsan"
          TIMEOUT 1800
        )
      endforeach()
      add_test(
        NAME thread_leak_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/thread_leak.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(thread_leak_test PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1"
        LABELS "sanitize;lsan"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
    endif()
    if(SKI_TSAN)
      add_test(
        NAME thread_tsan_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/thread_stress.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(thread_tsan_test PROPERTIES
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:ignore_noninstrumented_modules=1"
        LABELS "sanitize;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      add_test(NAME key_semantics_tsan_test COMMAND ${SKI_TEST_COMMAND})
      set_tests_properties(key_semantics_tsan_test PROPERTIES
        ENVIRONMENT
          "SKI_TEST_ONLY_MODULES=key_semantics;TSAN_OPTIONS=halt_on_error=1:ignore_noninstrumented_modules=1"
        LABELS "sanitize;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      add_test(
        NAME worker_vm_tsan_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/worker_vm_stress.py
                $<TARGET_FILE:${PROJECT_NAME}>
      )
      set_tests_properties(worker_vm_tsan_test PROPERTIES
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:ignore_noninstrumented_modules=1"
        LABELS "sanitize;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 300
      )
      if(TARGET ski_ffi_shim)
        add_test(
          NAME env_ffi_tsan_test
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/env_ffi_stress.py
                  $<TARGET_FILE:${PROJECT_NAME}>
                  $<TARGET_FILE:ski_ffi_shim>
        )
        set_tests_properties(env_ffi_tsan_test PROPERTIES
          ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:ignore_noninstrumented_modules=1;SKI_STRESS_ROUNDS=4"
          LABELS "sanitize;tsan"
          RUN_SERIAL TRUE
          TIMEOUT 300
        )
      endif()
      add_test(NAME net_tsan_test COMMAND ${SKI_TEST_COMMAND})
      set_tests_properties(net_tsan_test PROPERTIES
        ENVIRONMENT
          "SKI_TEST_ONLY_MODULES=net;SKI_TEST_TIMEOUT=180;TSAN_OPTIONS=halt_on_error=1:ignore_noninstrumented_modules=1"
        LABELS "sanitize;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 600
      )
    endif()
    add_test(
      NAME encoding_tables_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_encoding_tables.py
              --check
    )
    set_tests_properties(encoding_tables_test PROPERTIES LABELS "data")
    add_test(
      NAME docs_sync_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_docs_sync.py
    )
    set_tests_properties(docs_sync_test PROPERTIES LABELS "core;docs")
    add_test(
      NAME boundary_check_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_boundaries.py
              --source-dir ${CMAKE_CURRENT_SOURCE_DIR}
              --build-dir ${CMAKE_CURRENT_BINARY_DIR}
    )
    set_tests_properties(boundary_check_test PROPERTIES LABELS "core;docs")
    add_test(
      NAME stdlib_layering_policy_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_boundaries.py
              --self-test
    )
    set_tests_properties(stdlib_layering_policy_test PROPERTIES
      LABELS "core;docs"
    )
    add_test(
      NAME stdlib_docs_layering_policy_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_docs_sync.py
              --self-test
    )
    set_tests_properties(stdlib_docs_layering_policy_test PROPERTIES
      LABELS "core;docs"
    )
    add_test(
      NAME stdlib_api_contracts_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_api_contracts.py
    )
    set_tests_properties(stdlib_api_contracts_test PROPERTIES
      LABELS "core;docs"
    )
    add_test(
      NAME container_bench_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_containers.py
              --bin $<TARGET_FILE:${PROJECT_NAME}>
              --check
    )
    set_tests_properties(container_bench_test PROPERTIES
      LABELS "bench"
      TIMEOUT 180
      RUN_SERIAL TRUE
    )
    add_test(
      NAME inout_bench_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_inout.py
              --bin $<TARGET_FILE:${PROJECT_NAME}>
              --check
    )
    set_tests_properties(inout_bench_test PROPERTIES
      LABELS "bench"
      TIMEOUT 300
      RUN_SERIAL TRUE
    )
    if(SKI_ENABLE_JIT)
      add_test(
        NAME inout_compiled_bench_test
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_inout.py
                --bin $<TARGET_FILE:${PROJECT_NAME}>
                --jit
                --check
      )
      set_tests_properties(inout_compiled_bench_test PROPERTIES
        LABELS "bench"
        TIMEOUT 300
        RUN_SERIAL TRUE
      )
    endif()
  else()
    message(WARNING "Python3 not found; ski_tests will not be registered")
  endif()
  if(TARGET ski_embed_bytecode_runtime AND TARGET ${PROJECT_NAME} AND
     Python3_Interpreter_FOUND)
    add_test(NAME embed_append_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_embed_append.py
              $<TARGET_FILE:${PROJECT_NAME}>)
    set_tests_properties(embed_append_test PROPERTIES
      LABELS "core"
      TIMEOUT 120
    )
  endif()
  if(TARGET ski_embed_runtime_payload AND TARGET ${PROJECT_NAME} AND
     Python3_Interpreter_FOUND)
    add_test(NAME embed_pack_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_embed_pack.py
              $<TARGET_FILE:${PROJECT_NAME}>
              ${CMAKE_C_COMPILER})
    set_tests_properties(embed_pack_test PROPERTIES
      LABELS "core"
      TIMEOUT 300
    )
    add_test(NAME embed_sdk_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_embed_sdk.py
              $<TARGET_FILE:${PROJECT_NAME}>
              ${CMAKE_C_COMPILER}
              ${CMAKE_COMMAND})
    set_tests_properties(embed_sdk_test PROPERTIES
      LABELS "core"
      TIMEOUT 300
    )
    add_test(NAME standalone_perf_test
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench_embed.py
              --bin $<TARGET_FILE:${PROJECT_NAME}>
              --cc ${CMAKE_C_COMPILER}
              --repeats 1)
    set_tests_properties(standalone_perf_test PROPERTIES
      LABELS "bench"
      TIMEOUT 300
      RUN_SERIAL TRUE
    )
  endif()
endif()

# Layer labels make it possible to run a subset of tests by std layer:
#   ctest -L layer-data
#   ctest -L layer-service
if(BUILD_TESTING)
  foreach(_test runtime_link_test gc_roots_test vm_link_test ski_vm_tests
                vm_differential_test jit_smoke_test jit_differential_test
                vm_bench_test)
    if(TEST ${_test})
      set_property(TEST ${_test} APPEND PROPERTY LABELS "layer-runtime")
    endif()
  endforeach()
  foreach(_test lexer_test tensor_kernel_test encoding_tables_test
                container_bench_test inout_bench_test
                inout_compiled_bench_test docs_sync_test boundary_check_test)
    if(TEST ${_test})
      set_property(TEST ${_test} APPEND PROPERTY LABELS "layer-data")
    endif()
  endforeach()
  foreach(_test http1_parser_test http_stress_test http_drain_test
                fs_helpers_test sys_args_test env_ffi_stress_test
                watch_mode_test thread_stress_test thread_bench_test
                process_memory_test http_dispatch_bench_test
                server_protocol_bench_test)
    if(TEST ${_test})
      set_property(TEST ${_test} APPEND PROPERTY LABELS "layer-service")
    endif()
  endforeach()
  foreach(_test nn_bench_test ml_bench_test)
    if(TEST ${_test})
      set_property(TEST ${_test} APPEND PROPERTY LABELS "layer-compute")
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# Installation and packaging
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
if(POLICY CMP0087)
  cmake_policy(SET CMP0087 NEW)
endif()

if(SKI_BUILD_SHARED_ENGINE)
  set_target_properties(ski_engine PROPERTIES VERSION ${SKI_VERSION})
  if(APPLE)
    set_target_properties(ski_engine PROPERTIES
      BUILD_RPATH "@loader_path/ski"
      INSTALL_RPATH "@loader_path/ski")
  elseif(UNIX)
    set_target_properties(ski_engine PROPERTIES
      BUILD_RPATH "$ORIGIN/ski"
      INSTALL_RPATH "$ORIGIN/ski")
    # Bundled dependencies live in lib/ski and may depend on each other (for
    # example libbrotlidec -> libbrotlicommon).  Legacy DT_RPATH is inherited
    # by those transitive dependencies, unlike DT_RUNPATH.
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.13)
      target_link_options(ski_engine PRIVATE "-Wl,--disable-new-dtags")
    else()
      set_property(TARGET ski_engine APPEND_STRING PROPERTY
        LINK_FLAGS " -Wl,--disable-new-dtags")
    endif()
  endif()
endif()

target_compile_definitions(${PROJECT_NAME} PRIVATE
  SKI_BUILD_VERSION="${SKI_VERSION}"
  SKI_BUILD_JIT=$<BOOL:${SKI_ENABLE_JIT}>
  SKI_BUILD_CXX="${CMAKE_CXX_COMPILER}"
  SKI_BUILD_TOOLCHAIN="${SKI_EMBED_TOOLCHAIN}")

set(SKI_RUNTIME_LIBDIR "${CMAKE_INSTALL_LIBDIR}/ski")
if(APPLE)
  set_target_properties(${PROJECT_NAME} PROPERTIES
    BUILD_RPATH "@executable_path;@executable_path/../${SKI_RUNTIME_LIBDIR}"
    INSTALL_RPATH "@executable_path;@executable_path/../${SKI_RUNTIME_LIBDIR}")
elseif(UNIX)
  set_target_properties(${PROJECT_NAME} PROPERTIES
    BUILD_RPATH "$ORIGIN;$ORIGIN/../${SKI_RUNTIME_LIBDIR}"
    INSTALL_RPATH "$ORIGIN;$ORIGIN/../${SKI_RUNTIME_LIBDIR}")
  # Use the legacy transitive DT_RPATH so dependencies of bundled libraries
  # (for example libbrotlidec -> libbrotlicommon) also resolve inside lib/ski.
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.13)
    target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--disable-new-dtags")
  else()
    set_property(TARGET ${PROJECT_NAME} APPEND_STRING PROPERTY
      LINK_FLAGS " -Wl,--disable-new-dtags")
  endif()
endif()

install(TARGETS ${PROJECT_NAME}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(TARGET ski_embed_bytecode_runtime)
  if(APPLE)
    set_target_properties(ski_embed_bytecode_runtime PROPERTIES
      INSTALL_RPATH "@loader_path/ski")
  elseif(UNIX)
    set_target_properties(ski_embed_bytecode_runtime PROPERTIES
      INSTALL_RPATH "$ORIGIN/ski")
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.13)
      target_link_options(ski_embed_bytecode_runtime PRIVATE
        "-Wl,--disable-new-dtags")
    else()
      set_property(TARGET ski_embed_bytecode_runtime APPEND_STRING PROPERTY
        LINK_FLAGS " -Wl,--disable-new-dtags")
    endif()
  endif()
  install(TARGETS ski_embed_bytecode_runtime
          RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
          LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
          ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

if(SKI_BUILD_SHARED_ENGINE)
  # Single shared library plus the one public header.
  install(TARGETS ski_engine
          RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
          LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
          ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
  install(FILES src/engine/ski_engine.h
          DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/ski)
endif()

if(TARGET ski_embed_runtime_payload)
  # Private CLI payload for `ski embed pack`; never exposed as host SDK files.
  install(DIRECTORY "${SKI_EMBED_RUNTIME_ROOT}/"
          DESTINATION "${CMAKE_INSTALL_LIBDIR}/ski/private/embed")
endif()

if(UNIX)
  if(APPLE)
    set(SKI_BUNDLE_DEPS_SCRIPT
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/bundle_macos_deps.sh")
    set(SKI_BUNDLE_DEPS_RPATH
        "@executable_path/../${SKI_RUNTIME_LIBDIR}")
  else()
    set(SKI_BUNDLE_DEPS_SCRIPT
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/bundle_linux_deps.sh")
    set(SKI_BUNDLE_DEPS_RPATH "$ORIGIN/../${SKI_RUNTIME_LIBDIR}")
  endif()
  install(CODE "
    foreach(_ski_binary_name \"${PROJECT_NAME}\" ski_bytecode_runtime ski_native_runtime)
      execute_process(
        COMMAND bash \"${SKI_BUNDLE_DEPS_SCRIPT}\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/\${_ski_binary_name}\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${SKI_RUNTIME_LIBDIR}\"
                \"${SKI_BUNDLE_DEPS_RPATH}\"
        RESULT_VARIABLE _ski_bundle_result)
      if(NOT _ski_bundle_result EQUAL 0)
        message(FATAL_ERROR
          \"bundling runtime dependencies failed for \${_ski_binary_name}: \${_ski_bundle_result}\")
      endif()
    endforeach()
  ")
  if(SKI_BUILD_SHARED_ENGINE)
    if(APPLE)
      set(SKI_ENGINE_BUNDLE_RPATH "@loader_path/ski")
    else()
      set(SKI_ENGINE_BUNDLE_RPATH "$ORIGIN/ski")
    endif()
    install(CODE "
      execute_process(
        COMMAND bash \"${SKI_BUNDLE_DEPS_SCRIPT}\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/$<TARGET_FILE_NAME:ski_engine>\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${SKI_RUNTIME_LIBDIR}\"
                \"${SKI_ENGINE_BUNDLE_RPATH}\"
        RESULT_VARIABLE _ski_engine_bundle_result)
      if(NOT _ski_engine_bundle_result EQUAL 0)
        message(FATAL_ERROR
          \"bundling runtime dependencies failed for ski_engine: \${_ski_engine_bundle_result}\")
      endif()
    ")
  endif()
  if(TARGET ski_embed_bytecode_runtime)
    if(APPLE)
      set(SKI_EMBED_BC_BUNDLE_RPATH "@loader_path/ski")
    else()
      set(SKI_EMBED_BC_BUNDLE_RPATH "$ORIGIN/ski")
    endif()
    install(CODE "
      execute_process(
        COMMAND bash \"${SKI_BUNDLE_DEPS_SCRIPT}\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/$<TARGET_FILE_NAME:ski_embed_bytecode_runtime>\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${SKI_RUNTIME_LIBDIR}\"
                \"${SKI_EMBED_BC_BUNDLE_RPATH}\"
        RESULT_VARIABLE _ski_embed_bc_bundle_result)
      if(NOT _ski_embed_bc_bundle_result EQUAL 0)
        message(FATAL_ERROR
          \"bundling runtime dependencies failed for ski_embed_bytecode_runtime: \${_ski_embed_bc_bundle_result}\")
      endif()
    ")
  endif()
endif()

if(WIN32 AND SKI_COPY_RUNTIME_DLLS AND
   CMAKE_VERSION VERSION_GREATER_EQUAL 3.14)
  # Let install(CODE) evaluate $<TARGET_FILE:...>.
  if(POLICY CMP0087)
    cmake_policy(SET CMP0087 NEW)
  endif()
  # The post-build step resolves the non-system runtime DLLs next to the
  # executable; install the same set so the packaged tree runs standalone.
  set(_ski_runtime_install_targets ${PROJECT_NAME} ski_bytecode_runtime
                                   ski_native_runtime)
  if(SKI_BUILD_SHARED_ENGINE)
    list(APPEND _ski_runtime_install_targets ski_engine)
  endif()
  if(TARGET ski_embed_bytecode_runtime)
    list(APPEND _ski_runtime_install_targets ski_embed_bytecode_runtime)
  endif()
  foreach(_ski_runtime_target IN LISTS _ski_runtime_install_targets)
    install(CODE "
      execute_process(
        COMMAND \"${CMAKE_COMMAND}\"
                -DBINARY=$<TARGET_FILE:${_ski_runtime_target}>
                -DDESTINATION=\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}
                -DEXTRA_DIRS=${SKI_COMPILER_DIR}
                -P \"${CMAKE_CURRENT_SOURCE_DIR}/tools/copy_windows_dlls.cmake\"
        RESULT_VARIABLE _ski_dll_result)
      if(NOT _ski_dll_result EQUAL 0)
        message(WARNING \"copy_windows_dlls failed for ${_ski_runtime_target}: \${_ski_dll_result}\")
      endif()
    ")
  endforeach()
endif()

install(FILES LICENSE README.md THIRD_PARTY_NOTICES.md
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/${PROJECT_NAME})

# --- CPack -----------------------------------------------------------------
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(SKI_PACKAGE_ARCH "arm64")
else()
  set(SKI_PACKAGE_ARCH "x86_64")
endif()
if(WIN32)
  set(SKI_PACKAGE_OS "windows")
elseif(APPLE)
  set(SKI_PACKAGE_OS "macos")
else()
  set(SKI_PACKAGE_OS "linux")
endif()

set(CPACK_PACKAGE_NAME "ski")
set(CPACK_PACKAGE_VENDOR "Ski")
set(CPACK_PACKAGE_CONTACT
    "https://github.com/ski-lang/ski")
set(CPACK_PACKAGE_HOMEPAGE_URL
    "https://github.com/ski-lang/ski")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Ski language interpreter, bytecode VM and JIT")
set(CPACK_PACKAGE_VERSION "${SKI_VERSION}")
set(CPACK_PACKAGE_FILE_NAME
    "ski-${SKI_VERSION}-${SKI_PACKAGE_OS}-${SKI_PACKAGE_ARCH}")
set(CPACK_PACKAGE_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "Ski")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
if(APPLE)
  # Dependency rewriting signs Mach-O files; stripping after that would
  # invalidate the signatures.
  set(CPACK_STRIP_FILES OFF)
else()
  set(CPACK_STRIP_FILES ON)
endif()

if(WIN32)
  set(CPACK_GENERATOR "NSIS;ZIP")
  set(CPACK_NSIS_DISPLAY_NAME "Ski")
  set(CPACK_NSIS_PACKAGE_NAME "Ski")
  set(CPACK_NSIS_ENABLE_UNINSTALL_BEFORE_INSTALL ON)
  set(CPACK_NSIS_MODIFY_PATH ON)
  set(CPACK_NSIS_URL_INFO_ABOUT
      "https://github.com/ski-lang/ski")
  set(CPACK_NSIS_MUI_ICON "${CMAKE_CURRENT_SOURCE_DIR}/src/app/ski.ico")
  set(CPACK_NSIS_MUI_UNIICON "${CMAKE_CURRENT_SOURCE_DIR}/src/app/ski.ico")
  # Per-user installation under %LOCALAPPDATA%\ski-lang\Ski.
  set(CPACK_NSIS_INSTALL_ROOT "$LOCALAPPDATA\\\\ski-lang")
  list(APPEND CPACK_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
elseif(APPLE)
  # User-local installation is driven by tools/install.sh from the TGZ.
  # A signed/notarized PKG installer can be added later.
  set(CPACK_GENERATOR "TGZ")
else()
  set(CPACK_GENERATOR "DEB;RPM;TGZ")
  set(CPACK_DEBIAN_PACKAGE_SECTION "devel")
  set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
  # Let dpkg-shlibdeps derive shared-library dependencies at package time.
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
  set(CPACK_RPM_PACKAGE_LICENSE "MIT")
  set(CPACK_RPM_PACKAGE_GROUP "Development/Tools")
  set(CPACK_RPM_FILE_NAME "RPM-DEFAULT")
endif()

include(CPack)

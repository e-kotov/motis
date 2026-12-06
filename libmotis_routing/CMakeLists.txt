cmake_minimum_required(VERSION 3.22)
cmake_policy(SET CMP0077 NEW)
cmake_policy(SET CMP0091 NEW)

project(motis_routing_lib LANGUAGES C CXX ASM)

set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

# All transitive deps compile statically into libmotis_routing
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static deps" FORCE)

# Hard requirement for embedded shared library in R/Python processes
set(NO_BUILDCACHE ON CACHE BOOL "Disable buildcache download" FORCE)
set(MOTIS_MIMALLOC OFF CACHE BOOL "Disable mimalloc" FORCE)
set(OSR_MIMALLOC OFF CACHE BOOL "Disable osr mimalloc" FORCE)
set(NIGIRI_MIMALLOC OFF CACHE BOOL "Disable nigiri mimalloc" FORCE)
set(CISTA_USE_MIMALLOC OFF CACHE BOOL "Disable cista mimalloc" FORCE)

if (MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "Uniform /MD CRT" FORCE)
  set(protobuf_MSVC_STATIC_RUNTIME OFF CACHE BOOL "Match /MD CRT" FORCE)
  add_definitions(-D_CRT_SECURE_NO_WARNINGS=1 -DNOMINMAX)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /wd4996")
endif()

# Keep third-party test/tool/resource targets off
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
set(ENABLE_DATE_TESTING OFF CACHE BOOL "" FORCE)
if (APPLE)
  set(USE_RES_TZ_DB OFF CACHE BOOL "" FORCE)
  set(USE_SYSTEM_TZ_DB ON CACHE BOOL "" FORCE)
  if (NOT TARGET ianatzdb-res)
    add_library(ianatzdb-res INTERFACE)
  endif()
else()
  set(USE_RES_TZ_DB ON CACHE BOOL "" FORCE)
  set(USE_SYSTEM_TZ_DB OFF CACHE BOOL "" FORCE)
endif()
set(BUILD_TZ_LIB ON CACHE BOOL "" FORCE)
set(ZLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(ZLIB_COMPAT ON CACHE BOOL "" FORCE)
set(WITH_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_APPS OFF CACHE BOOL "" FORCE)
set(BUILD_PROJSYNC OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL OFF CACHE BOOL "" FORCE)
set(ENABLE_TIFF OFF CACHE BOOL "" FORCE)
set(EMBED_RESOURCE_FILES OFF CACHE BOOL "" FORCE)
set(ENABLE_IPO OFF CACHE BOOL "" FORCE)
set(WITH_OTLP_GRPC OFF CACHE BOOL "" FORCE)
set(WITH_OTLP_HTTP OFF CACHE BOOL "" FORCE)
set(WITH_BENCHMARK OFF CACHE BOOL "" FORCE)
set(WITH_FUNC_TESTS OFF CACHE BOOL "" FORCE)

# Fetch dependencies via upstream pkg if deps/ is not pre-populated
option(MOTIS_ROUTING_SKIP_PKG "Skip running pkg (use pre-populated deps/)" OFF)
if (NOT MOTIS_ROUTING_SKIP_PKG)
  find_program(pkg-bin pkg HINTS /opt/pkg)
  if (NOT pkg-bin)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "aarch64")
      set(pkg-url "pkg-linux-arm64")
      set(pkg-bin "${CMAKE_BINARY_DIR}/dl/pkg")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
      set(pkg-url "pkg")
      set(pkg-bin "${CMAKE_BINARY_DIR}/dl/pkg")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Windows")
      set(pkg-url "pkg.exe")
      set(pkg-bin "${CMAKE_BINARY_DIR}/dl/pkg.exe")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
      set(pkg-url "pkgosx")
      set(pkg-bin "${CMAKE_BINARY_DIR}/dl/pkg")
    else()
      set(pkg-bin "pkg")
    endif()
    if (pkg-url AND NOT EXISTS "${pkg-bin}")
      message(STATUS "Downloading pkg binary: ${pkg-url}")
      file(DOWNLOAD
        "https://github.com/motis-project/pkg/releases/latest/download/${pkg-url}"
        "${pkg-bin}"
        STATUS dl_status
      )
      list(GET dl_status 0 dl_code)
      if (NOT dl_code EQUAL 0)
        message(FATAL_ERROR "Failed to download pkg: ${dl_status}")
      endif()
      if (UNIX)
        execute_process(COMMAND chmod +x "${pkg-bin}")
      endif()
    endif()
  endif()

  if (DEFINED ENV{GITHUB_ACTIONS})
    set(pkg-args -l -h -f)
  else()
    set(pkg-args -l)
  endif()
  message(STATUS "Running: ${pkg-bin} ${pkg-args}")
  execute_process(
    COMMAND "${pkg-bin}" ${pkg-args}
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE pkg-result
  )
  if (NOT pkg-result EQUAL 0)
    message(FATAL_ERROR "pkg failed with exit code ${pkg-result}")
  endif()
endif()

# On Windows DLLs, motis-project/res's FindResource(nullptr, ...) searches the
# host .exe (python.exe / Rterm.exe) instead of libmotis_routing.dll. Patch it
# to resolve the DLL's own HMODULE via GetModuleHandleExA (UNCHANGED_REFCOUNT so
# FreeLibrary unloads cleanly).
if (MSVC AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/res/create_resource.cmake")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/deps/res/create_resource.cmake" _res_cmake)
  string(REPLACE
    "auto const a = FindResource(nullptr, MAKEINTRESOURCEA(id), RT_RCDATA);"
    "HMODULE hm = nullptr; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(&create_resource), &hm); auto const a = FindResource(hm, MAKEINTRESOURCEA(id), RT_RCDATA);"
    _res_cmake_patched "${_res_cmake}")
  string(REPLACE "LoadResource(nullptr, a);" "LoadResource(hm, a);" _res_cmake_patched "${_res_cmake_patched}")
  string(REPLACE "SizeofResource(nullptr, a);" "SizeofResource(hm, a);" _res_cmake_patched "${_res_cmake_patched}")
  if (NOT _res_cmake STREQUAL _res_cmake_patched)
    message(STATUS "Patched deps/res/create_resource.cmake for Windows DLL HMODULE lookup")
    file(WRITE "${CMAKE_CURRENT_SOURCE_DIR}/deps/res/create_resource.cmake" "${_res_cmake_patched}")
  endif()
endif()

# Add ONLY the exact minimal 32-repo transitive closure (never configure
# web-server/net, openapi-cpp, adr, tiles, ctx, yaml-cpp, lmdb, curl,
# libressl, mimalloc, reflect-cpp, prometheus-cpp, oneTBB, Nominatim).
foreach(_dep
    cista
    zlib-ng
    boost
    fmt
    utl
    json
    sqlite3
    PROJ
    libmorton
    rtree.c
    tg
    geo
    res
    date
    PEGTL
    oh
    LuaJIT
    miniz
    opentelemetry-proto
    abseil-cpp
    protobuf
    opentelemetry-cpp
    pugixml
    sol2
    unordered_dense
    wyhash
    nigiri
    expat
    libosmium
    protozero
    osm
    osr)
  add_subdirectory("deps/${_dep}" EXCLUDE_FROM_ALL)
endforeach()

add_library(motis_routing SHARED
  motis_subset/src/accessibility/connectors.cc
  motis_subset/src/accessibility/destination_store.cc
  motis_subset/src/accessibility/r5r.cc
  motis_subset/src/accessibility/search.cc
  motis_subset/src/compute_footpaths.cc
  motis_subset/src/get_stops_with_traffic.cc
  motis_subset/src/match_platforms.cc
  motis_subset/src/osr/max_distance.cc
  motis_subset/src/osr/parameters.cc
  src/motis_routing.cc
)

set_target_properties(motis_routing PROPERTIES
  PREFIX "lib"
  OUTPUT_NAME "motis_routing"
)

target_compile_features(motis_routing PUBLIC cxx_std_23)
target_compile_definitions(motis_routing PRIVATE MOTIS_ROUTING_BUILDING=1)
target_include_directories(motis_routing
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/motis_subset/include
)

if (MSVC)
  target_compile_options(motis_routing PRIVATE
    /bigobj
    /constexpr:steps10000000
    /D_SILENCE_CXX20_OLD_SHARED_PTR_ATOMIC_SUPPORT_DEPRECATION_WARNING
  )
endif()

target_link_libraries(motis_routing
  PRIVATE
    nigiri
    osr
    geo
    cista
    utl
    fmt
    rtree
    $<$<BOOL:${USE_RES_TZ_DB}>:ianatzdb-res>
)

if (UNIX AND NOT APPLE)
  target_link_options(motis_routing PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map"
    "-Wl,--exclude-libs,ALL"
  )
elseif (APPLE)
  set_target_properties(motis_routing PROPERTIES
    MACOSX_RPATH ON
    INSTALL_NAME_DIR "@rpath"
  )
  target_link_options(motis_routing PRIVATE
    "-Wl,-no_deduplicate"
    "-Wl,-exported_symbol,_mr_*"
  )
endif()

# Minimal C11 smoke test binary (proves pure C header + ABI link)
add_executable(motis_routing_c_smoke tests/smoke_c11.c)
set_target_properties(motis_routing_c_smoke PROPERTIES C_STANDARD 11)
target_include_directories(motis_routing_c_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(motis_routing_c_smoke PRIVATE motis_routing)

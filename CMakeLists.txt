cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(pm-vfs
    VERSION 0.1.0
    DESCRIPTION "PolyMech VFS"
    LANGUAGES CXX)
endif()

if(NOT TARGET CLI11::CLI11 OR NOT TARGET nlohmann_json::nlohmann_json)
  include(FetchContent)
  if(NOT TARGET CLI11::CLI11)
    set(CLI11_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(CLI11_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(cli11
      GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
      GIT_TAG v2.4.2
      GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(cli11)
  endif()
  if(NOT TARGET nlohmann_json::nlohmann_json)
    set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(nlohmann_json
      GIT_REPOSITORY https://github.com/nlohmann/json.git
      GIT_TAG v3.11.3
      GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(nlohmann_json)
  endif()
endif()

# Standalone checkout keeps the path-sanitizer copy. A host that already
# built pm-commons-lib must not compile a second media::path. A host without
# commons, such as the encryption CLI, sets PM_VFS_USE_BUNDLED_SANITIZER=ON
# before add_subdirectory.
if(NOT DEFINED PM_VFS_USE_BUNDLED_SANITIZER)
  if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(PM_VFS_USE_BUNDLED_SANITIZER ON)
  else()
    set(PM_VFS_USE_BUNDLED_SANITIZER OFF)
  endif()
endif()

set(_pm_vfs_sources
  src/error.cpp
  src/path.cpp
  src/config.cpp
  src/store.cpp
  src/copy.cpp
  src/tasks.cpp)
if(WIN32)
  list(APPEND _pm_vfs_sources src/native_win.cpp)
else()
  list(APPEND _pm_vfs_sources src/native_posix.cpp)
endif()
if(PM_VFS_USE_BUNDLED_SANITIZER)
  list(APPEND _pm_vfs_sources src/commons/path_sanitizer.cpp)
endif()

add_library(pm-vfs-lib STATIC ${_pm_vfs_sources})
target_include_directories(pm-vfs-lib
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
          "${CMAKE_CURRENT_SOURCE_DIR}/src/commons")
target_compile_features(pm-vfs-lib PUBLIC cxx_std_20)
target_link_libraries(pm-vfs-lib PUBLIC nlohmann_json::nlohmann_json)
if(NOT PM_VFS_USE_BUNDLED_SANITIZER)
  if(NOT TARGET pm-commons-lib)
    message(FATAL_ERROR "pm-vfs-lib under a host requires pm-commons-lib (add commons first)")
  endif()
  target_compile_definitions(pm-vfs-lib PRIVATE PM_COMMONS_PROVIDES_IS_HTTP_URL=1)
  target_link_libraries(pm-vfs-lib PUBLIC pm-commons-lib)
endif()
if(MSVC)
  target_compile_definitions(pm-vfs-lib PRIVATE
    _CRT_SECURE_NO_WARNINGS
    _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING)
  target_compile_options(pm-vfs-lib PRIVATE /W3 /utf-8 /EHsc)
else()
  target_compile_options(pm-vfs-lib PRIVATE -Wall -Wextra)
endif()

# URI (header-only), backend contract, owned runtime — vfs-refactor.md Phase 3.
# Soft-depends on pm-vfs-lib (jail Store); links commons for string_utils on hosts.
set(_pm_vfs_client_sources
  src/client/runtime.cpp
  src/client/register_builtins.cpp
  src/client/ftp/backend.cpp
  src/client/ssh/backend.cpp
  src/client/archive/backend.cpp
  src/client/local/backend.cpp)
add_library(pm-vfs-client STATIC ${_pm_vfs_client_sources})
target_include_directories(pm-vfs-client
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/client")
target_compile_features(pm-vfs-client PUBLIC cxx_std_20)
# Error::make and OpenReadResult live in pm-vfs-lib; pull them in for static link closure.
target_link_libraries(pm-vfs-client PUBLIC pm-vfs-lib)
if(PM_VFS_USE_BUNDLED_SANITIZER)
  target_include_directories(pm-vfs-client PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/commons")
else()
  if(TARGET pm-commons-lib)
    target_compile_definitions(pm-vfs-client PUBLIC PM_COMMONS_PROVIDES_IS_HTTP_URL=1)
    target_link_libraries(pm-vfs-client PUBLIC pm-commons-lib)
  else()
    target_include_directories(pm-vfs-client PUBLIC
      "${CMAKE_CURRENT_SOURCE_DIR}/src/commons")
  endif()
endif()
if(MSVC)
  target_compile_definitions(pm-vfs-client PRIVATE
    _CRT_SECURE_NO_WARNINGS
    _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING)
  target_compile_options(pm-vfs-client PRIVATE /W3 /utf-8 /EHsc)
else()
  target_compile_options(pm-vfs-client PRIVATE -Wall -Wextra)
endif()

add_executable(pm-vfs-write-policy-test EXCLUDE_FROM_ALL tests/write-policy.cpp)
target_link_libraries(pm-vfs-write-policy-test PRIVATE pm-vfs-client)
target_compile_features(pm-vfs-write-policy-test PRIVATE cxx_std_20)

# The CLI and its HTTP listener exist when this package is the top-level
# project. A host such as the LLM server links pm-vfs-lib and serves the
# routes itself.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(FetchContent)
  if(NOT TARGET httplib::httplib)
    set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_REQUIRE_ZLIB OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(cpp_httplib
      GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
      GIT_TAG v0.16.3
      GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(cpp_httplib)
  endif()

  add_executable(pm-vfs cli/main.cpp src/http.cpp)
  target_link_libraries(pm-vfs PRIVATE pm-vfs-lib CLI11::CLI11 nlohmann_json::nlohmann_json httplib::httplib)
  target_compile_features(pm-vfs PRIVATE cxx_std_20)
  if(MSVC)
    target_compile_definitions(pm-vfs PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(pm-vfs PRIVATE /W3 /utf-8 /EHsc)
  endif()
endif()

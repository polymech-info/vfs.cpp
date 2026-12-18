# Tanit Drive facade + tanit-drive helper (FEATURE_FUSE_DRIVE).
# Call from the host after pm-vfs-lib / pm-commons-lib / CLI11 exist:
#   include(.../packages/vfs.cpp/cmake/pm-vfs-drive.cmake)
#   pm_add_vfs_drive()

function(pm_add_vfs_drive)
  if(TARGET pm-vfs-drive)
    return()
  endif()

  set(_pm_vfs_drive_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")

  add_library(pm-vfs-drive STATIC
    "${_pm_vfs_drive_root}/drive/mount_registry.cpp"
    "${_pm_vfs_drive_root}/drive/namespace.cpp"
    "${_pm_vfs_drive_root}/drive/session.cpp"
    "${_pm_vfs_drive_root}/drive/content.cpp"
    "${_pm_vfs_drive_root}/drive/catalog.cpp"
    "${_pm_vfs_drive_root}/drive/write_stage.cpp"
    "${_pm_vfs_drive_root}/drive/test_basic.cpp")
  target_include_directories(pm-vfs-drive
    PUBLIC "${_pm_vfs_drive_root}/include"
    PRIVATE
      "${_pm_vfs_drive_root}/../commons.cpp/src"
      "${_pm_vfs_drive_root}/../commons.cpp/include")
  target_compile_features(pm-vfs-drive PUBLIC cxx_std_20)
  if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(pm-vfs-drive PUBLIC nlohmann_json::nlohmann_json)
  endif()
  if(TARGET pm-vfs-client)
    target_link_libraries(pm-vfs-drive PUBLIC pm-vfs-client)
  elseif(TARGET pm-vfs-lib)
    target_link_libraries(pm-vfs-drive PUBLIC pm-vfs-lib)
  endif()
  # disk_info() for LocalTreeContent::disk — symbol from commons when linked by host.
  if(TARGET pm-commons-lib)
    target_link_libraries(pm-vfs-drive PUBLIC pm-commons-lib)
  else()
    target_sources(pm-vfs-drive PRIVATE
      "${_pm_vfs_drive_root}/../commons.cpp/src/fs/disk_info.cpp")
  endif()
  if(MSVC)
    target_compile_options(pm-vfs-drive PRIVATE /W3 /utf-8 /EHsc)
    target_compile_definitions(pm-vfs-drive PRIVATE _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(pm-vfs-drive PRIVATE -Wall -Wextra)
  endif()

  if(NOT WIN32)
    message(STATUS "FEATURE_FUSE_DRIVE: pm-vfs-drive built; tanit-drive host is Windows-only for now")
    return()
  endif()

  if(NOT TARGET CLI11::CLI11 OR NOT TARGET nlohmann_json::nlohmann_json)
    message(FATAL_ERROR "pm_add_vfs_drive requires CLI11::CLI11 and nlohmann_json::nlohmann_json")
  endif()

  set(_pm_drive_exe "tanit-drive")
  if(DEFINED PM_APP_ID_SLUG AND NOT PM_APP_ID_SLUG STREQUAL "")
    set(_pm_drive_exe "${PM_APP_ID_SLUG}-drive")
  endif()

  set(_pm_drive_sources
    "${CMAKE_SOURCE_DIR}/src/vfs/drive/drive_main.cpp"
    "${CMAKE_SOURCE_DIR}/src/vfs/drive/winfsp_probe.cpp"
    "${CMAKE_SOURCE_DIR}/src/vfs/drive/winfsp_status.cpp"
    "${CMAKE_SOURCE_DIR}/src/vfs/drive/winfsp_host.cpp"
    "${CMAKE_SOURCE_DIR}/src/vfs/drive/drive_runtime.cpp"
    "${CMAKE_SOURCE_DIR}/src/vfs/drive/drive_uri_stubs.cpp"
    "${CMAKE_SOURCE_DIR}/packages/server.cpp/src/node-features/vfs/backend.cpp"
    # Runtime::location_from_uri needs ssh/ftp parsers; archive is stubbed above.
    "${CMAKE_SOURCE_DIR}/packages/vfs.cpp/src/client/ssh/uri.cpp"
    "${CMAKE_SOURCE_DIR}/packages/vfs.cpp/src/client/ftp/uri.cpp"
    # Host process hooks (policy / secure_storage); excluded from pm-commons-lib.
    "${CMAKE_SOURCE_DIR}/packages/commons.cpp/src/host/services.cpp")

  # WinFsp SDK (optional at configure; runtime still probed). Override with -DWINFSP_DIR=...
  set(_pm_winfsp_dir "")
  if(DEFINED WINFSP_DIR AND EXISTS "${WINFSP_DIR}/inc/winfsp/winfsp.h")
    set(_pm_winfsp_dir "${WINFSP_DIR}")
  elseif(EXISTS "C:/Program Files (x86)/WinFsp/inc/winfsp/winfsp.h")
    set(_pm_winfsp_dir "C:/Program Files (x86)/WinFsp")
  elseif(EXISTS "C:/Program Files/WinFsp/inc/winfsp/winfsp.h")
    set(_pm_winfsp_dir "C:/Program Files/WinFsp")
  endif()

  if(FEATURE_FUSE_DRIVE_CMS)
    list(APPEND _pm_drive_sources
      "${CMAKE_SOURCE_DIR}/src/vfs/drive/cms_drive.cpp"
      "${CMAKE_SOURCE_DIR}/src/service_defaults.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/host_services.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/pm_cms_string_util.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/pm_cms_http.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/pm_cms_list.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/pm_cms_upload.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/pm_cms_download.cpp"
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src/cms/pm_vfs_listing.cpp")
  endif()

  add_executable(${_pm_drive_exe} ${_pm_drive_sources})
  target_compile_features(${_pm_drive_exe} PRIVATE cxx_std_20)
  target_include_directories(${_pm_drive_exe} PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_BINARY_DIR}/include"
    "${CMAKE_SOURCE_DIR}/packages/server.cpp/include"
    "${CMAKE_SOURCE_DIR}/packages/server.cpp/src/base/include"
    "${CMAKE_SOURCE_DIR}/packages/server.cpp/src/tanit-node/include"
    "${CMAKE_SOURCE_DIR}/packages/commons.cpp/src")
  target_link_libraries(${_pm_drive_exe} PRIVATE
    pm-vfs-drive
    CLI11::CLI11
    nlohmann_json::nlohmann_json
    Advapi32
    Crypt32
    Bcrypt
    Ncrypt)
  if(FEATURE_FUSE_DRIVE_CMS)
    target_compile_definitions(${_pm_drive_exe} PRIVATE
      FEATURE_FUSE_DRIVE_CMS=1
      "FEATURE_SERVICE_ENV_OVERRIDES=$<BOOL:${FEATURE_SERVICE_ENV_OVERRIDES}>")
    # service_defaults.cpp pulls desktop CMS host hooks unless this TU is lean.
    # Keep the define on this file only so the rest of tanit-drive is unchanged,
    # and so pm-media's copy of the same source is unchanged.
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/service_defaults.cpp"
      TARGET_DIRECTORY ${_pm_drive_exe}
      PROPERTIES COMPILE_DEFINITIONS "PM_LEAN_SECURITY")
    target_include_directories(${_pm_drive_exe} PRIVATE
      "${CMAKE_SOURCE_DIR}/packages/poolypress/packages/client.cpp/src"
      "${CMAKE_SOURCE_DIR}/packages/commons.cpp/include")
  else()
    target_compile_definitions(${_pm_drive_exe} PRIVATE FEATURE_FUSE_DRIVE_CMS=0)
  endif()
  target_compile_definitions(${_pm_drive_exe} PRIVATE
    FEATURE_FUSE_DRIVE=1
    PM_VFS_PHONE_NO_DESKTOP_DEFAULTS=1
    NOMINMAX
    _WIN32_WINNT=0x0A00
    _CRT_SECURE_NO_WARNINGS)
  if(_pm_winfsp_dir)
    target_include_directories(${_pm_drive_exe} PRIVATE "${_pm_winfsp_dir}/inc")
    target_link_libraries(${_pm_drive_exe} PRIVATE
      "${_pm_winfsp_dir}/lib/winfsp-x64.lib"
      delayimp)
    # Import lib without delay-load fails process start when DLL is not on PATH;
    # FspLoad() resolves InstallDir\bin\winfsp-x64.dll at runtime.
    target_link_options(${_pm_drive_exe} PRIVATE "/DELAYLOAD:winfsp-x64.dll")
    target_compile_definitions(${_pm_drive_exe} PRIVATE FEATURE_FUSE_DRIVE_WINFSP=1)
    message(STATUS "FEATURE_FUSE_DRIVE: WinFsp SDK at ${_pm_winfsp_dir}")
  else()
    target_compile_definitions(${_pm_drive_exe} PRIVATE FEATURE_FUSE_DRIVE_WINFSP=0)
    message(STATUS "FEATURE_FUSE_DRIVE: WinFsp SDK not found — mount command disabled")
  endif()
  if(TARGET pm-vfs-client)
    target_link_libraries(${_pm_drive_exe} PRIVATE pm-vfs-client)
  endif()
  # Test the real archive adapter, not tanit-drive's archive URI stub.
  if(TARGET pm-vfs-client AND TARGET archive_static)
    add_executable(pm-vfs-preview-contract EXCLUDE_FROM_ALL
      "${_pm_vfs_drive_root}/tests/preview-contract.cpp"
      "${_pm_vfs_drive_root}/src/client/archive/archive.cpp"
      "${_pm_vfs_drive_root}/src/client/ssh/uri.cpp"
      "${_pm_vfs_drive_root}/src/client/ftp/uri.cpp")
    target_compile_definitions(pm-vfs-preview-contract PRIVATE LIBARCHIVE_STATIC NOMINMAX)
    target_link_libraries(pm-vfs-preview-contract PRIVATE pm-vfs-drive pm-vfs-client archive_static)
  endif()
  if(TARGET pm-server-lib)
    target_link_libraries(${_pm_drive_exe} PRIVATE pm-server-lib)
  endif()
  if(TARGET pm-commons-net)
    target_link_libraries(${_pm_drive_exe} PRIVATE pm-commons-net)
  endif()
  if(TARGET pm-commons-lib)
    target_link_libraries(${_pm_drive_exe} PRIVATE pm-commons-lib)
  endif()
  if(TARGET sodium)
    target_link_libraries(${_pm_drive_exe} PRIVATE sodium)
  endif()
  if(TARGET logger)
    target_link_libraries(${_pm_drive_exe} PRIVATE logger)
  endif()
  if(TARGET CURL::libcurl)
    target_link_libraries(${_pm_drive_exe} PRIVATE CURL::libcurl)
  endif()
  if(MSVC)
    target_compile_options(${_pm_drive_exe} PRIVATE /W3 /utf-8 /EHsc)
  endif()
  set_target_properties(${_pm_drive_exe} PROPERTIES
    OUTPUT_NAME "tanit-drive"
    RUNTIME_OUTPUT_DIRECTORY "${PM_DIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PM_DIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PM_DIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PM_DIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PM_DIST_DIR}")

  message(STATUS "FEATURE_FUSE_DRIVE: ON — ${_pm_drive_exe} → tanit-drive.exe (Runtime + node + letter)")
endfunction()

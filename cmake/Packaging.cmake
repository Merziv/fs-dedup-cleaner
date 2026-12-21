include_guard(GLOBAL)

option(FS_DEDUP_ENABLE_PACKAGING "Generate CPack configuration and package targets" ON)
option(FS_DEDUP_PACKAGE_INCLUDE_VC_RUNTIME
       "Install the MSVC and Universal CRT runtime libraries beside the application" ON)

set(FS_DEDUP_PACKAGE_ALLOWLIST_FILE
    "${CMAKE_CURRENT_LIST_DIR}/../packaging/package-allowlist.txt" CACHE FILEPATH
    "Required UTF-8 file of CMake regexes allowed in the staged package")
if(NOT FS_DEDUP_PACKAGE_ALLOWLIST_FILE)
  set(FS_DEDUP_PACKAGE_ALLOWLIST_FILE
      "${CMAKE_CURRENT_LIST_DIR}/../packaging/package-allowlist.txt" CACHE FILEPATH
      "Required UTF-8 file of CMake regexes allowed in the staged package" FORCE)
endif()
set(FS_DEDUP_PACKAGE_PRE_BUILD_SCRIPTS "" CACHE STRING
    "Optional semicolon-separated CPack pre-build scripts run after allowlist filtering")
set(FS_DEDUP_PACKAGE_SIGNING_SCRIPT "" CACHE FILEPATH
    "Optional CPack post-build signing script; it resolves credentials only at package time")
mark_as_advanced(
  FS_DEDUP_PACKAGE_ALLOWLIST_FILE
  FS_DEDUP_PACKAGE_PRE_BUILD_SCRIPTS
  FS_DEDUP_PACKAGE_SIGNING_SCRIPT
)

function(fs_dedup_configure_windows_runtime_deployment)
  set(FS_DEDUP_RUNTIME_DEPLOY_ENABLED OFF)
  set(FS_DEDUP_RELEASE_RUNTIME_FILES)
  set(_runtime_deploy_script
      "${CMAKE_CURRENT_BINARY_DIR}/generated/DeployWindowsRuntime.cmake")
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")

  # clang-cl fuzzers use a separate static sanitizer runtime and do not need a
  # product deployment tree. Keep their configure path independent of VS Redist.
  if(NOT WIN32 OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR
     FS_DEDUP_BUILD_FUZZERS)
    configure_file(
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/DeployWindowsRuntime.cmake.in"
        "${_runtime_deploy_script}"
        @ONLY)
    set(FS_DEDUP_WINDOWS_RUNTIME_DEPLOY_SCRIPT
        "${_runtime_deploy_script}" PARENT_SCOPE)
    return()
  endif()

  if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The release runtime deployment currently requires Windows x64")
  endif()

  file(TO_CMAKE_PATH "${CMAKE_CXX_COMPILER}" _compiler_path)
  string(REGEX REPLACE "/Tools/MSVC/.*$" "" _vc_root "${_compiler_path}")
  if(_vc_root STREQUAL _compiler_path)
    message(FATAL_ERROR
      "Unable to derive the Visual C++ root from compiler: ${CMAKE_CXX_COMPILER}")
  endif()

  file(GLOB _vc_redist_versions LIST_DIRECTORIES TRUE
       "${_vc_root}/Redist/MSVC/*")
  list(SORT _vc_redist_versions COMPARE NATURAL ORDER DESCENDING)
  unset(FS_DEDUP_MSVC_RUNTIME_DIR)
  foreach(_redist_version IN LISTS _vc_redist_versions)
    set(_candidate
        "${_redist_version}/x64/Microsoft.VC143.CRT")
    if(EXISTS "${_candidate}/msvcp140_atomic_wait.dll")
      set(FS_DEDUP_MSVC_RUNTIME_DIR "${_candidate}")
      break()
    endif()
  endforeach()
  if(NOT FS_DEDUP_MSVC_RUNTIME_DIR)
    message(FATAL_ERROR
      "The x64 Microsoft.VC143.CRT redistributable directory is unavailable")
  endif()

  set(_required_msvc_runtime_names
      msvcp140.dll
      msvcp140_1.dll
      msvcp140_2.dll
      msvcp140_atomic_wait.dll
      vcruntime140.dll
      vcruntime140_1.dll)
  set(FS_DEDUP_MSVC_RUNTIME_FILES)
  foreach(_runtime_name IN LISTS _required_msvc_runtime_names)
    set(_runtime_file "${FS_DEDUP_MSVC_RUNTIME_DIR}/${_runtime_name}")
    if(NOT EXISTS "${_runtime_file}")
      message(FATAL_ERROR "Required VC143 runtime is unavailable: ${_runtime_file}")
    endif()
    list(APPEND FS_DEDUP_MSVC_RUNTIME_FILES "${_runtime_file}")
  endforeach()

  set(_windows_kits_root "")
  if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24")
    cmake_host_system_information(
      RESULT _windows_kits_root
      QUERY WINDOWS_REGISTRY
      "HKLM/SOFTWARE/Microsoft/Windows Kits/Installed Roots"
      VALUE "KitsRoot10"
      VIEW HOST
      ERROR_VARIABLE _windows_kits_registry_error)
  endif()
  if(NOT IS_DIRECTORY "${_windows_kits_root}")
    set(_windows_kits_root "C:/Program Files (x86)/Windows Kits/10/")
  endif()
  file(TO_CMAKE_PATH "${_windows_kits_root}" _windows_kits_root)

  set(FS_DEDUP_DXC_RUNTIME_DIR "${_windows_kits_root}/Redist/D3D/x64")
  set(FS_DEDUP_DXC_RUNTIME_FILES)
  foreach(_runtime_name IN ITEMS dxcompiler.dll dxil.dll)
    set(_runtime_file "${FS_DEDUP_DXC_RUNTIME_DIR}/${_runtime_name}")
    if(NOT EXISTS "${_runtime_file}")
      message(FATAL_ERROR
        "Required Windows SDK DirectX Shader Compiler runtime is unavailable: ${_runtime_file}")
    endif()
    list(APPEND FS_DEDUP_DXC_RUNTIME_FILES "${_runtime_file}")
  endforeach()

  file(GLOB _ucrt_redist_versions LIST_DIRECTORIES TRUE
       "${_windows_kits_root}/Redist/10.*")
  list(SORT _ucrt_redist_versions COMPARE NATURAL ORDER DESCENDING)
  unset(FS_DEDUP_UCRT_RUNTIME_DIR)
  foreach(_ucrt_version IN LISTS _ucrt_redist_versions)
    set(_candidate "${_ucrt_version}/ucrt/DLLs/x64")
    if(EXISTS "${_candidate}/ucrtbase.dll")
      set(FS_DEDUP_UCRT_RUNTIME_DIR "${_candidate}")
      break()
    endif()
  endforeach()
  if(NOT FS_DEDUP_UCRT_RUNTIME_DIR)
    message(FATAL_ERROR "The Windows SDK x64 Universal CRT redistributable is unavailable")
  endif()

  file(GLOB FS_DEDUP_UCRT_RUNTIME_FILES
       "${FS_DEDUP_UCRT_RUNTIME_DIR}/*.dll")
  list(SORT FS_DEDUP_UCRT_RUNTIME_FILES)
  if(NOT FS_DEDUP_UCRT_RUNTIME_FILES)
    message(FATAL_ERROR
      "No x64 Universal CRT redistributable DLLs were found in ${FS_DEDUP_UCRT_RUNTIME_DIR}")
  endif()

  set(FS_DEDUP_RELEASE_RUNTIME_FILES
      ${FS_DEDUP_MSVC_RUNTIME_FILES}
      ${FS_DEDUP_UCRT_RUNTIME_FILES}
      ${FS_DEDUP_DXC_RUNTIME_FILES})
  set(FS_DEDUP_RUNTIME_DEPLOY_ENABLED ON)
  configure_file(
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/DeployWindowsRuntime.cmake.in"
      "${_runtime_deploy_script}"
      @ONLY)
  set(FS_DEDUP_WINDOWS_RUNTIME_DEPLOY_SCRIPT
      "${_runtime_deploy_script}" PARENT_SCOPE)
  set(FS_DEDUP_RELEASE_RUNTIME_FILES
      ${FS_DEDUP_RELEASE_RUNTIME_FILES} PARENT_SCOPE)

  if(FS_DEDUP_ENABLE_PACKAGING)
    install(FILES ${FS_DEDUP_DXC_RUNTIME_FILES}
        DESTINATION bin
        CONFIGURATIONS Release RelWithDebInfo MinSizeRel)
    if(FS_DEDUP_PACKAGE_INCLUDE_VC_RUNTIME)
      install(FILES
          ${FS_DEDUP_MSVC_RUNTIME_FILES}
          ${FS_DEDUP_UCRT_RUNTIME_FILES}
          DESTINATION bin
          CONFIGURATIONS Release RelWithDebInfo MinSizeRel)
    endif()
  endif()
endfunction()

if(NOT FS_DEDUP_ENABLE_PACKAGING)
  return()
endif()

if(NOT EXISTS "${FS_DEDUP_PACKAGE_ALLOWLIST_FILE}")
  message(FATAL_ERROR
    "FS_DEDUP_PACKAGE_ALLOWLIST_FILE does not exist: ${FS_DEDUP_PACKAGE_ALLOWLIST_FILE}")
endif()

set(CPACK_PACKAGE_NAME "fs_dedup_cleaner")
set(CPACK_PACKAGE_VENDOR "FS Dedup Cleaner Project")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Find, review, and safely remove duplicate files on Windows")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_FILE_NAME
    "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}-windows-x64")
set(CPACK_PACKAGE_DIRECTORY "${PROJECT_SOURCE_DIR}/out/packages")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "FS Dedup Cleaner")
set(CPACK_PACKAGE_INSTALL_REGISTRY_KEY
    "FS Dedup Cleaner ${CPACK_PACKAGE_VERSION}")
set(CPACK_PACKAGE_CHECKSUM "SHA256")
set(CPACK_MONOLITHIC_INSTALL ON)
set(CPACK_STRIP_FILES OFF)

# The default package target and the production package preset must remain usable
# without an optional WiX Toolset installation.  The dedicated
# windows-x64-release-wix package preset selects WIX explicitly when an MSI is
# required.
set(CPACK_GENERATOR "ZIP")
set(CPACK_PACKAGE_EXECUTABLES "fs_dedup_cleaner" "FS Dedup Cleaner")
set(CPACK_CREATE_DESKTOP_LINKS "fs_dedup_cleaner")

set(CPACK_WIX_ARCHITECTURE "x64")
set(CPACK_WIX_INSTALL_SCOPE "perMachine")
set(CPACK_WIX_PROGRAM_MENU_FOLDER "FS Dedup Cleaner")
set(CPACK_WIX_ROOT_FEATURE_TITLE "FS Dedup Cleaner")
set(CPACK_WIX_UPGRADE_GUID "A4D209F6-C821-4F60-A9F7-07B1AC3C5619")
set(CPACK_WIX_PRODUCT_GUID "*")

if(EXISTS "${PROJECT_SOURCE_DIR}/README.md")
  set(CPACK_RESOURCE_FILE_README "${PROJECT_SOURCE_DIR}/README.md")
endif()
foreach(_license_name IN ITEMS LICENSE LICENSE.txt LICENSE.md)
  if(EXISTS "${PROJECT_SOURCE_DIR}/${_license_name}")
    set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/${_license_name}")
    install(FILES "${PROJECT_SOURCE_DIR}/${_license_name}" DESTINATION .)
    break()
  endif()
endforeach()

set(_qwindowkit_license "${PROJECT_SOURCE_DIR}/third_party/qwindowkit/LICENSE")
if(EXISTS "${_qwindowkit_license}")
  install(FILES "${_qwindowkit_license}" DESTINATION . RENAME NOTICE.txt)
else()
  message(FATAL_ERROR
    "Required vendored QWindowKit Apache-2.0 license file is missing: ${_qwindowkit_license}")
endif()

if(FS_DEDUP_PACKAGE_ALLOWLIST_FILE)
  file(TO_CMAKE_PATH "${FS_DEDUP_PACKAGE_ALLOWLIST_FILE}" _allowlist_file)
  set(_allowlist_hook "${CMAKE_CURRENT_BINARY_DIR}/cpack/fs_dedup_apply_allowlist.cmake")
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/cpack")
  set(_allowlist_hook_template [=[
set(_allowlist_file "@_allowlist_file@")
if(NOT EXISTS "${_allowlist_file}")
  message(FATAL_ERROR "Package allowlist does not exist: ${_allowlist_file}")
endif()
if(NOT DEFINED CPACK_TEMPORARY_DIRECTORY OR
   NOT IS_DIRECTORY "${CPACK_TEMPORARY_DIRECTORY}")
  message(FATAL_ERROR "CPACK_TEMPORARY_DIRECTORY is unavailable to the allowlist hook")
endif()

file(STRINGS "${_allowlist_file}" _raw_allowlist ENCODING UTF-8)
set(_allowlist)
foreach(_pattern IN LISTS _raw_allowlist)
  string(STRIP "${_pattern}" _pattern)
  if(_pattern STREQUAL "" OR _pattern MATCHES "^#")
    continue()
  endif()
  list(APPEND _allowlist "${_pattern}")
endforeach()
if(NOT _allowlist)
  message(FATAL_ERROR "Package allowlist contains no active regular expressions")
endif()

file(GLOB_RECURSE _staged_files LIST_DIRECTORIES FALSE
     "${CPACK_TEMPORARY_DIRECTORY}/*")
set(_kept_count 0)
set(_removed_count 0)
foreach(_staged_file IN LISTS _staged_files)
  file(RELATIVE_PATH _relative_path
       "${CPACK_TEMPORARY_DIRECTORY}" "${_staged_file}")
  string(REPLACE "\\" "/" _relative_path "${_relative_path}")
  set(_allowed FALSE)
  foreach(_pattern IN LISTS _allowlist)
    if(_relative_path MATCHES "${_pattern}")
      set(_allowed TRUE)
      break()
    endif()
  endforeach()

  if(_allowed)
    math(EXPR _kept_count "${_kept_count} + 1")
  else()
    file(REMOVE "${_staged_file}")
    math(EXPR _removed_count "${_removed_count} + 1")
  endif()
endforeach()
message(STATUS
  "Package allowlist kept ${_kept_count} files and removed ${_removed_count} files")
]=])
  string(CONFIGURE "${_allowlist_hook_template}" _allowlist_hook_content @ONLY)
  file(GENERATE OUTPUT "${_allowlist_hook}" CONTENT "${_allowlist_hook_content}")
  list(APPEND CPACK_PRE_BUILD_SCRIPTS "${_allowlist_hook}")
endif()

if(FS_DEDUP_PACKAGE_PRE_BUILD_SCRIPTS)
  list(APPEND CPACK_PRE_BUILD_SCRIPTS ${FS_DEDUP_PACKAGE_PRE_BUILD_SCRIPTS})
endif()

# Signing is deliberately package-time only. Configure never checks a certificate,
# token, timestamp service, or signtool path. The optional script receives CPack's
# CPACK_PACKAGE_FILES list and can resolve credentials from the release environment.
if(FS_DEDUP_PACKAGE_SIGNING_SCRIPT)
  list(APPEND CPACK_POST_BUILD_SCRIPTS "${FS_DEDUP_PACKAGE_SIGNING_SCRIPT}")
endif()

# CPack is included after the top-level CMakeLists has declared every install rule.
cmake_language(DEFER CALL include CPack)

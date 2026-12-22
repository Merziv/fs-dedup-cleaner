include_guard(GLOBAL)

option(FS_DEDUP_ENABLE_HARDENING "Enable compiler and linker exploit mitigations" ON)
option(FS_DEDUP_ENABLE_ASAN "Enable MSVC AddressSanitizer instrumentation" OFF)
option(FS_DEDUP_ENABLE_SPECTRE_MITIGATIONS
       "Enable MSVC Spectre mitigations when the matching runtime libraries are installed" OFF)

set(_fs_dedup_manifest_template
    "${CMAKE_CURRENT_LIST_DIR}/../packaging/fs_dedup_cleaner.manifest")
set(_fs_dedup_generated_manifest
    "${CMAKE_CURRENT_BINARY_DIR}/generated/fs_dedup_cleaner.manifest")
set(FS_DEDUP_MANIFEST_VERSION
    "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.0")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${_fs_dedup_manifest_template}"
    "${_fs_dedup_generated_manifest}"
    @ONLY)

# Migrate build trees configured before the manifest became generated. An
# explicitly supplied custom manifest remains an intentional override.
set(_fs_dedup_manifest_template_normalized "${_fs_dedup_manifest_template}")
cmake_path(NORMAL_PATH _fs_dedup_manifest_template_normalized)
if(DEFINED FS_DEDUP_APPLICATION_MANIFEST)
  set(_fs_dedup_configured_manifest_normalized
      "${FS_DEDUP_APPLICATION_MANIFEST}")
  cmake_path(NORMAL_PATH _fs_dedup_configured_manifest_normalized)
endif()
if(NOT DEFINED FS_DEDUP_APPLICATION_MANIFEST OR
   _fs_dedup_configured_manifest_normalized STREQUAL
     _fs_dedup_manifest_template_normalized)
  set(FS_DEDUP_APPLICATION_MANIFEST
      "${_fs_dedup_generated_manifest}"
      CACHE FILEPATH
      "Manifest merged into the FS Dedup Cleaner GUI executable"
      FORCE)
endif()
set(FS_DEDUP_HARDENING_TARGETS
    ""
    CACHE STRING
    "Optional target allowlist for hardening; empty hardens every executable, static, and object target"
)
set(FS_DEDUP_MANIFEST_TARGETS
    "fs_dedup_cleaner;fs_dedup_media_worker;fs_dedup_database_relocation_helper;fs_dedup_database_query_helper;fs_dedup_source_volume_health_helper;fsdc_cloud_file_worker"
    CACHE STRING
    "Executable targets that receive FS_DEDUP_APPLICATION_MANIFEST"
)
mark_as_advanced(
  FS_DEDUP_APPLICATION_MANIFEST
  FS_DEDUP_HARDENING_TARGETS
  FS_DEDUP_MANIFEST_TARGETS)

function(_fs_dedup_is_third_party_target target out_var)
  set(_is_third_party FALSE)
  if(TARGET "${target}")
    get_target_property(_target_source_dir "${target}" SOURCE_DIR)
    if(_target_source_dir)
      set(_third_party_root "${CMAKE_SOURCE_DIR}/third_party")
      cmake_path(IS_PREFIX _third_party_root "${_target_source_dir}" NORMALIZE _is_third_party)
    endif()
  endif()
  set(${out_var} "${_is_third_party}" PARENT_SCOPE)
endfunction()

function(_fs_dedup_collect_buildsystem_targets directory out_var)
  set(_collected)
  get_property(_local_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
  if(_local_targets)
    list(APPEND _collected ${_local_targets})
  endif()
  get_property(_subdirs DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
  foreach(_subdir IN LISTS _subdirs)
    _fs_dedup_collect_buildsystem_targets("${_subdir}" _subdir_targets)
    if(_subdir_targets)
      list(APPEND _collected ${_subdir_targets})
    endif()
  endforeach()
  set(${out_var} "${_collected}" PARENT_SCOPE)
endfunction()

function(fs_dedup_apply_msvc_hardening target)
  if(NOT TARGET "${target}")
    message(FATAL_ERROR "Cannot harden missing target: ${target}")
  endif()
  if(NOT MSVC)
    return()
  endif()

  get_target_property(_target_type "${target}" TYPE)
  set(_is_linkable FALSE)
  if(_target_type STREQUAL "EXECUTABLE" OR
     _target_type STREQUAL "SHARED_LIBRARY" OR
     _target_type STREQUAL "MODULE_LIBRARY")
    set(_is_linkable TRUE)
  elseif(NOT _target_type STREQUAL "STATIC_LIBRARY" AND
         NOT _target_type STREQUAL "OBJECT_LIBRARY")
    return()
  endif()

  _fs_dedup_is_third_party_target("${target}" _is_third_party)
  if(_is_third_party)
    # Third-party vendored libraries keep security hardening (/GS, /guard:cf,
    # /CETCOMPAT, ASLR/DEP, and ASAN when enabled) without escalating upstream
    # compiler warnings into build failures via /W4 or /WX.
    target_compile_options("${target}" PRIVATE
      /FS
      /GS
    )
  else()
    target_compile_options("${target}" PRIVATE
      /W4
      /WX
      # Template-heavy ScanWorker and integration-test translation units exceed
      # MSVC's default section limit in Debug builds.
      /bigobj
      /permissive-
      /Zc:__cplusplus
      # Serialize access to the shared MSVC program database when CMake builds
      # the many test targets in parallel. Without /FS, full-CPU plain builds
      # intermittently fail with C1041/C1090 despite every translation unit being valid.
      /FS
      /GS
      /sdl
    )
  endif()
  if(_is_linkable)
    target_link_options("${target}" PRIVATE /DYNAMICBASE /NXCOMPAT)

    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
      target_link_options("${target}" PRIVATE /HIGHENTROPYVA)
    endif()
  endif()

  # CFG and CET are intentionally disabled for the sanitizer preset. This avoids
  # linker/runtime combinations that are unsupported by some v143 installations.
  if(NOT FS_DEDUP_ENABLE_ASAN)
    target_compile_options("${target}" PRIVATE /guard:cf)
    if(_is_linkable)
      target_link_options("${target}" PRIVATE /guard:cf)
      if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_link_options("${target}" PRIVATE
          "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/CETCOMPAT>"
        )
      endif()
    endif()

    if(FS_DEDUP_ENABLE_SPECTRE_MITIGATIONS)
      target_compile_options("${target}" PRIVATE /Qspectre)
    endif()
  endif()

  target_compile_options("${target}" PRIVATE
    "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Gy>"
    "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Gw>"
  )
  if(_is_linkable)
    target_link_options("${target}" PRIVATE
      "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/INCREMENTAL:NO>"
      "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/OPT:REF>"
      "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/OPT:ICF>"
    )
  endif()
endfunction()

function(fs_dedup_apply_msvc_address_sanitizer target)
  if(NOT TARGET "${target}")
    message(FATAL_ERROR "Cannot instrument missing target: ${target}")
  endif()
  if(NOT MSVC)
    message(FATAL_ERROR "FS_DEDUP_ENABLE_ASAN requires an MSVC-compatible toolchain")
  endif()
  if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "FS_DEDUP_ENABLE_ASAN is supported only by the Windows x64 presets")
  endif()

  get_target_property(_target_type "${target}" TYPE)
  set(_is_linkable FALSE)
  if(_target_type STREQUAL "EXECUTABLE" OR
     _target_type STREQUAL "SHARED_LIBRARY" OR
     _target_type STREQUAL "MODULE_LIBRARY")
    set(_is_linkable TRUE)
  elseif(NOT _target_type STREQUAL "STATIC_LIBRARY" AND
         NOT _target_type STREQUAL "OBJECT_LIBRARY")
    return()
  endif()

  target_compile_options("${target}" PRIVATE /fsanitize=address /Zi)
  if(_is_linkable)
    target_link_options("${target}" PRIVATE /INCREMENTAL:NO /DEBUG)
  endif()
endfunction()

function(fs_dedup_apply_windows_manifest target)
  if(NOT TARGET "${target}")
    message(FATAL_ERROR "Cannot attach a manifest to missing target: ${target}")
  endif()
  if(NOT MSVC)
    return()
  endif()
  if(NOT EXISTS "${FS_DEDUP_APPLICATION_MANIFEST}")
    message(FATAL_ERROR
      "FS_DEDUP_APPLICATION_MANIFEST does not exist: ${FS_DEDUP_APPLICATION_MANIFEST}"
    )
  endif()

  if(CMAKE_GENERATOR MATCHES "Ninja")
    # CMake's Ninja MSVC linker wrapper owns the final mt.exe merge. Passing
    # /MANIFEST:EMBED directly leaves that wrapper with an empty manifest list
    # and makes it invoke mt.exe without an input. A .manifest target source is
    # the generator-supported way to populate that list.
    target_sources("${target}" PRIVATE "${FS_DEDUP_APPLICATION_MANIFEST}")
  else()
    target_link_options("${target}" PRIVATE
      /MANIFEST:EMBED
      "/MANIFESTINPUT:${FS_DEDUP_APPLICATION_MANIFEST}"
    )
  endif()
endfunction()

if(FS_DEDUP_ENABLE_ASAN)
  # CMake's default MSVC Debug flags contain /RTC1, which is incompatible with
  # AddressSanitizer. Shadow the cache values in this directory without rewriting
  # the user's cache or changing non-Debug configurations.
  foreach(_language IN ITEMS C CXX)
    set(_flags_variable "CMAKE_${_language}_FLAGS_DEBUG")
    if(DEFINED ${_flags_variable})
      string(REGEX REPLACE "[/-]RTC(su|[1su])" "" _asan_flags "${${_flags_variable}}")
      string(REGEX REPLACE "[ \t]+" " " _asan_flags "${_asan_flags}")
      string(STRIP "${_asan_flags}" _asan_flags)
      set(${_flags_variable} "${_asan_flags}")
    endif()
  endforeach()
endif()

function(_fs_dedup_apply_configured_release_engineering)
  set(_hardening_targets ${FS_DEDUP_HARDENING_TARGETS})
  if(NOT _hardening_targets)
    _fs_dedup_collect_buildsystem_targets("${CMAKE_CURRENT_SOURCE_DIR}" _directory_targets)
    foreach(_candidate IN LISTS _directory_targets)
      get_target_property(_is_imported "${_candidate}" IMPORTED)
      get_target_property(_is_alias "${_candidate}" ALIASED_TARGET)
      if(_is_imported OR _is_alias)
        continue()
      endif()
      get_target_property(_candidate_type "${_candidate}" TYPE)
      if(_candidate_type STREQUAL "EXECUTABLE" OR
         _candidate_type STREQUAL "SHARED_LIBRARY" OR
         _candidate_type STREQUAL "MODULE_LIBRARY" OR
         _candidate_type STREQUAL "STATIC_LIBRARY" OR
         _candidate_type STREQUAL "OBJECT_LIBRARY")
        list(APPEND _hardening_targets "${_candidate}")
      endif()
    endforeach()
  endif()

  foreach(_target IN LISTS _hardening_targets)
    if(TARGET "${_target}")
      get_target_property(_is_imported "${_target}" IMPORTED)
      get_target_property(_is_alias "${_target}" ALIASED_TARGET)
      get_target_property(_is_fuzz_target "${_target}" FS_DEDUP_FUZZ_TARGET)
      if(NOT _is_imported AND NOT _is_alias AND NOT _is_fuzz_target)
        if(FS_DEDUP_ENABLE_HARDENING)
          fs_dedup_apply_msvc_hardening("${_target}")
        endif()
        if(FS_DEDUP_ENABLE_ASAN)
          fs_dedup_apply_msvc_address_sanitizer("${_target}")
        endif()
      endif()
    endif()
  endforeach()

  # These helpers are production binaries even in build trees whose
  # cache predates their targets. Do not leave an old cached allowlist capable
  # of silently omitting its embedded application manifest.
  set(_manifest_targets ${FS_DEDUP_MANIFEST_TARGETS})
  if(TARGET fs_dedup_database_relocation_helper)
    list(APPEND _manifest_targets fs_dedup_database_relocation_helper)
  endif()
  if(TARGET fs_dedup_database_query_helper)
    list(APPEND _manifest_targets fs_dedup_database_query_helper)
  endif()
  if(TARGET fs_dedup_source_volume_health_helper)
    list(APPEND _manifest_targets fs_dedup_source_volume_health_helper)
  endif()
  if(TARGET fsdc_cloud_file_worker)
    list(APPEND _manifest_targets fsdc_cloud_file_worker)
  endif()
  list(REMOVE_DUPLICATES _manifest_targets)
  foreach(_target IN LISTS _manifest_targets)
    if(TARGET "${_target}")
      fs_dedup_apply_windows_manifest("${_target}")
    endif()
  endforeach()
endfunction()

# The module is injected immediately after project(). Defer attachment until the
# top-level CMakeLists has declared all application and test targets.
cmake_language(DEFER CALL _fs_dedup_apply_configured_release_engineering)

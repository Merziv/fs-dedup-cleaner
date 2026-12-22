cmake_minimum_required(VERSION 3.21)
project(fs_dedup_cleaner VERSION 1.0.0 LANGUAGES CXX)

include(cmake/Hardening.cmake)
include(cmake/Packaging.cmake)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(BUILD_TESTING "Build the test suite" ON)
option(FS_DEDUP_BUILD_FUZZERS "Build Clang libFuzzer targets" OFF)
include(CTest)

set(QT_SKIP_AUTO_QML_PLUGIN_INCLUSION ON CACHE BOOL
    "Skip automatic QML plugin package discovery during configure; windeployqt handles runtime deployment."
)

find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2 QuickEffects QuickShapes Svg Sql Concurrent Multimedia Widgets)
if(BUILD_TESTING)
    enable_testing()
    find_package(Qt6 6.8 REQUIRED COMPONENTS Test)
endif()

qt_standard_project_setup(REQUIRES 6.5)
if(Qt6_VERSION VERSION_GREATER_EQUAL "6.8.0")
    qt_policy(SET QTP0004 NEW)
endif()

# Layered static libraries. Each layer owns its translation units once and
# declares only the minimal Qt6/Win32 dependencies needed by its subsystem.
add_library(fs_dedup_foundation STATIC
    src/AppDataPaths.h
    src/Diagnostics.cpp
    src/Diagnostics.h
    src/DuplicateSelection.cpp
    src/DuplicateSelection.h
    src/FileIdentity.cpp
    src/FileIdentity.h
    src/FileIdentityQt.h
    src/IntrinsicPathPolicy.cpp
    src/IntrinsicPathPolicy.h
    src/NativeDirectoryWalker.cpp
    src/NativeDirectoryWalker.h
    src/OperationContext.h
    src/OperationError.h
    src/OperationHandleBudget.cpp
    src/OperationHandleBudget.h
    src/PathUtils.cpp
    src/PathUtils.h
    src/ProgressMailbox.h
    src/QtPluginPolicy.h
    src/ResourceGovernor.cpp
    src/ResourceGovernor.h
    src/ScanTypes.h
    src/UsnJournal.cpp
    src/UsnJournal.h
    src/WindowsLocator.cpp
    src/WindowsLocator.h
)
target_include_directories(fs_dedup_foundation PUBLIC src)
target_link_libraries(fs_dedup_foundation PUBLIC Qt6::Core)

add_library(fs_dedup_scope_scheduler STATIC
    src/BoundedScopeRevalidation.cpp
    src/BoundedScopeRevalidation.h
    src/BoundedTrashCapability.cpp
    src/BoundedTrashCapability.h
    src/ProfileStateStore.cpp
    src/ProfileStateStore.h
    src/ScopeAuthorization.cpp
    src/ScopeAuthorization.h
    src/ScopeRepository.cpp
    src/ScopeRepository.h
    src/ScanVolumePlan.cpp
    src/WorkScheduler.cpp
    src/WorkScheduler.h
)
target_include_directories(fs_dedup_scope_scheduler PUBLIC src)
target_link_libraries(fs_dedup_scope_scheduler PUBLIC fs_dedup_foundation Qt6::Sql)

add_library(fs_dedup_cloud_support STATIC
    src/CloudFileWorkerClient.cpp
    src/CloudFileWorkerClient.h
    src/CloudFileWorkerProtocol.cpp
    src/CloudFileWorkerProtocol.h
)
target_include_directories(fs_dedup_cloud_support PUBLIC src)
target_link_libraries(fs_dedup_cloud_support PUBLIC fs_dedup_foundation Qt6::Core)

add_library(fs_dedup_storage_core STATIC
    src/DatabaseManager.cpp
    src/DatabaseManager.h
    src/DatabaseManagerCacheValidation.cpp
    src/DatabaseManagerDirectoryIssues.cpp
    src/DatabaseManagerDuplicateQueries.cpp
    src/DatabaseManagerInternal.h
    src/DatabaseReadCoordinator.cpp
    src/DatabaseReadCoordinator.h
    src/DatabaseRelocationService.cpp
    src/DatabaseRelocationService.h
    src/DatabaseStorageLocation.cpp
    src/DatabaseStorageLocation.h
    src/DbWriteCoordinator.cpp
    src/DbWriteCoordinator.h
    src/DuplicateQueryService.cpp
    src/DuplicateQueryService.h
    src/DurableScanState.cpp
    src/DurableScanState.h
    src/DurableScanStateFrontier.cpp
    src/DurableScanStateInternal.h
    src/DurableScanStateIssues.cpp
    src/DurableScanStateJournal.cpp
    src/DurableScanStateSessions.cpp
    src/TrashJournal.cpp
    src/TrashJournal.h
)
target_include_directories(fs_dedup_storage_core PUBLIC src)
target_link_libraries(fs_dedup_storage_core PUBLIC fs_dedup_foundation Qt6::Sql)

# Isolate the FS_DEDUP_TESTING_STORAGE_RESERVE=1 test hook into a dedicated
# static library so production binaries never link or see test-only symbols.
add_library(fs_dedup_storage_reserve_prod STATIC
    src/DatabaseSchema.cpp
    src/DatabaseSchema.h
    src/DurableScanStateStorage.cpp
)
target_include_directories(fs_dedup_storage_reserve_prod PUBLIC src)
target_link_libraries(fs_dedup_storage_reserve_prod PUBLIC fs_dedup_foundation Qt6::Sql)

if(BUILD_TESTING)
    add_library(fs_dedup_storage_reserve_test STATIC
        src/DatabaseSchema.cpp
        src/DatabaseSchema.h
        src/DurableScanStateStorage.cpp
    )
    target_include_directories(fs_dedup_storage_reserve_test PUBLIC src)
    target_link_libraries(fs_dedup_storage_reserve_test PUBLIC fs_dedup_foundation Qt6::Sql)
    target_compile_definitions(fs_dedup_storage_reserve_test PUBLIC
        FS_DEDUP_TESTING_STORAGE_RESERVE=1)
endif()

# Partition helper IPC libraries by Qt/Win32 subsystem so lightweight helper
# executables never inherit unrelated QtGui, QtSql, or WMI dependencies.
add_library(fs_dedup_helpers_ipc STATIC
    src/DatabaseQueryHelperClient.cpp
    src/DatabaseQueryHelperClient.h
    src/DatabaseQueryHelperProtocol.cpp
    src/DatabaseQueryHelperProtocol.h
    src/DatabaseRelocationHelperClient.cpp
    src/DatabaseRelocationHelperClient.h
    src/DatabaseRelocationHelperProtocol.cpp
    src/DatabaseRelocationHelperProtocol.h
)
target_include_directories(fs_dedup_helpers_ipc PUBLIC src)
target_link_libraries(fs_dedup_helpers_ipc PUBLIC fs_dedup_storage_core Qt6::Core Qt6::Sql)

add_library(fs_dedup_volume_health_ipc STATIC
    src/SourceVolumeHealth.cpp
    src/SourceVolumeHealth.h
    src/SourceVolumeHealthHelperClient.cpp
    src/SourceVolumeHealthHelperClient.h
    src/SourceVolumeHealthHelperProtocol.cpp
    src/SourceVolumeHealthHelperProtocol.h
)
target_include_directories(fs_dedup_volume_health_ipc PUBLIC src)
target_link_libraries(fs_dedup_volume_health_ipc PUBLIC Qt6::Core)
if(WIN32)
    target_link_libraries(fs_dedup_volume_health_ipc PUBLIC ole32 oleaut32 wbemuuid)
endif()

add_library(fs_dedup_media_ipc STATIC
    src/MediaWorkerClient.cpp
    src/MediaWorkerClient.h
    src/MediaWorkerProtocol.cpp
    src/MediaWorkerProtocol.h
)
target_include_directories(fs_dedup_media_ipc PUBLIC src)
target_link_libraries(fs_dedup_media_ipc PUBLIC Qt6::Core Qt6::Gui)

add_library(fs_dedup_engine STATIC
    src/DirectoryDiscoveryStream.cpp
    src/DirectoryDiscoveryStream.h
    src/JournalCursorPolicy.h
    src/MaintenanceService.cpp
    src/MaintenanceService.h
    src/ScanBoundedUsn.cpp
    src/ScanBoundedUsn.h
    src/ScanCandidate.h
    src/ScanCoordinator.cpp
    src/ScanCoordinator.h
    src/ScanDiscoveryProducer.cpp
    src/ScanDiscoveryProducer.h
    src/ScanFileHashing.cpp
    src/ScanFileHashing.h
    src/ScanJournalReplay.cpp
    src/ScanJournalReplay.h
    src/ScanOperationResources.cpp
    src/ScanRecovery.cpp
    src/ScanSlotRunner.h
    src/ScanSlotRunnerCommit.cpp
    src/ScanSlotRunnerDiscovery.cpp
    src/ScanSlotRunnerFinalization.cpp
    src/ScanSlotRunnerValidation.cpp
    src/ScanSpools.cpp
    src/ScanSpools.h
    src/ScanStagedMerge.cpp
    src/ScanStagedMerge.h
    src/ScanUniqueCheckedProgressTracker.h
    src/ScanUniqueCheckedSnapshot.h
    src/ScanWorker.cpp
    src/ScanWorker.h
    src/ShutdownCoordinator.cpp
    src/ShutdownCoordinator.h
    src/TrashService.cpp
    src/TrashService.h
)
target_include_directories(fs_dedup_engine PUBLIC src)
target_link_libraries(fs_dedup_engine
    PUBLIC
        fs_dedup_foundation
        fs_dedup_scope_scheduler
        fs_dedup_cloud_support
        fs_dedup_storage_core
        fs_dedup_helpers_ipc
        Qt6::Concurrent
        Qt6::Gui
)
if(WIN32)
    target_link_libraries(fs_dedup_engine PUBLIC advapi32 bcrypt shell32 ole32)
endif()

# Own AppController.h, AppControllerInternal.h, AppControllerHelpers.cpp, and all
# non-reserve AppController domain TUs once in fs_dedup_app_core so AUTOMOC
# generates moc_AppController.cpp only once.  Only AppControllerDatabaseStorage.cpp
# is compiled directly on fs_dedup_cleaner and fs_dedup_cleaner_appcontroller_tests
# so the FS_DEDUP_TESTING_STORAGE_RESERVE split stays isolated to that single TU.
add_library(fs_dedup_app_core STATIC
    src/AppController.cpp
    src/AppController.h
    src/AppControllerCacheHealth.cpp
    src/AppControllerDirectoryIssues.cpp
    src/AppControllerGroups.cpp
    src/AppControllerHelpers.cpp
    src/AppControllerInternal.h
    src/AppControllerReconciliation.cpp
    src/AppControllerScan.cpp
    src/AppControllerScopes.cpp
    src/AppControllerSelectedGroup.cpp
    src/AppControllerShutdown.cpp
    src/AppControllerTrash.cpp
    src/AppVariantListModel.cpp
    src/AppVariantListModel.h
    src/CompletionSound.cpp
    src/CompletionSound.h
)
target_include_directories(fs_dedup_app_core PUBLIC src)
target_link_libraries(fs_dedup_app_core
    PUBLIC
        fs_dedup_engine
        fs_dedup_volume_health_ipc
        Qt6::Concurrent
        Qt6::Core
        Qt6::Gui
        Qt6::Sql
)
if(WIN32)
    target_link_libraries(fs_dedup_app_core PUBLIC winmm)
endif()

qt_add_executable(fs_dedup_cleaner
    src/main.cpp
    src/ApplicationIcon.cpp
    src/ApplicationIcon.h
    src/AppControllerDatabaseStorage.cpp
    src/SingleInstanceGate.cpp
    src/SingleInstanceGate.h
    src/ThumbnailProvider.cpp
    src/ThumbnailProvider.h
    src/TrayController.cpp
    src/TrayController.h
    src/WindowChromeController.cpp
    src/WindowChromeController.h
    resources/app_icons.qrc
)
set_target_properties(fs_dedup_cleaner PROPERTIES AUTORCC ON)

qt_add_executable(fs_dedup_media_worker
    src/media_worker_main.cpp
)
set_target_properties(fs_dedup_media_worker PROPERTIES WIN32_EXECUTABLE FALSE)
target_include_directories(fs_dedup_media_worker PRIVATE src)
target_link_libraries(fs_dedup_media_worker PRIVATE
    fs_dedup_media_ipc Qt6::Core Qt6::Gui Qt6::Multimedia)
if(WIN32)
    target_link_libraries(fs_dedup_media_worker PRIVATE shell32 ole32)
endif()

qt_add_executable(fs_dedup_database_relocation_helper
    src/database_relocation_helper_main.cpp
)
set_target_properties(fs_dedup_database_relocation_helper PROPERTIES WIN32_EXECUTABLE FALSE)
target_include_directories(fs_dedup_database_relocation_helper PRIVATE src)
target_link_libraries(fs_dedup_database_relocation_helper PRIVATE
    fs_dedup_foundation
    fs_dedup_storage_core
    fs_dedup_storage_reserve_prod
    fs_dedup_helpers_ipc
    Qt6::Core
    Qt6::Sql)

# WMI can block outside the caller's control while COM is connecting to a
# volume-health provider.  Keep the probe in a disposable, single-operation
# helper so shutdown can terminate the job after its bounded grace period.
qt_add_executable(fs_dedup_source_volume_health_helper
    src/source_volume_health_helper_main.cpp
)
set_target_properties(fs_dedup_source_volume_health_helper PROPERTIES WIN32_EXECUTABLE FALSE)
target_include_directories(fs_dedup_source_volume_health_helper PRIVATE src)
target_link_libraries(fs_dedup_source_volume_health_helper PRIVATE
    fs_dedup_volume_health_ipc Qt6::Core)

# Database reads which may outlive a scan boundary run in a disposable,
# single-operation helper.  Keep this target separate from the relocation
# helper so a cancelled read can never retain the application's SQLite handle.
qt_add_executable(fs_dedup_database_query_helper
    src/database_query_helper_main.cpp
)
set_target_properties(fs_dedup_database_query_helper PROPERTIES WIN32_EXECUTABLE FALSE)
target_include_directories(fs_dedup_database_query_helper PRIVATE src)
target_link_libraries(fs_dedup_database_query_helper PRIVATE
    fs_dedup_foundation
    fs_dedup_scope_scheduler
    fs_dedup_storage_core
    fs_dedup_storage_reserve_prod
    fs_dedup_helpers_ipc
    Qt6::Core
    Qt6::Sql)

qt_add_executable(fsdc_cloud_file_worker
    src/cloud_file_worker_main.cpp)
set_target_properties(fsdc_cloud_file_worker PROPERTIES WIN32_EXECUTABLE FALSE)
target_link_libraries(fsdc_cloud_file_worker PRIVATE
    fs_dedup_cloud_support fs_dedup_foundation Qt6::Gui)
if(WIN32)
    target_link_libraries(fsdc_cloud_file_worker PRIVATE CldApi shell32 ole32)
endif()

add_dependencies(
    fs_dedup_cleaner fs_dedup_media_worker fs_dedup_database_relocation_helper
    fs_dedup_database_query_helper fs_dedup_source_volume_health_helper fsdc_cloud_file_worker)

set(FS_DEDUP_QML_FILES
    qml/Main.qml
    qml/AppTitleBar.qml
    qml/NavigationRail.qml
    qml/OverviewPage.qml
    qml/LocationsPage.qml
    qml/HealthPage.qml
    qml/FluentTheme.qml
    qml/FluentSurface.qml
    qml/FluentButton.qml
    qml/FluentIcon.qml
    qml/FluentToggle.qml
    qml/CleanupModeCheckBox.qml
    qml/FluentScrollBar.qml
    qml/SectionHeader.qml
    qml/StatusBadge.qml
    qml/EmptyState.qml
    qml/OperationStrip.qml
    qml/ScanDetailsDialog.qml
    qml/CacheHealthDialog.qml
    qml/ThumbnailPreview.qml
    qml/ScanIssuesDialog.qml
    qml/ReviewPage.qml
    qml/GroupInspectorPane.qml
    qml/QuickLookOverlay.qml
    qml/StagingDock.qml
    qml/SettingsDialog.qml
    qml/MainAppDialogs.qml
    qml/DatabaseLocationRecoveryDialog.qml
    qml/DatabaseDecisionDialog.qml
)

set_source_files_properties(qml/FluentTheme.qml
    PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(fs_dedup_cleaner
    URI DedupApp
    VERSION 1.0
    QML_FILES ${FS_DEDUP_QML_FILES}
)

target_include_directories(fs_dedup_cleaner PRIVATE src)
target_compile_definitions(fs_dedup_cleaner PRIVATE
    FS_DEDUP_APPLICATION_VERSION="${PROJECT_VERSION}")

# Make Qt private targets visible in the top-level scope before adding
# QWindowKit so Qt6's finalizer target-walk does not warn on QWKCore/QWKQuick.
set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 6.8 QUIET COMPONENTS CorePrivate GuiPrivate QuickPrivate)
set(QWINDOWKIT_BUILD_STATIC ON CACHE BOOL "Build static QWindowKit libraries" FORCE)
set(QWINDOWKIT_BUILD_WIDGETS OFF CACHE BOOL "Disable QWindowKit widgets module" FORCE)
set(QWINDOWKIT_BUILD_QUICK ON CACHE BOOL "Enable QWindowKit Qt Quick module" FORCE)
set(QWINDOWKIT_BUILD_EXAMPLES OFF CACHE BOOL "Disable QWindowKit examples" FORCE)
set(QWINDOWKIT_BUILD_TESTS OFF CACHE BOOL "Disable QWindowKit tests" FORCE)
set(QWINDOWKIT_BUILD_DOCUMENTATIONS OFF CACHE BOOL "Disable QWindowKit documentation" FORCE)
set(QWINDOWKIT_INSTALL OFF CACHE BOOL "Disable QWindowKit install rules" FORCE)
add_subdirectory(third_party/qwindowkit EXCLUDE_FROM_ALL)

target_link_libraries(fs_dedup_cleaner
    PRIVATE
        fs_dedup_app_core
        fs_dedup_storage_reserve_prod
        fs_dedup_media_ipc
        QWindowKit::Quick
        Qt6::Core
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::QuickEffects
        Qt6::QuickShapes
        Qt6::Svg
        Qt6::Sql
        Qt6::Concurrent
        Qt6::Widgets
)

if(MSVC)
    # Qt 6.11's generated QML cache instantiates QJS templates that emit C4702
    # inside Qt headers. Keep /WX for every other diagnostic while suppressing
    # that external-header false positive for QML-bearing targets.
    target_compile_options(fs_dedup_cleaner PRIVATE /wd4702)
endif()

if(BUILD_TESTING)
    qt_add_executable(fs_dedup_cleaner_tests
        tests/CoreLogicTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_tests PROPERTIES WIN32_EXECUTABLE FALSE)

    target_include_directories(fs_dedup_cleaner_tests PRIVATE src)

    target_link_libraries(fs_dedup_cleaner_tests
        PRIVATE
            fs_dedup_engine
            fs_dedup_storage_reserve_test
            Qt6::Concurrent
            Qt6::Core
            Qt6::Gui
            Qt6::Sql
            Qt6::Test
    )

    # QtTest selects the Visual Studio debugger logger by default on Windows,
    # which leaves CTest with an empty failure body.  Run the suite in two
    # disjoint runtime-discovered partitions so the large filesystem/SQLite
    # fixtures cannot consume the whole suite timeout before the safety corpus
    # finishes.  The helper validates the complete function inventory and
    # persists native text plus JUnit detail for each partition.
    if(FS_DEDUP_ENABLE_ASAN)
        # Leave a small CTest-wrapper window after the helper's owned child
        # timeout so execute_process can reap the QtTest process and report a
        # useful failure before CTest's outer timeout fires.
        set(_core_test_execution_timeout 1150)
    else()
        set(_core_test_execution_timeout 850)
    endif()
    add_test(
        NAME fs_dedup_cleaner_core_tests
        COMMAND ${CMAKE_COMMAND}
            -DCORE_TEST_EXE=$<TARGET_FILE:fs_dedup_cleaner_tests>
            -DCORE_TEST_PARTITION=normal
            -DCORE_TEST_TIMEOUT_SECONDS=${_core_test_execution_timeout}
            -DCORE_TEST_OUTPUT_BASENAME=${CMAKE_CURRENT_BINARY_DIR}/Testing/Temporary/fs_dedup_cleaner_core_tests-$<CONFIG>
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunCoreTestPartition.cmake")
    add_test(
        NAME fs_dedup_cleaner_core_heavy_tests
        COMMAND ${CMAKE_COMMAND}
            -DCORE_TEST_EXE=$<TARGET_FILE:fs_dedup_cleaner_tests>
            -DCORE_TEST_PARTITION=heavy
            -DCORE_TEST_TIMEOUT_SECONDS=${_core_test_execution_timeout}
            -DCORE_TEST_OUTPUT_BASENAME=${CMAKE_CURRENT_BINARY_DIR}/Testing/Temporary/fs_dedup_cleaner_core_heavy_tests-$<CONFIG>
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunCoreTestPartition.cmake")
    if(FS_DEDUP_ENABLE_ASAN)
        # Keep the prior sanitizer allowance per partition.  ASan makes the
        # deliberate large-fixture tests substantially slower.
        set_tests_properties(fs_dedup_cleaner_core_tests fs_dedup_cleaner_core_heavy_tests PROPERTIES
            TIMEOUT 1200
            ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000"
            RUN_SERIAL TRUE)
    else()
        # Each partition remains below the former 1200-second suite guard;
        # QtTest retains its normal per-function watchdog in the routine
        # partition. The heavy partition's 10k-candidate trash pipeline runs
        # ~250-350 s in Debug, so only the partition timeout bounds it.
        set_tests_properties(fs_dedup_cleaner_core_tests fs_dedup_cleaner_core_heavy_tests PROPERTIES
            TIMEOUT 900
            RUN_SERIAL TRUE)
        set_tests_properties(fs_dedup_cleaner_core_heavy_tests PROPERTIES
            ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000")
    endif()
    set_tests_properties(fs_dedup_cleaner_core_heavy_tests
        PROPERTIES DEPENDS fs_dedup_cleaner_core_tests)
    # `ctest -LE heavy` runs the routine safety corpus without the soak,
    # production-sized, and performance-gate partition.
    set_tests_properties(fs_dedup_cleaner_core_tests PROPERTIES LABELS "core")
    set_tests_properties(fs_dedup_cleaner_core_heavy_tests PROPERTIES LABELS "core;heavy")

    qt_add_executable(fs_dedup_cleaner_windows_locator_tests
        tests/WindowsLocatorTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_windows_locator_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_windows_locator_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_windows_locator_tests
        PRIVATE fs_dedup_foundation Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_windows_locator_tests
        COMMAND fs_dedup_cleaner_windows_locator_tests)
    set_tests_properties(fs_dedup_cleaner_windows_locator_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_scope_authorization_tests
        tests/ScopeAuthorizationTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_scope_authorization_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_scope_authorization_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_scope_authorization_tests
        PRIVATE fs_dedup_scope_scheduler Qt6::Core Qt6::Test)
    add_test(NAME fs_dedup_cleaner_scope_authorization_tests COMMAND fs_dedup_cleaner_scope_authorization_tests)
    set_tests_properties(fs_dedup_cleaner_scope_authorization_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_appcontroller_tests
        tests/AppControllerStartupTests.cpp
        src/AppControllerDatabaseStorage.cpp
    )
    set_target_properties(fs_dedup_cleaner_appcontroller_tests PROPERTIES WIN32_EXECUTABLE FALSE)

    target_include_directories(fs_dedup_cleaner_appcontroller_tests PRIVATE src)

    target_link_libraries(fs_dedup_cleaner_appcontroller_tests
        PRIVATE
            fs_dedup_app_core
            fs_dedup_storage_reserve_test
            Qt6::Concurrent
            Qt6::Core
            Qt6::Gui
            Qt6::Sql
            Qt6::Test
    )

    add_test(
        NAME fs_dedup_cleaner_appcontroller_tests
        COMMAND fs_dedup_cleaner_appcontroller_tests
            -o "${CMAKE_CURRENT_BINARY_DIR}/Testing/Temporary/fs_dedup_cleaner_appcontroller_tests-$<CONFIG>.txt,txt"
            -o "${CMAKE_CURRENT_BINARY_DIR}/Testing/Temporary/fs_dedup_cleaner_appcontroller_tests-$<CONFIG>.junit.xml,junitxml")
    if(FS_DEDUP_ENABLE_ASAN)
        # The 200,000-group model approaches QtTest's default per-function watchdog under ASan.
        set_tests_properties(fs_dedup_cleaner_appcontroller_tests PROPERTIES
            TIMEOUT 1800
            ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000")
    else()
        # The whole suite (including the 200,000-group ordering regression)
        # takes four to eight minutes in a fresh MSVC Debug build.
        set_tests_properties(fs_dedup_cleaner_appcontroller_tests PROPERTIES TIMEOUT 900)
    endif()

    qt_add_executable(fs_dedup_cleaner_profile_state_tests
        tests/ProfileStateStoreTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_profile_state_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_profile_state_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_profile_state_tests
        PRIVATE fs_dedup_scope_scheduler Qt6::Core Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_profile_state_tests
        COMMAND fs_dedup_cleaner_profile_state_tests)
    set_tests_properties(fs_dedup_cleaner_profile_state_tests PROPERTIES TIMEOUT 60)

    qt_add_executable(fs_dedup_cleaner_db_write_coordinator_tests
        tests/DbWriteCoordinatorTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_db_write_coordinator_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_db_write_coordinator_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_db_write_coordinator_tests
        PRIVATE fs_dedup_storage_core fs_dedup_storage_reserve_prod Qt6::Core Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_db_write_coordinator_tests
        COMMAND fs_dedup_cleaner_db_write_coordinator_tests)
    set_tests_properties(fs_dedup_cleaner_db_write_coordinator_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_database_schema_reset_tests
        tests/DatabaseSchemaResetTests.cpp
    )
    set_target_properties(
        fs_dedup_cleaner_database_schema_reset_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_database_schema_reset_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_database_schema_reset_tests
        PRIVATE fs_dedup_storage_core fs_dedup_storage_reserve_test Qt6::Core Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_database_schema_reset_tests
        COMMAND fs_dedup_cleaner_database_schema_reset_tests)
    # The compact-layout and production-query benchmarks deliberately build
    # large SQLite fixtures.  They normally finish well below a minute, but a
    # busy Debug host can cross that boundary without a correctness failure.
    set_tests_properties(fs_dedup_cleaner_database_schema_reset_tests PROPERTIES TIMEOUT 120)

    qt_add_executable(fs_dedup_cleaner_database_relocation_tests
        tests/DatabaseRelocationServiceTests.cpp
    )
    set_target_properties(
        fs_dedup_cleaner_database_relocation_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_database_relocation_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_database_relocation_tests
        PRIVATE fs_dedup_storage_core fs_dedup_storage_reserve_prod Qt6::Core Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_database_relocation_tests
        COMMAND fs_dedup_cleaner_database_relocation_tests)
    set_tests_properties(fs_dedup_cleaner_database_relocation_tests PROPERTIES TIMEOUT 120)

    qt_add_executable(fs_dedup_cleaner_database_relocation_helper_tests
        tests/DatabaseRelocationHelperTests.cpp
    )
    set_target_properties(
        fs_dedup_cleaner_database_relocation_helper_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(
        fs_dedup_cleaner_database_relocation_helper_tests PRIVATE src)
    target_link_libraries(
        fs_dedup_cleaner_database_relocation_helper_tests
        PRIVATE fs_dedup_helpers_ipc fs_dedup_storage_reserve_prod Qt6::Core Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_database_relocation_helper_tests
        COMMAND fs_dedup_cleaner_database_relocation_helper_tests)
    set_tests_properties(
        fs_dedup_cleaner_database_relocation_helper_tests PROPERTIES TIMEOUT 120)

    qt_add_executable(fs_dedup_cleaner_database_query_helper_tests
        tests/DatabaseQueryHelperTests.cpp
    )
    add_dependencies(
        fs_dedup_cleaner_appcontroller_tests fs_dedup_database_query_helper
        fs_dedup_database_relocation_helper fs_dedup_database_relocation_helper_hang)

    qt_add_executable(fs_dedup_cleaner_database_read_coordinator_tests
        tests/DatabaseReadCoordinatorTests.cpp
    )
    set_target_properties(
        fs_dedup_cleaner_database_read_coordinator_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(
        fs_dedup_cleaner_database_read_coordinator_tests PRIVATE src)
    target_link_libraries(
        fs_dedup_cleaner_database_read_coordinator_tests
        PRIVATE fs_dedup_storage_core Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_database_read_coordinator_tests
        COMMAND fs_dedup_cleaner_database_read_coordinator_tests)
    set_tests_properties(
        fs_dedup_cleaner_database_read_coordinator_tests PROPERTIES TIMEOUT 30)
    set_target_properties(
        fs_dedup_cleaner_database_query_helper_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_database_query_helper_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_database_query_helper_tests
        PRIVATE fs_dedup_helpers_ipc fs_dedup_storage_reserve_prod Qt6::Core Qt6::Sql Qt6::Test)
    add_dependencies(
        fs_dedup_cleaner_database_query_helper_tests fs_dedup_database_query_helper)
    add_test(
        NAME fs_dedup_cleaner_database_query_helper_tests
        COMMAND fs_dedup_cleaner_database_query_helper_tests)
    set_tests_properties(
        fs_dedup_cleaner_database_query_helper_tests PROPERTIES TIMEOUT 120)

    qt_add_executable(fs_dedup_cleaner_source_volume_health_helper_tests
        tests/SourceVolumeHealthHelperTests.cpp
    )
    set_target_properties(
        fs_dedup_cleaner_source_volume_health_helper_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_source_volume_health_helper_tests PRIVATE src)
    target_link_libraries(
        fs_dedup_cleaner_source_volume_health_helper_tests
        PRIVATE fs_dedup_volume_health_ipc Qt6::Core Qt6::Test)
    add_dependencies(
        fs_dedup_cleaner_source_volume_health_helper_tests fs_dedup_source_volume_health_helper)
    add_test(
        NAME fs_dedup_cleaner_source_volume_health_helper_tests
        COMMAND fs_dedup_cleaner_source_volume_health_helper_tests)
    set_tests_properties(
        fs_dedup_cleaner_source_volume_health_helper_tests PROPERTIES TIMEOUT 60)

    qt_add_executable(
        fs_dedup_database_relocation_helper_hang
        tests/DatabaseRelocationHelperFixtureMain.cpp)
    set_target_properties(
        fs_dedup_database_relocation_helper_hang PROPERTIES WIN32_EXECUTABLE FALSE)
    target_link_libraries(fs_dedup_database_relocation_helper_hang PRIVATE Qt6::Core)
    add_dependencies(
        fs_dedup_cleaner_database_relocation_helper_tests
        fs_dedup_cleaner_database_query_helper_tests
        fs_dedup_cleaner_database_read_coordinator_tests
        fs_dedup_database_relocation_helper
        fs_dedup_database_relocation_helper_hang)

    qt_add_executable(fs_dedup_cleaner_progress_mailbox_tests
        tests/ProgressMailboxTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_progress_mailbox_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_progress_mailbox_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_progress_mailbox_tests
        PRIVATE fs_dedup_foundation Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_progress_mailbox_tests
        COMMAND fs_dedup_cleaner_progress_mailbox_tests)
    set_tests_properties(fs_dedup_cleaner_progress_mailbox_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_scan_unique_checked_progress_tests
        tests/ScanUniqueCheckedProgressTrackerTests.cpp
        src/ScanUniqueCheckedProgressTracker.h
        src/ScanUniqueCheckedSnapshot.h
    )
    set_target_properties(
        fs_dedup_cleaner_scan_unique_checked_progress_tests
        PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_scan_unique_checked_progress_tests PRIVATE src)
    target_link_libraries(
        fs_dedup_cleaner_scan_unique_checked_progress_tests
        PRIVATE Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_scan_unique_checked_progress_tests
        COMMAND fs_dedup_cleaner_scan_unique_checked_progress_tests)
    set_tests_properties(
        fs_dedup_cleaner_scan_unique_checked_progress_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_database_concurrency_tests
        tests/DatabaseConcurrencyTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_database_concurrency_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_database_concurrency_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_database_concurrency_tests
        PRIVATE fs_dedup_engine fs_dedup_storage_reserve_test Qt6::Concurrent Qt6::Core Qt6::Gui Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_database_concurrency_tests
        COMMAND fs_dedup_cleaner_database_concurrency_tests)
    set_tests_properties(fs_dedup_cleaner_database_concurrency_tests PROPERTIES TIMEOUT 60)

    qt_add_executable(fs_dedup_cleaner_durable_scan_state_tests
        tests/DurableScanStateTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_durable_scan_state_tests
        PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_durable_scan_state_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_durable_scan_state_tests
        PRIVATE fs_dedup_storage_core fs_dedup_storage_reserve_prod fs_dedup_cloud_support Qt6::Core Qt6::Sql Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_durable_scan_state_tests
        COMMAND fs_dedup_cleaner_durable_scan_state_tests)
    # The full suite includes 60k-directory and multi-volume/spool fixtures.
    # Its 140 Debug test incidents take about 142s in a clean measured run;
    # keep a suite-level allowance rather than killing otherwise passing tests
    # at the former 120s aggregate limit. Individual bounded-work assertions
    # remain in the tests themselves.
    set_tests_properties(fs_dedup_cleaner_durable_scan_state_tests PROPERTIES TIMEOUT 300)

    option(FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE
        "Enable real automatic-maintenance modes in the synthetic reclamation benchmark" OFF)
    function(fs_dedup_add_cache_reclamation_benchmark target durable_source_root label)
        if(label STREQUAL "initial-master")
            # Keep the baseline isolated from fs_dedup_storage_core and
            # fs_dedup_storage_reserve_prod so an immutable single-file
            # baseline DurableScanState.cpp never collides with refactored TUs.
            qt_add_executable(${target}
                tests/CacheReclamationBenchmark.cpp
                ${durable_source_root}/DurableScanState.cpp
                ${durable_source_root}/DurableScanState.h
                src/DatabaseSchema.cpp
            )
            target_include_directories(${target} BEFORE PRIVATE "${durable_source_root}")
            target_include_directories(${target} PRIVATE src)
            target_link_libraries(${target} PRIVATE fs_dedup_foundation Qt6::Core Qt6::Sql)
            target_compile_definitions(${target} PRIVATE FS_DEDUP_CACHE_BENCHMARK_BASELINE=1)
        else()
            qt_add_executable(${target}
                tests/CacheReclamationBenchmark.cpp
            )
            target_include_directories(${target} PRIVATE src)
            target_link_libraries(${target} PRIVATE
                fs_dedup_storage_core
                fs_dedup_storage_reserve_prod
                fs_dedup_scope_scheduler
                Qt6::Core
                Qt6::Sql)
            if(FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE)
                target_link_libraries(${target} PRIVATE
                    fs_dedup_engine
                    fs_dedup_helpers_ipc
                    fs_dedup_cloud_support)
                target_compile_definitions(${target} PRIVATE FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE=1)
            endif()
        endif()
        set_target_properties(${target} PROPERTIES WIN32_EXECUTABLE FALSE EXCLUDE_FROM_ALL TRUE)
        target_compile_definitions(${target} PRIVATE FS_DEDUP_CACHE_BENCHMARK_LABEL="${label}")
    endfunction()
    fs_dedup_add_cache_reclamation_benchmark(
        fs_dedup_cleaner_cache_reclamation_benchmark "${CMAKE_CURRENT_SOURCE_DIR}/src" patched)
    set(FS_DEDUP_CACHE_BENCHMARK_BASELINE_DIR "" CACHE PATH
        "Optional immutable baseline directory containing DurableScanState.cpp and its matching header")
    if(FS_DEDUP_CACHE_BENCHMARK_BASELINE_DIR)
        if(NOT EXISTS "${FS_DEDUP_CACHE_BENCHMARK_BASELINE_DIR}/DurableScanState.cpp"
           OR NOT EXISTS "${FS_DEDUP_CACHE_BENCHMARK_BASELINE_DIR}/DurableScanState.h")
            message(FATAL_ERROR "The cache-reclamation benchmark baseline source pair is missing")
        endif()
        fs_dedup_add_cache_reclamation_benchmark(fs_dedup_cleaner_cache_reclamation_baseline
            "${FS_DEDUP_CACHE_BENCHMARK_BASELINE_DIR}" initial-master)
    endif()

    qt_add_executable(fs_dedup_cleaner_resource_governor_tests
        tests/ResourceGovernorTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_resource_governor_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_resource_governor_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_resource_governor_tests
        PRIVATE fs_dedup_scope_scheduler Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_resource_governor_tests
        COMMAND fs_dedup_cleaner_resource_governor_tests)
    set_tests_properties(fs_dedup_cleaner_resource_governor_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_diagnostics_tests
        tests/DiagnosticsTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_diagnostics_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_diagnostics_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_diagnostics_tests
        PRIVATE fs_dedup_foundation Qt6::Core Qt6::Test)
    add_test(NAME fs_dedup_cleaner_diagnostics_tests COMMAND fs_dedup_cleaner_diagnostics_tests)
    set_tests_properties(fs_dedup_cleaner_diagnostics_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_app_variant_list_model_tests
        tests/AppVariantListModelTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_app_variant_list_model_tests
        PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_app_variant_list_model_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_app_variant_list_model_tests
        PRIVATE fs_dedup_app_core Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_app_variant_list_model_tests
        COMMAND fs_dedup_cleaner_app_variant_list_model_tests)
    set_tests_properties(fs_dedup_cleaner_app_variant_list_model_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_media_worker_protocol_tests
        tests/MediaWorkerProtocolTests.cpp
    )
    set_target_properties(fs_dedup_cleaner_media_worker_protocol_tests
        PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_media_worker_protocol_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_media_worker_protocol_tests
        PRIVATE fs_dedup_media_ipc Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_media_worker_protocol_tests
        COMMAND fs_dedup_cleaner_media_worker_protocol_tests)
    set_tests_properties(fs_dedup_cleaner_media_worker_protocol_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_media_worker_malformed tests/MediaWorkerFixtureMain.cpp)
    set_target_properties(fs_dedup_media_worker_malformed PROPERTIES WIN32_EXECUTABLE FALSE)
    target_link_libraries(fs_dedup_media_worker_malformed PRIVATE Qt6::Core)

    qt_add_executable(fs_dedup_media_worker_hang tests/MediaWorkerFixtureMain.cpp)
    set_target_properties(fs_dedup_media_worker_hang PROPERTIES WIN32_EXECUTABLE FALSE)
    target_compile_definitions(fs_dedup_media_worker_hang PRIVATE MEDIA_WORKER_FIXTURE_HANG=1)
    target_link_libraries(fs_dedup_media_worker_hang PRIVATE Qt6::Core)

    qt_add_executable(fs_dedup_cleaner_media_worker_client_tests
        tests/MediaWorkerClientTests.cpp
        tests/MediaTestFixture.h
    )
    set_target_properties(fs_dedup_cleaner_media_worker_client_tests
        PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_media_worker_client_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_media_worker_client_tests
        PRIVATE fs_dedup_media_ipc Qt6::Core Qt6::Gui Qt6::Test)
    add_dependencies(fs_dedup_cleaner_media_worker_client_tests
        fs_dedup_media_worker
        fs_dedup_media_worker_hang
        fs_dedup_media_worker_malformed)
    add_test(
        NAME fs_dedup_cleaner_media_worker_client_tests
        COMMAND fs_dedup_cleaner_media_worker_client_tests)
    set_tests_properties(fs_dedup_cleaner_media_worker_client_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_thumbnail_provider_tests
        tests/ThumbnailProviderTests.cpp
        tests/MediaTestFixture.h
        src/ThumbnailProvider.cpp
        src/ThumbnailProvider.h
    )
    set_target_properties(fs_dedup_cleaner_thumbnail_provider_tests
        PROPERTIES
            WIN32_EXECUTABLE FALSE
            QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
    target_include_directories(fs_dedup_cleaner_thumbnail_provider_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_thumbnail_provider_tests
        PRIVATE fs_dedup_foundation fs_dedup_media_ipc Qt6::Concurrent Qt6::Core Qt6::Gui Qt6::Quick Qt6::Test)
    add_dependencies(fs_dedup_cleaner_thumbnail_provider_tests fs_dedup_media_worker)
    add_test(
        NAME fs_dedup_cleaner_thumbnail_provider_tests
        COMMAND fs_dedup_cleaner_thumbnail_provider_tests)
    set_tests_properties(fs_dedup_cleaner_thumbnail_provider_tests PROPERTIES TIMEOUT 30)

    add_executable(fs_dedup_cleaner_native_directory_walker_tests
        tests/NativeDirectoryWalkerTests.cpp
    )
    target_include_directories(fs_dedup_cleaner_native_directory_walker_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_native_directory_walker_tests
        PRIVATE fs_dedup_foundation Qt6::Core)
    add_test(
        NAME fs_dedup_cleaner_native_directory_walker_tests
        COMMAND fs_dedup_cleaner_native_directory_walker_tests)
    set_tests_properties(fs_dedup_cleaner_native_directory_walker_tests PROPERTIES TIMEOUT 30)

    add_executable(fs_dedup_cleaner_directory_discovery_stream_tests
        tests/DirectoryDiscoveryStreamTests.cpp
    )
    target_include_directories(fs_dedup_cleaner_directory_discovery_stream_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_directory_discovery_stream_tests
        PRIVATE fs_dedup_engine Qt6::Core)
    add_test(NAME fs_dedup_cleaner_directory_discovery_stream_tests
        COMMAND fs_dedup_cleaner_directory_discovery_stream_tests)
    set_tests_properties(fs_dedup_cleaner_directory_discovery_stream_tests PROPERTIES TIMEOUT 60)

    add_executable(fs_dedup_cleaner_usn_journal_tests
        tests/UsnJournalTests.cpp
    )
    target_include_directories(fs_dedup_cleaner_usn_journal_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_usn_journal_tests PRIVATE fs_dedup_foundation)
    add_test(
        NAME fs_dedup_cleaner_usn_journal_tests
        COMMAND fs_dedup_cleaner_usn_journal_tests)
    set_tests_properties(fs_dedup_cleaner_usn_journal_tests PROPERTIES TIMEOUT 30)

    qt_add_executable(fs_dedup_cleaner_qml_ui_tests
        tests/QmlUiContractTests.cpp)
    set_target_properties(fs_dedup_cleaner_qml_ui_tests
        PROPERTIES
            WIN32_EXECUTABLE FALSE
            QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
    qt_add_qml_module(fs_dedup_cleaner_qml_ui_tests
        URI DedupApp
        VERSION 1.0
        OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml-ui-tests/DedupApp"
        QML_FILES ${FS_DEDUP_QML_FILES})
    target_link_libraries(fs_dedup_cleaner_qml_ui_tests
        PRIVATE
            Qt6::Core
            Qt6::Gui
            Qt6::Qml
            Qt6::Quick
            Qt6::QuickControls2
            Qt6::QuickEffects
            Qt6::QuickShapes
            Qt6::Svg
            Qt6::Test)
    if(MSVC)
        # Qt 6.11's QJS engine templates trigger C4702 when instantiated by the
        # mock-heavy UI contract fixture; keep /WX for project code while
        # suppressing this external-header false positive on this target only.
        target_compile_options(fs_dedup_cleaner_qml_ui_tests PRIVATE /wd4702)
    endif()
    if(TARGET Qt6::QOffscreenIntegrationPlugin)
        add_custom_command(TARGET fs_dedup_cleaner_qml_ui_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                "$<TARGET_FILE_DIR:fs_dedup_cleaner_qml_ui_tests>/platforms"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:Qt6::QOffscreenIntegrationPlugin>"
                "$<TARGET_FILE_DIR:fs_dedup_cleaner_qml_ui_tests>/platforms/"
            COMMENT "Deploying Qt offscreen platform plugin for QML UI tests")
    endif()
    add_test(
        NAME fs_dedup_cleaner_qml_ui_tests
        COMMAND fs_dedup_cleaner_qml_ui_tests
            -o "${CMAKE_CURRENT_BINARY_DIR}/Testing/Temporary/fs_dedup_cleaner_qml_ui_tests-$<CONFIG>.txt,txt"
            -o "${CMAKE_CURRENT_BINARY_DIR}/Testing/Temporary/fs_dedup_cleaner_qml_ui_tests-$<CONFIG>.junit.xml,junitxml")
    # Every case loads the full window; the image-based FluentWinUI3 style makes
    # that slower under the software renderer than the old Material style.
    # The suite needed 350 s of 360 before the Restart scan dialog test; keep headroom.
    set_tests_properties(fs_dedup_cleaner_qml_ui_tests PROPERTIES
        TIMEOUT 600
        ENVIRONMENT
            "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QSG_RHI_BACKEND=software;QML_DISABLE_DISK_CACHE=1")

    qt_add_executable(fs_dedup_cleaner_single_instance_tests
        tests/SingleInstanceGateTests.cpp
        src/SingleInstanceGate.cpp
        src/SingleInstanceGate.h)
    set_target_properties(fs_dedup_cleaner_single_instance_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(fs_dedup_cleaner_single_instance_tests PRIVATE src)
    target_link_libraries(fs_dedup_cleaner_single_instance_tests PRIVATE Qt6::Core Qt6::Test)
    add_test(
        NAME fs_dedup_cleaner_single_instance_tests
        COMMAND fs_dedup_cleaner_single_instance_tests -o -,txt)
    set_tests_properties(fs_dedup_cleaner_single_instance_tests PROPERTIES TIMEOUT 30)

    add_test(
        NAME fs_dedup_cleaner_qmllint
        COMMAND "$<TARGET_FILE:Qt6::qmllint>"
            "@${CMAKE_CURRENT_BINARY_DIR}/.rcc/qmllint/fs_dedup_cleaner.rsp")
    set_tests_properties(fs_dedup_cleaner_qmllint PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        TIMEOUT 60)

    add_library(fs_dedup_fuzz_path_utils_compile OBJECT fuzz/FuzzPathUtils.cpp)
    target_include_directories(fs_dedup_fuzz_path_utils_compile PRIVATE src)
    target_link_libraries(fs_dedup_fuzz_path_utils_compile PRIVATE Qt6::Core)

    add_library(fs_dedup_fuzz_media_worker_protocol_compile OBJECT
        fuzz/FuzzMediaWorkerProtocol.cpp)
    target_include_directories(fs_dedup_fuzz_media_worker_protocol_compile PRIVATE src)
    target_link_libraries(fs_dedup_fuzz_media_worker_protocol_compile PRIVATE Qt6::Core)

    add_library(fs_dedup_fuzz_trash_journal_compile OBJECT fuzz/FuzzTrashJournal.cpp)
    target_include_directories(fs_dedup_fuzz_trash_journal_compile PRIVATE src)
    target_link_libraries(fs_dedup_fuzz_trash_journal_compile PRIVATE Qt6::Core Qt6::Sql)

    add_custom_target(fs_dedup_cleaner_test_binaries ALL
        COMMAND "${CMAKE_COMMAND}" -E true
        COMMENT "Building test binaries for ctest"
    )
    add_dependencies(fs_dedup_cleaner_test_binaries
        fs_dedup_cleaner_tests
        fs_dedup_cleaner_windows_locator_tests
        fs_dedup_cleaner_appcontroller_tests
        fs_dedup_cleaner_profile_state_tests
        fs_dedup_cleaner_database_schema_reset_tests
        fs_dedup_cleaner_database_relocation_tests
        fs_dedup_cleaner_database_concurrency_tests
        fs_dedup_cleaner_database_read_coordinator_tests
        fs_dedup_cleaner_database_relocation_helper_tests
        fs_dedup_cleaner_database_query_helper_tests
        fs_dedup_cleaner_source_volume_health_helper_tests
        fs_dedup_cleaner_db_write_coordinator_tests
        fs_dedup_cleaner_durable_scan_state_tests
        fs_dedup_cleaner_progress_mailbox_tests
        fs_dedup_cleaner_media_worker_protocol_tests
        fs_dedup_cleaner_media_worker_client_tests
        fs_dedup_cleaner_thumbnail_provider_tests
        fs_dedup_cleaner_diagnostics_tests
        fs_dedup_cleaner_app_variant_list_model_tests
        fs_dedup_cleaner_resource_governor_tests
        fs_dedup_cleaner_native_directory_walker_tests
        fs_dedup_cleaner_directory_discovery_stream_tests
        fs_dedup_cleaner_scope_authorization_tests
        fs_dedup_cleaner_usn_journal_tests
        fs_dedup_cleaner_qml_ui_tests
        fs_dedup_cleaner_single_instance_tests
        fs_dedup_cleaner_qmllint
        fs_dedup_fuzz_path_utils_compile
        fs_dedup_fuzz_media_worker_protocol_compile
        fs_dedup_fuzz_trash_journal_compile
    )
endif()

foreach(cloud_consumer IN ITEMS fs_dedup_cleaner fs_dedup_cleaner_tests
        fs_dedup_cleaner_appcontroller_tests fs_dedup_cleaner_database_concurrency_tests
        fs_dedup_cleaner_directory_discovery_stream_tests fs_dedup_cleaner_durable_scan_state_tests)
    if(TARGET ${cloud_consumer})
        target_link_libraries(${cloud_consumer} PRIVATE fs_dedup_cloud_support)
        add_dependencies(${cloud_consumer} fsdc_cloud_file_worker)
    endif()
endforeach()

if(FS_DEDUP_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "FS_DEDUP_BUILD_FUZZERS requires Clang or clang-cl")
    endif()

    set(_fs_dedup_clang_cl FALSE)
    if(WIN32 AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(_fs_dedup_clang_cl TRUE)
        if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
            message(FATAL_ERROR "Windows libFuzzer targets currently require an x64 clang-cl toolchain")
        endif()
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" --print-resource-dir
            RESULT_VARIABLE _fs_dedup_clang_resource_result
            OUTPUT_VARIABLE _fs_dedup_clang_resource_dir
            ERROR_VARIABLE _fs_dedup_clang_resource_error
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(NOT _fs_dedup_clang_resource_result EQUAL 0 OR
           _fs_dedup_clang_resource_dir STREQUAL "")
            message(FATAL_ERROR
                "clang-cl resource directory is unavailable: ${_fs_dedup_clang_resource_error}")
        endif()
        file(TO_CMAKE_PATH "${_fs_dedup_clang_resource_dir}/lib/windows"
            _fs_dedup_clang_runtime_dir)
        foreach(_runtime_file IN ITEMS
                clang_rt.fuzzer-x86_64.lib
                clang_rt.asan_dynamic-x86_64.lib
                clang_rt.asan_static_runtime_thunk-x86_64.lib
                clang_rt.asan_dynamic-x86_64.dll)
            if(NOT EXISTS "${_fs_dedup_clang_runtime_dir}/${_runtime_file}")
                message(FATAL_ERROR
                    "Required clang-cl fuzz runtime is missing: "
                    "${_fs_dedup_clang_runtime_dir}/${_runtime_file}")
            endif()
        endforeach()
    endif()

    function(fs_dedup_add_fuzzer target)
        add_executable(${target} ${ARGN})
        target_include_directories(${target} PRIVATE src)
        if(_fs_dedup_clang_cl)
            set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
            target_compile_options(${target} PRIVATE
                "-fsanitize=fuzzer,address"
                /Oy-
                /Zi
            )
            # LLVM's Windows libFuzzer runtime is built without MSVC STL container annotations.
            # Match that ABI while retaining ASan instrumentation for the target itself.
            target_compile_definitions(${target} PRIVATE
                _DISABLE_STRING_ANNOTATION
                _DISABLE_VECTOR_ANNOTATION
            )
            target_link_options(${target} PRIVATE
                "/libpath:${_fs_dedup_clang_runtime_dir}"
                "/wholearchive:${_fs_dedup_clang_runtime_dir}/clang_rt.fuzzer-x86_64.lib"
                /debug
                /incremental:no
                "${_fs_dedup_clang_runtime_dir}/clang_rt.asan_dynamic-x86_64.lib"
                "/wholearchive:${_fs_dedup_clang_runtime_dir}/clang_rt.asan_static_runtime_thunk-x86_64.lib"
            )
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${_fs_dedup_clang_runtime_dir}/clang_rt.asan_dynamic-x86_64.dll"
                    "$<TARGET_FILE_DIR:${target}>"
                COMMENT "Deploying the clang-cl ASan runtime for ${target}"
            )
        else()
            target_compile_options(${target} PRIVATE
                -fsanitize=fuzzer,address
                -fno-omit-frame-pointer
            )
            target_link_options(${target} PRIVATE
                -fsanitize=fuzzer,address
                -fno-omit-frame-pointer
            )
        endif()
        set_target_properties(${target} PROPERTIES FS_DEDUP_FUZZ_TARGET TRUE)
    endfunction()

    fs_dedup_add_fuzzer(fs_dedup_fuzz_path_utils
        fuzz/FuzzPathUtils.cpp
        src/PathUtils.cpp
        src/PathUtils.h
        src/WindowsLocator.cpp
        src/WindowsLocator.h)
    target_link_libraries(fs_dedup_fuzz_path_utils PRIVATE Qt6::Core)

    fs_dedup_add_fuzzer(fs_dedup_fuzz_media_worker_protocol
        fuzz/FuzzMediaWorkerProtocol.cpp
        src/MediaWorkerProtocol.cpp
        src/MediaWorkerProtocol.h)
    target_link_libraries(fs_dedup_fuzz_media_worker_protocol PRIVATE Qt6::Core)

    fs_dedup_add_fuzzer(fs_dedup_fuzz_trash_journal
        fuzz/FuzzTrashJournal.cpp
        src/TrashJournal.cpp
        src/TrashJournal.h
        src/FileIdentityQt.h)
    target_compile_definitions(fs_dedup_fuzz_trash_journal PRIVATE
        FSDC_TRASH_JOURNAL_FUZZ_UNSAFE_SYNC=1
        FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION=1)
    target_link_libraries(fs_dedup_fuzz_trash_journal PRIVATE Qt6::Core Qt6::Sql)
endif()

if(WIN32 AND CMAKE_GENERATOR MATCHES "Visual Studio")
    add_custom_target(refresh_clangd_compile_commands
        COMMAND cmd /c call "${CMAKE_SOURCE_DIR}/build-clangd.cmd"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        BYPRODUCTS
            "${CMAKE_SOURCE_DIR}/build-clangd-nmake/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "Refreshing compile_commands.json for clangd indexing"
    )
endif()

if(COMMAND fs_dedup_configure_windows_runtime_deployment)
    fs_dedup_configure_windows_runtime_deployment()
endif()

if(WIN32)
    set(FS_DEDUP_APPLICATION_ICON_FILE
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/fs_dedup_cleaner.ico")
    set(_fs_dedup_application_icon_resource
        "${CMAKE_CURRENT_BINARY_DIR}/generated/fs_dedup_cleaner_icon.rc")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ApplicationIcon.rc.in"
        "${_fs_dedup_application_icon_resource}"
        @ONLY)
    set_source_files_properties(
        "${_fs_dedup_application_icon_resource}"
        PROPERTIES OBJECT_DEPENDS "${FS_DEDUP_APPLICATION_ICON_FILE}")
    target_sources(fs_dedup_cleaner PRIVATE "${_fs_dedup_application_icon_resource}")

    set(_fs_dedup_version_tuple
        "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
    function(fs_dedup_add_windows_version_info
             target file_description internal_name original_filename)
        set(FS_DEDUP_RESOURCE_VERSION_TUPLE "${_fs_dedup_version_tuple}")
        set(FS_DEDUP_RESOURCE_VERSION_STRING "${PROJECT_VERSION}")
        set(FS_DEDUP_RESOURCE_FILE_DESCRIPTION "${file_description}")
        set(FS_DEDUP_RESOURCE_INTERNAL_NAME "${internal_name}")
        set(FS_DEDUP_RESOURCE_ORIGINAL_FILENAME "${original_filename}")
        set(_resource_file
            "${CMAKE_CURRENT_BINARY_DIR}/generated/${target}_version.rc")
        configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WindowsVersionInfo.rc.in"
            "${_resource_file}"
            @ONLY)
        target_sources(${target} PRIVATE "${_resource_file}")
    endfunction()

    fs_dedup_add_windows_version_info(
        fs_dedup_cleaner
        "FS Dedup Cleaner"
        "fs_dedup_cleaner"
        "fs_dedup_cleaner.exe")
    fs_dedup_add_windows_version_info(
        fs_dedup_media_worker
        "FS Dedup Cleaner media worker"
        "fs_dedup_media_worker"
        "fs_dedup_media_worker.exe")
    fs_dedup_add_windows_version_info(
        fs_dedup_database_query_helper
        "FS Dedup Cleaner database query helper"
        "fs_dedup_database_query_helper"
        "fs_dedup_database_query_helper.exe")
    fs_dedup_add_windows_version_info(
        fs_dedup_database_relocation_helper
        "FS Dedup Cleaner database relocation helper"
        "fs_dedup_database_relocation_helper"
        "fs_dedup_database_relocation_helper.exe")
    fs_dedup_add_windows_version_info(
        fs_dedup_source_volume_health_helper
        "FS Dedup Cleaner source volume health helper"
        "fs_dedup_source_volume_health_helper"
        "fs_dedup_source_volume_health_helper.exe")
    fs_dedup_add_windows_version_info(
        fsdc_cloud_file_worker
        "FS Dedup Cleaner cloud file worker"
        "fsdc_cloud_file_worker"
        "fsdc_cloud_file_worker.exe")

    set_target_properties(fs_dedup_cleaner PROPERTIES WIN32_EXECUTABLE TRUE)
    target_link_libraries(fs_dedup_cleaner PRIVATE dwmapi gdi32 shell32 ole32 oleaut32 wbemuuid advapi32 bcrypt winmm)
    if(TARGET fs_dedup_cleaner_appcontroller_tests)
        target_link_libraries(fs_dedup_cleaner_appcontroller_tests PRIVATE shell32 ole32 oleaut32 wbemuuid advapi32 bcrypt winmm)
    endif()
    if(TARGET fs_dedup_cleaner_tests)
        target_link_libraries(fs_dedup_cleaner_tests PRIVATE advapi32 bcrypt)
    endif()
    if(TARGET fs_dedup_cleaner_database_concurrency_tests)
        target_link_libraries(fs_dedup_cleaner_database_concurrency_tests PRIVATE advapi32 bcrypt)
    endif()
    if(TARGET fs_dedup_cleaner_single_instance_tests)
        target_link_libraries(fs_dedup_cleaner_single_instance_tests PRIVATE advapi32 bcrypt)
    endif()

    get_target_property(QT_QMAKE_EXECUTABLE Qt6::qmake IMPORTED_LOCATION)
    if(QT_QMAKE_EXECUTABLE)
        get_filename_component(QT_BIN_DIR "${QT_QMAKE_EXECUTABLE}" DIRECTORY)
        set(WINDEPLOYQT_EXECUTABLE "${QT_BIN_DIR}/windeployqt.exe")
    endif()

    if(EXISTS "${WINDEPLOYQT_EXECUTABLE}")
        set(_fs_dedup_excluded_sql_plugins
            "qsqlibase,qsqlmimer,qsqloci,qsqlodbc,qsqlpsql")
        set(_fs_dedup_excluded_plugin_types "qmltooling")
        add_custom_command(TARGET fs_dedup_media_worker POST_BUILD
            COMMAND "${WINDEPLOYQT_EXECUTABLE}"
                --no-compiler-runtime
                --no-translations
                --skip-plugin-types "${_fs_dedup_excluded_plugin_types}"
                --exclude-plugins "${_fs_dedup_excluded_sql_plugins}"
                "$<TARGET_FILE:fs_dedup_media_worker>"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_media_worker>"
                -P "${FS_DEDUP_WINDOWS_RUNTIME_DEPLOY_SCRIPT}"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_media_worker>"
                -P "${CMAKE_SOURCE_DIR}/cmake/PruneQtSqlDrivers.cmake"
            COMMENT "Deploying isolated media worker runtime dependencies with windeployqt"
        )

        add_custom_command(TARGET fs_dedup_database_query_helper POST_BUILD
            COMMAND "${WINDEPLOYQT_EXECUTABLE}"
                --no-compiler-runtime
                --no-translations
                --skip-plugin-types "${_fs_dedup_excluded_plugin_types}"
                --exclude-plugins "${_fs_dedup_excluded_sql_plugins}"
                "$<TARGET_FILE:fs_dedup_database_query_helper>"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_database_query_helper>"
                -P "${FS_DEDUP_WINDOWS_RUNTIME_DEPLOY_SCRIPT}"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_database_query_helper>"
                -P "${CMAKE_SOURCE_DIR}/cmake/PruneQtSqlDrivers.cmake"
            COMMENT "Deploying isolated database query helper runtime dependencies with windeployqt"
        )

        add_custom_command(TARGET fs_dedup_cleaner POST_BUILD
            COMMAND "${WINDEPLOYQT_EXECUTABLE}"
                --no-compiler-runtime
                --no-translations
                --skip-plugin-types "${_fs_dedup_excluded_plugin_types}"
                --exclude-plugins "${_fs_dedup_excluded_sql_plugins}"
                --qmldir "${CMAKE_SOURCE_DIR}/qml"
                "$<TARGET_FILE:fs_dedup_cleaner>"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_cleaner>"
                -P "${FS_DEDUP_WINDOWS_RUNTIME_DEPLOY_SCRIPT}"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_cleaner>"
                -P "${CMAKE_SOURCE_DIR}/cmake/PruneQtSqlDrivers.cmake"
            COMMENT "Deploying Qt runtime dependencies with windeployqt"
        )

        foreach(TEST_TARGET
                fs_dedup_cleaner_tests
                fs_dedup_cleaner_windows_locator_tests
                fs_dedup_cleaner_appcontroller_tests
                fs_dedup_cleaner_profile_state_tests
                fs_dedup_cleaner_database_schema_reset_tests
                fs_dedup_cleaner_database_relocation_tests
                fs_dedup_cleaner_database_concurrency_tests
                fs_dedup_cleaner_database_read_coordinator_tests
                fs_dedup_cleaner_database_relocation_helper_tests
                fs_dedup_cleaner_db_write_coordinator_tests
                fs_dedup_cleaner_durable_scan_state_tests
                fs_dedup_cleaner_progress_mailbox_tests
                fs_dedup_cleaner_media_worker_protocol_tests
                fs_dedup_cleaner_media_worker_client_tests
                fs_dedup_cleaner_thumbnail_provider_tests
                fs_dedup_cleaner_database_query_helper_tests
                fs_dedup_cleaner_source_volume_health_helper_tests
                fs_dedup_cleaner_diagnostics_tests
                fs_dedup_cleaner_app_variant_list_model_tests
                fs_dedup_cleaner_resource_governor_tests
                fs_dedup_cleaner_directory_discovery_stream_tests
                fs_dedup_cleaner_scope_authorization_tests
                fs_dedup_cleaner_single_instance_tests
                fs_dedup_cleaner_qml_ui_tests
                fs_dedup_fuzz_path_utils
                fs_dedup_fuzz_media_worker_protocol
                fs_dedup_fuzz_trash_journal)
            if(TARGET ${TEST_TARGET})
                set(_fs_dedup_windeploy_config)
                set(_fs_dedup_windeploy_qml)
                get_target_property(
                    _fs_dedup_is_fuzz_target ${TEST_TARGET} FS_DEDUP_FUZZ_TARGET)
                if(_fs_dedup_is_fuzz_target)
                    # Sanitizer PDB information makes windeployqt misclassify the Release fuzzer
                    # executable as Debug even though it imports the release Qt libraries.
                    set(_fs_dedup_windeploy_config --release)
                endif()
                set(_fs_dedup_sql_driver_config "$<CONFIG>")
                if(_fs_dedup_is_fuzz_target)
                    set(_fs_dedup_sql_driver_config Release)
                endif()
                if(TEST_TARGET STREQUAL "fs_dedup_cleaner_qml_ui_tests")
                    set(_fs_dedup_windeploy_qml --qmldir "${CMAKE_SOURCE_DIR}/qml")
                endif()
                add_custom_command(TARGET ${TEST_TARGET} POST_BUILD
                COMMAND "${WINDEPLOYQT_EXECUTABLE}"
                    ${_fs_dedup_windeploy_config}
                    --no-compiler-runtime
                    --no-translations
                    --skip-plugin-types "${_fs_dedup_excluded_plugin_types}"
                    --exclude-plugins "${_fs_dedup_excluded_sql_plugins}"
                    ${_fs_dedup_windeploy_qml}
                    "$<TARGET_FILE:${TEST_TARGET}>"
                COMMAND "${CMAKE_COMMAND}"
                    "-Dconfig=${_fs_dedup_sql_driver_config}"
                    "-Ddeployment_root=$<TARGET_FILE_DIR:${TEST_TARGET}>"
                    -P "${CMAKE_SOURCE_DIR}/cmake/PruneQtSqlDrivers.cmake"
                COMMENT "Deploying Qt test runtime dependencies with windeployqt"
                )
            endif()
        endforeach()

        set(_fs_dedup_final_deployment_dependencies
            fs_dedup_cleaner
            fsdc_cloud_file_worker
            fs_dedup_media_worker
            fs_dedup_database_relocation_helper
            fs_dedup_database_query_helper
            fs_dedup_source_volume_health_helper)
        if(TARGET fs_dedup_cleaner_test_binaries)
            list(APPEND _fs_dedup_final_deployment_dependencies
                fs_dedup_cleaner_test_binaries)
        endif()
        add_custom_target(fs_dedup_finalize_deployment ALL
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_cleaner>"
                -P "${FS_DEDUP_WINDOWS_RUNTIME_DEPLOY_SCRIPT}"
            COMMAND "${CMAKE_COMMAND}"
                "-Dconfig=$<CONFIG>"
                "-Ddeployment_root=$<TARGET_FILE_DIR:fs_dedup_cleaner>"
                -P "${CMAKE_SOURCE_DIR}/cmake/PruneQtSqlDrivers.cmake"
            DEPENDS ${_fs_dedup_final_deployment_dependencies}
            COMMENT "Finalizing deterministic Windows runtime deployment")
    else()
        message(FATAL_ERROR
            "windeployqt.exe is required for a runnable Windows build but was not found")
    endif()
endif()

install(TARGETS
    fs_dedup_cleaner
    fsdc_cloud_file_worker
    fs_dedup_media_worker
    fs_dedup_database_relocation_helper
    fs_dedup_database_query_helper
    fs_dedup_source_volume_health_helper
    BUNDLE DESTINATION .
    RUNTIME DESTINATION bin
)

qt_generate_deploy_qml_app_script(
    TARGET fs_dedup_cleaner
    OUTPUT_SCRIPT FS_DEDUP_APP_DEPLOY_SCRIPT
    NO_COMPILER_RUNTIME
    NO_TRANSLATIONS
    EXCLUDE_PLUGIN_TYPES qmltooling
    EXCLUDE_PLUGINS qsqlibase qsqlmimer qsqloci qsqlodbc qsqlpsql
)
install(SCRIPT "${FS_DEDUP_APP_DEPLOY_SCRIPT}")

qt_generate_deploy_app_script(
    TARGET fs_dedup_media_worker
    OUTPUT_SCRIPT FS_DEDUP_MEDIA_WORKER_DEPLOY_SCRIPT
    NO_COMPILER_RUNTIME
    NO_TRANSLATIONS
    EXCLUDE_PLUGIN_TYPES qmltooling
    EXCLUDE_PLUGINS qsqlibase qsqlmimer qsqloci qsqlodbc qsqlpsql
)
install(SCRIPT "${FS_DEDUP_MEDIA_WORKER_DEPLOY_SCRIPT}")

qt_generate_deploy_app_script(
    TARGET fs_dedup_database_relocation_helper
    OUTPUT_SCRIPT FS_DEDUP_DATABASE_RELOCATION_HELPER_DEPLOY_SCRIPT
    NO_COMPILER_RUNTIME
    NO_TRANSLATIONS
    EXCLUDE_PLUGIN_TYPES qmltooling
    EXCLUDE_PLUGINS qsqlibase qsqlmimer qsqloci qsqlodbc qsqlpsql
)
install(SCRIPT "${FS_DEDUP_DATABASE_RELOCATION_HELPER_DEPLOY_SCRIPT}")

qt_generate_deploy_app_script(
    TARGET fs_dedup_database_query_helper
    OUTPUT_SCRIPT FS_DEDUP_DATABASE_QUERY_HELPER_DEPLOY_SCRIPT
    NO_COMPILER_RUNTIME
    NO_TRANSLATIONS
    EXCLUDE_PLUGIN_TYPES qmltooling
    EXCLUDE_PLUGINS qsqlibase qsqlmimer qsqloci qsqlodbc qsqlpsql
)
install(SCRIPT "${FS_DEDUP_DATABASE_QUERY_HELPER_DEPLOY_SCRIPT}")

qt_generate_deploy_app_script(
    TARGET fs_dedup_source_volume_health_helper
    OUTPUT_SCRIPT FS_DEDUP_SOURCE_VOLUME_HEALTH_HELPER_DEPLOY_SCRIPT
    NO_COMPILER_RUNTIME
    NO_TRANSLATIONS
    EXCLUDE_PLUGIN_TYPES qmltooling
    EXCLUDE_PLUGINS qsqlibase qsqlmimer qsqloci qsqlodbc qsqlpsql
)
install(SCRIPT "${FS_DEDUP_SOURCE_VOLUME_HEALTH_HELPER_DEPLOY_SCRIPT}")

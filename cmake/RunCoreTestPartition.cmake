# Run one disjoint, runtime-discovered partition of the CoreLogic QtTest suite.
#
# The executable remains the source of truth for its test function list.  This
# keeps the CTest split valid when tests are added or removed without making a
# second, manually maintained allow-list of all CoreLogic functions.

if(NOT DEFINED CORE_TEST_EXE OR NOT EXISTS "${CORE_TEST_EXE}")
    message(FATAL_ERROR "CORE_TEST_EXE must name an existing CoreLogic test executable")
endif()
if(NOT DEFINED CORE_TEST_PARTITION
   OR NOT CORE_TEST_PARTITION STREQUAL "normal"
   AND NOT CORE_TEST_PARTITION STREQUAL "heavy")
    message(FATAL_ERROR "CORE_TEST_PARTITION must be normal or heavy")
endif()
if(NOT DEFINED CORE_TEST_OUTPUT_BASENAME OR CORE_TEST_OUTPUT_BASENAME STREQUAL "")
    message(FATAL_ERROR "CORE_TEST_OUTPUT_BASENAME is required")
endif()
if(NOT DEFINED CORE_TEST_TIMEOUT_SECONDS)
    # Keep direct invocations and already-configured CTest trees bounded too.
    # Newly generated CTest commands always pass the configuration-specific value.
    set(CORE_TEST_TIMEOUT_SECONDS 850)
endif()
if(NOT "${CORE_TEST_TIMEOUT_SECONDS}" MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR
        "CORE_TEST_TIMEOUT_SECONDS must be a positive integer, got '${CORE_TEST_TIMEOUT_SECONDS}'")
endif()

# These are deliberately explicit: they are the tests whose large synthetic
# fixtures or sustained throughput gates should not delay the ordinary safety
# corpus.  A new expensive test must be added here deliberately; it cannot be
# silently omitted because the runtime inventory below checks every function.
set(_heavy_function_names
    databaseSchemaDefersLargeIncompleteRunRecovery
    databaseDuplicateGroupLoadCapsPersistedGroupsUnderPressure
    trashServiceExecutesTenThousandCandidatePipelineWithoutHandleLeaks
    trashServiceNeverOpensScanOnlyScopesOrRemoteOnlySurvivors
    trashServiceFailpointRestartsRecoverEveryDurableBoundary
    scanRollingPreparedReplayPromotesSpoolBeyondHeadReservation
    scanRollingProductionSizedPreparedOverlapGate
    scanRollingPipelineControlledPerformanceGate
    scanRollingPipelineLargeDatabaseBenchmark
    scanCleanupMillionRowMaterializationCancellationIsPromptAndRestoresPublishedIndex
    scanFinalizationCancellationSkipsManyScopeRevalidationsAndPersistsValidatedRows
    scanPublishesLateDuplicateBeforePeriodicSnapshotInBothModes
    # Real 440 MiB WAL frames per row against the production 448 MiB warning.
    scanRollingCommitRecheckDrainsLateReader
    # Production-sized 4,096-candidate slot seeded with 8,192 files.
    scanRollingPrepared4096ProducerWaitFollowsRetiredCohort
)

execute_process(
    COMMAND "${CORE_TEST_EXE}" -functions
    RESULT_VARIABLE _list_result
    OUTPUT_VARIABLE _list_output
    ERROR_VARIABLE _list_error
    TIMEOUT 30
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT "${_list_result}" STREQUAL "0")
    message(FATAL_ERROR
        "CoreLogic -functions enumeration failed (${_list_result}): ${_list_error}")
endif()

# QtTest prints one function per line, followed by ().  Validate every
# nonempty line: a permissive substring match could silently drop a new
# output format and incorrectly claim that the partitions are complete.
string(REPLACE "\r" "" _list_output "${_list_output}")
string(REPLACE "\n" ";" _function_rows "${_list_output}")
if(NOT _function_rows)
    message(FATAL_ERROR "CoreLogic -functions returned no test functions")
endif()

set(_all_functions)
set(_normal_functions)
set(_heavy_functions)
foreach(_row IN LISTS _function_rows)
    string(STRIP "${_row}" _row)
    if(_row STREQUAL "")
        continue()
    endif()
    if(NOT _row MATCHES "^[A-Za-z_][A-Za-z0-9_]*\\(\\)$")
        message(FATAL_ERROR "Unexpected CoreLogic -functions row: '${_row}'")
    endif()
    string(REGEX REPLACE "\\(\\)$" "" _function "${_row}")
    if(_function STREQUAL "initTestCase" OR _function STREQUAL "cleanupTestCase")
        continue()
    endif()
    if(_function STREQUAL "")
        message(FATAL_ERROR "CoreLogic -functions contained an empty function row")
    endif()

    list(FIND _all_functions "${_function}" _duplicate_index)
    if(NOT _duplicate_index EQUAL -1)
        message(FATAL_ERROR "CoreLogic -functions returned duplicate '${_function}'")
    endif()
    list(APPEND _all_functions "${_function}")

    list(FIND _heavy_function_names "${_function}" _heavy_index)
    if(_heavy_index EQUAL -1)
        list(APPEND _normal_functions "${_function}")
    else()
        list(APPEND _heavy_functions "${_function}")
    endif()
endforeach()

foreach(_required_heavy IN LISTS _heavy_function_names)
    list(FIND _all_functions "${_required_heavy}" _required_index)
    if(_required_index EQUAL -1)
        message(FATAL_ERROR "Missing expected CoreLogic soak '${_required_heavy}'")
    endif()
endforeach()

list(LENGTH _all_functions _all_count)
list(LENGTH _normal_functions _normal_count)
list(LENGTH _heavy_functions _heavy_count)
if(_all_count EQUAL 0 OR _normal_count EQUAL 0 OR _heavy_count EQUAL 0)
    message(FATAL_ERROR
        "CoreLogic partition inventory is empty (all=${_all_count}, "
        "normal=${_normal_count}, heavy=${_heavy_count})")
endif()
math(EXPR _partition_total "${_normal_count} + ${_heavy_count}")
if(NOT _partition_total EQUAL _all_count)
    message(FATAL_ERROR
        "CoreLogic partition inventory is not disjoint/complete "
        "(all=${_all_count}, normal=${_normal_count}, heavy=${_heavy_count})")
endif()

file(MAKE_DIRECTORY "${CORE_TEST_OUTPUT_BASENAME}.d")
file(WRITE "${CORE_TEST_OUTPUT_BASENAME}.d/all-functions.txt"
    "${_all_functions}\n")
file(WRITE "${CORE_TEST_OUTPUT_BASENAME}.d/normal-functions.txt"
    "${_normal_functions}\n")
file(WRITE "${CORE_TEST_OUTPUT_BASENAME}.d/heavy-functions.txt"
    "${_heavy_functions}\n")

if(DEFINED CORE_TEST_LIST_ONLY AND CORE_TEST_LIST_ONLY)
    message(STATUS
        "CoreLogic inventory: all=${_all_count}, normal=${_normal_count}, "
        "heavy=${_heavy_count}")
    return()
endif()

if(CORE_TEST_PARTITION STREQUAL "normal")
    set(_selected_functions ${_normal_functions})
else()
    set(_selected_functions ${_heavy_functions})
endif()

set(_native_output "${CORE_TEST_OUTPUT_BASENAME}.txt")
set(_junit_output "${CORE_TEST_OUTPUT_BASENAME}.junit.xml")
execute_process(
    COMMAND "${CORE_TEST_EXE}"
        # The full partition intentionally exercises thousands of bounded
        # scan/publication events. Keep diagnostic assertions and failure
        # evidence visible beyond QtTest's small default message budget.
        -maxwarnings 100000
        -o "${_native_output},txt"
        -o "${_junit_output},junitxml"
        ${_selected_functions}
    TIMEOUT ${CORE_TEST_TIMEOUT_SECONDS}
    RESULT_VARIABLE _test_result)
if("${_test_result}" MATCHES "[Tt]imeout")
    message(FATAL_ERROR
        "CoreLogic ${CORE_TEST_PARTITION} partition exceeded its ${CORE_TEST_TIMEOUT_SECONDS}s "
        "execution timeout (${_test_result}); see ${_native_output} and ${_junit_output}")
elseif(NOT "${_test_result}" STREQUAL "0")
    message(FATAL_ERROR
        "CoreLogic ${CORE_TEST_PARTITION} partition failed (${_test_result}); "
        "see ${_native_output} and ${_junit_output}")
endif()

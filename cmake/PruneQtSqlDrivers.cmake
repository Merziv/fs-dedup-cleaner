if(NOT DEFINED config OR NOT DEFINED deployment_root)
  message(FATAL_ERROR "config and deployment_root are required")
endif()

set(_sql_driver_directory "${deployment_root}/sqldrivers")
if(NOT IS_DIRECTORY "${_sql_driver_directory}")
  return()
endif()

foreach(_driver IN ITEMS qsqlibase qsqlmimer qsqloci qsqlodbc qsqlpsql)
  file(REMOVE
       "${_sql_driver_directory}/${_driver}.dll"
       "${_sql_driver_directory}/${_driver}d.dll")
endforeach()

if(config STREQUAL "Debug")
  set(_expected_sqlite_driver "qsqlited.dll")
  file(REMOVE "${_sql_driver_directory}/qsqlite.dll")
else()
  set(_expected_sqlite_driver "qsqlite.dll")
  file(REMOVE "${_sql_driver_directory}/qsqlited.dll")
endif()

file(GLOB _remaining_sql_drivers "${_sql_driver_directory}/*.dll")
foreach(_driver IN LISTS _remaining_sql_drivers)
  get_filename_component(_driver_name "${_driver}" NAME)
  if(NOT _driver_name STREQUAL _expected_sqlite_driver)
    message(FATAL_ERROR "Unexpected deployed SQL driver: ${_driver}")
  endif()
endforeach()

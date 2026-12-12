execute_process(COMMAND "${GIT}" rev-parse HEAD WORKING_DIRECTORY "${SOURCE_ROOT}"
    RESULT_VARIABLE head_result OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND "${GIT}" status --porcelain --untracked-files=all -- native
    WORKING_DIRECTORY "${SOURCE_ROOT}" RESULT_VARIABLE status_result
    OUTPUT_VARIABLE changes OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT head_result EQUAL 0 OR NOT status_result EQUAL 0 OR NOT head STREQUAL REVISION OR changes)
    message(FATAL_ERROR "Build the release DLL from the selected clean native source commit.\n${changes}")
endif()

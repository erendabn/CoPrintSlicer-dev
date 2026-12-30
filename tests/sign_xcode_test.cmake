# Ad-hoc sign a local Xcode test Mach-O. Nested python is moved out of the
# bundle for the duration of codesign, then restored.
if (EXISTS "${HOLD_DIR}" AND NOT EXISTS "${TEST_DIR}/python")
    file(RENAME "${HOLD_DIR}" "${TEST_DIR}/python")
endif()

set(_moved_python FALSE)
if (EXISTS "${TEST_DIR}/python")
    if (EXISTS "${HOLD_DIR}")
        file(REMOVE_RECURSE "${HOLD_DIR}")
    endif()
    file(RENAME "${TEST_DIR}/python" "${HOLD_DIR}")
    set(_moved_python TRUE)
endif()

execute_process(
    COMMAND /usr/bin/codesign --force --sign - --timestamp=none "${TEST_BIN}"
    RESULT_VARIABLE _sign_result
    OUTPUT_VARIABLE _sign_out
    ERROR_VARIABLE _sign_err
)

if (_moved_python)
    if (EXISTS "${TEST_DIR}/python")
        file(REMOVE_RECURSE "${TEST_DIR}/python")
    endif()
    file(RENAME "${HOLD_DIR}" "${TEST_DIR}/python")
endif()

if (_sign_out)
    message("${_sign_out}")
endif()
if (_sign_err)
    message("${_sign_err}")
endif()
if (NOT _sign_result EQUAL 0)
    message(FATAL_ERROR "Ad-hoc codesign failed for ${TEST_BIN} (${_sign_result})")
endif()

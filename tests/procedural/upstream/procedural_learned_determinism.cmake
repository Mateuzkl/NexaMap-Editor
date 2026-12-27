# SPDX-License-Identifier: GPL-3.0-or-later
execute_process(COMMAND "${PROBE}" --write-determinism-profile "${PROFILE}" COMMAND_ERROR_IS_FATAL ANY)
file(SHA256 "${PROFILE}" before)
foreach(run IN ITEMS first second)
    execute_process(COMMAND "${PROBE}" --fingerprint "${PROFILE}"
        OUTPUT_VARIABLE ${run} OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
endforeach()
file(SHA256 "${PROFILE}" after)
if(NOT first MATCHES "^[0-9]+$" OR NOT first STREQUAL second OR NOT before STREQUAL after)
    message(FATAL_ERROR "Learned-profile determinism failed: first hash '${first}', second hash '${second}', profile ${before} -> ${after}")
endif()
message("I77_LEARNED_PROCESS_DETERMINISM_PASS ${first}")

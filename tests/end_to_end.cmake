# End-to-end test: run a profiler test, parse its trace, check Trace.prv.
#
# cmake -DPROFILER=<tests_profiler.x> -DPARSER=<Parser.x> -DWORKDIR=<dir> -P end_to_end.cmake

cmake_minimum_required(VERSION 3.10)

file(REMOVE_RECURSE "${WORKDIR}")
file(MAKE_DIRECTORY "${WORKDIR}")

execute_process(COMMAND "${PROFILER}" test_update_runtime_value
                WORKING_DIRECTORY "${WORKDIR}" RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "Profiler test failed: ${result}")
endif()

file(GLOB traceDir "${WORKDIR}/TRACEDIR_*")
list(LENGTH traceDir count)
if(NOT count EQUAL 1)
    message(FATAL_ERROR "Expected one trace directory, found ${count}")
endif()

execute_process(COMMAND "${PARSER}" "${traceDir}" RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "Parser failed: ${result}")
endif()

file(STRINGS "${traceDir}/Trace.pcf" pcf)
file(STRINGS "${traceDir}/Trace.prv" prv)

# The values of the event whose name matches NAME_REGEX must be EXPECTED, in order.
function(check_event nameRegex expected)
    set(id "")
    foreach(line IN LISTS pcf)
        if(line MATCHES "^0 ([0-9]+) ${nameRegex}")
            set(id "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(id STREQUAL "")
        message(FATAL_ERROR "Event '${nameRegex}' not found in Trace.pcf")
    endif()

    set(values "")
    foreach(line IN LISTS prv)
        # 2:cpu:appl:task:thread:time:event:value
        if(line MATCHES "^2:[0-9]+:1:1:[0-9]+:[0-9]+:${id}:([0-9]+)$")
            list(APPEND values "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(NOT "${values}" STREQUAL "${expected}")
        message(FATAL_ERROR
            "Event '${nameRegex}' (id ${id}): expected values '${expected}', found '${values}'")
    endif()
endfunction()

list(GET prv 0 header)
if(NOT header MATCHES "^#Paraver \\(.+\\):[0-9]+_ns:1\\([0-9]+\\):1:1\\(1:1\\)$")
    message(FATAL_ERROR "Unexpected Paraver header: ${header}")
endif()

check_event("ThreadRunning$" "1;0")
check_event("runtime_scope$" "1;10;11;12;0")
check_event(".*test_update_runtime_value" "1;20;21;22;0")

if(NOT "10 runtime_scope:step" IN_LIST pcf)
    message(FATAL_ERROR "Value name 'step' not found in Trace.pcf")
endif()

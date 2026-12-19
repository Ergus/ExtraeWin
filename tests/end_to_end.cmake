# End-to-end test: run profiler tests, parse their traces, check Trace.prv.
#
# cmake -DPROFILER=<tests_profiler.x> -DPARSER=<Parser.x> -DWORKDIR=<dir> -P end_to_end.cmake

cmake_minimum_required(VERSION 3.10)

# Run TEST under the profiler and parse its trace.
# Sets pcf and prv in the caller: the lines of Trace.pcf and Trace.prv.
function(make_trace test)
    set(dir "${WORKDIR}/${test}")
    file(REMOVE_RECURSE "${dir}")
    file(MAKE_DIRECTORY "${dir}")

    execute_process(COMMAND "${PROFILER}" ${test}
                    WORKING_DIRECTORY "${dir}" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Profiler test ${test} failed: ${result}")
    endif()

    file(GLOB traceDir "${dir}/TRACEDIR_*")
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

    list(GET prv 0 header)
    if(NOT header MATCHES "^#Paraver \\(.+\\):[0-9]+_ns:1\\([0-9]+\\):1:1\\(1:1\\)$")
        message(FATAL_ERROR "Unexpected Paraver header: ${header}")
    endif()

    set(pcf "${pcf}" PARENT_SCOPE)
    set(prv "${prv}" PARENT_SCOPE)
endfunction()

# Sets records in the caller: the Trace.prv lines of the event whose name
# matches NAME_REGEX.  Record format: 2:cpu:appl:task:thread:time:event:value
function(event_records nameRegex)
    set(id "")
    foreach(line IN LISTS pcf)
        if(line MATCHES "^0 ([0-9]+) ${nameRegex}")
            set(id "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(id STREQUAL "")
        message(FATAL_ERROR "Event '${nameRegex}' not found in Trace.pcf")
    endif()

    set(records "${prv}")
    list(FILTER records INCLUDE REGEX "^2:[0-9]+:1:1:[0-9]+:[0-9]+:${id}:[0-9]+$")
    set(records "${records}" PARENT_SCOPE)
endfunction()

# The values of the event must be EXPECTED, in order.
function(check_values nameRegex expected)
    event_records("${nameRegex}")
    set(values "")
    foreach(record IN LISTS records)
        string(REGEX REPLACE "^.*:" "" value "${record}")
        list(APPEND values "${value}")
    endforeach()
    if(NOT "${values}" STREQUAL "${expected}")
        message(FATAL_ERROR
            "Event '${nameRegex}': expected values '${expected}', found '${values}'")
    endif()
endfunction()

# The event must have EXPECTED records.
function(check_count nameRegex expected)
    event_records("${nameRegex}")
    list(LENGTH records count)
    if(NOT count EQUAL expected)
        message(FATAL_ERROR
            "Event '${nameRegex}': expected ${expected} records, found ${count}")
    endif()
endfunction()

# Values, including the runtime values of the update macros.
make_trace(test_update_runtime_value)
check_values("ThreadRunning$" "1;0")
check_values("runtime_scope$" "1;10;11;12;0")
check_values(".*test_update_runtime_value" "1;20;21;22;0")
if(NOT "10 runtime_scope:step" IN_LIST pcf)
    message(FATAL_ERROR "Value name 'step' not found in Trace.pcf")
endif()

# A buffer flushed in the middle of the run: no event lost or repeated.
make_trace(test_buffer_flush)
check_values("ThreadRunning$" "1;0")
check_count("flush_scope$" 80000)
check_values("ProfilerFlush$" "1;0")   # one buffer filled: one marked flush

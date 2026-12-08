if(NOT DEFINED PROGRAM)
    message(FATAL_ERROR "Pass the warehouse executable as PROGRAM")
endif()
execute_process(
    COMMAND "${PROGRAM}" --demo --seed 6
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE errors
    TIMEOUT 20
)
if(NOT status STREQUAL "0")
    message(FATAL_ERROR "Demo exited with ${status}\n${output}\n${errors}")
endif()
foreach(expected IN ITEMS
    "heavy accepted=39 storage=0 packing=0 sent=39"
    "orders_completed=1"
    "departed=1"
    "shipping_requeues=1"
    "balance=ok"
)
    string(FIND "${output}" "${expected}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "Missing '${expected}'\n${output}")
    endif()
endforeach()

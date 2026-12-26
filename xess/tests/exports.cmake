# Fails when a shared object with the host inside gives any of it away to the game's process.
execute_process(COMMAND ${NM} -D --defined-only ${LAYER} OUTPUT_VARIABLE symbols COMMAND_ERROR_IS_FATAL ANY)
string(REGEX MATCHALL "[^\n]*(sotr|xess|MSABI|_Cxx|Rtl)[^\n]*" found "${symbols}")
if(found)
    message(FATAL_ERROR "exported: ${found}")
endif()

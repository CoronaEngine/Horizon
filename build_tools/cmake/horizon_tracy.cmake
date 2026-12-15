include_guard(GLOBAL)

if(NOT HORIZON_ENABLE_TRACY)
    return()
endif()

if(NOT TARGET Tracy::TracyClient)
    message(FATAL_ERROR "Tracy is enabled, but Tracy::TracyClient is not available")
endif()

include_guard(GLOBAL)

if(HORIZON_BUILD_OCARINA)
    _horizon_alias_target(horizon::stb stb::stb)
    _horizon_alias_target(horizon::tinyexr tinyexr::tinyexr)
endif()

include_guard(GLOBAL)

find_package(SDL3 CONFIG REQUIRED)
_horizon_alias_target(horizon::sdl SDL3::SDL3)

find_package(tinyobjloader CONFIG REQUIRED)
_horizon_alias_target(horizon::tinyobjloader tinyobjloader::tinyobjloader)

find_package(glm CONFIG REQUIRED)
_horizon_alias_target(horizon::glm glm::glm)

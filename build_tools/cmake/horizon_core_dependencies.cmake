include_guard(GLOBAL)

_horizon_require_target(quill::quill "in-tree third_party/quill")
_horizon_alias_target(horizon::fmt fmt::fmt)

if(HORIZON_BUILD_OCARINA)
    _horizon_alias_target(horizon::xxhash xxHash::xxhash)
endif()

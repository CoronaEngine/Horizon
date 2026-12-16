include_guard(GLOBAL)

_horizon_alias_target(horizon::ktm ktm::ktm)
_horizon_alias_target(horizon::pfr pfr::pfr)
_horizon_alias_target(horizon::spirv_tools_link SPIRV-Tools-link)
_horizon_alias_target(horizon::vulkan_headers Vulkan::Headers)
_horizon_require_target(Vulkan::Loader "in-tree third_party/vulkan-loader")
_horizon_alias_target(horizon::volk volk::volk)
_horizon_alias_target(horizon::vma GPUOpen::VulkanMemoryAllocator)

include("${CMAKE_CURRENT_LIST_DIR}/horizon_vulkan.cmake")

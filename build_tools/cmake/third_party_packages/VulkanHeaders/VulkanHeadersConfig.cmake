# Compatibility package config for the in-tree third_party/vulkan-headers.
if(NOT TARGET Vulkan::Headers)
    message(FATAL_ERROR "[3rdparty] Vulkan::Headers must be created before VulkanHeaders is found")
endif()
set(VulkanHeaders_VERSION "1.4.350")

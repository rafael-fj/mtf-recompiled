#pragma once
#include <vulkan/vulkan.h>
/* Shadow viewport clip-space remap. Non-vertex modules and vertex shaders
 * choosing their own viewport/layer are left untouched. */
#define VP_PROBE_BYTES 16
#define VP_PROBE_ARRAY_BYTES 80
extern int mtf_viewport_probe_enabled;
static const VkPushConstantRange mtf_viewport_probe_range = {
    VK_SHADER_STAGE_VERTEX_BIT, 0, VP_PROBE_BYTES
};
static const VkPushConstantRange mtf_viewport_array_range = {
    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT, 0, VP_PROBE_ARRAY_BYTES
};
static inline const VkPushConstantRange *mtf_viewport_range(void) {
    return mtf_viewport_probe_enabled == 2 ? &mtf_viewport_array_range : &mtf_viewport_probe_range;
}

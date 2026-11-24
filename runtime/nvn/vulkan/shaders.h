// Shader compilation and reflection for the Vulkan backend (shaders.c).
#pragma once
#include <stddef.h>

#include "vk.h"

typedef struct { uint32_t set, binding; VkDescriptorType type; } VkBindingInfo;

void vk_shaders_init(void);
void vk_shader_cache_ensure_dirs(void);  // (cache/spirv exists: from BOTWRecomp b4e80e7)
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords);  // malloc'd, NULL on error
uint32_t *vk_glsl_to_spirv_h(const char *src, int stage, const char *name, size_t *nwords, uint64_t *hash_out);
uint32_t *vk_spirv_cache_load(uint64_t h, size_t *nwords);
#define vk_glsl_to_spirv_ex vk_glsl_to_spirv_h
#define vk_spirv_load_cached vk_spirv_cache_load
VkShaderModule vk_module(const uint32_t *spv, size_t nwords);
// Descriptor bindings declared by a SPIR-V module.
int vk_reflect(const uint32_t *spv, size_t nwords, VkBindingInfo *out, int max);
VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages);

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <volk.h>

#include <cstdint>

#include "vulkan/vulkan_compute_pipeline_cache.hpp"

namespace alcedo::vulkan::texture_kernels {

inline constexpr std::uint32_t kGroupEdge          = 8;
inline constexpr std::uint32_t kSharedBytes        = 3 * 36 * 36 * sizeof(float);
inline constexpr std::uint32_t kSourceBinding      = 0;
inline constexpr std::uint32_t kDestinationBinding = 1;
inline constexpr std::uint32_t kMaskBinding        = 2;

/// Scalar push constant layout of texture_adjust_rgba32f.
struct TexturePushConstants {
  VkDeviceAddress source;
  VkDeviceAddress destination;
  std::uint32_t   width;
  std::uint32_t   height;
  float           scale_x;
  float           scale_y;
  float           amount;
  int             transfer;
  float           luma_r;
  float           luma_g;
  float           luma_b;
  float           reference_white_scale;
  float           grade_mix;
  std::uint32_t   has_mask;
};
static_assert(sizeof(TexturePushConstants) == 64);

[[nodiscard]] inline auto AdjustDescriptor() -> VulkanKernelDescriptor {
  return {"texture_adjust_rgba32f",
          {{kSourceBinding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
           {kDestinationBinding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
           {kMaskBinding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}},
          sizeof(TexturePushConstants),
          {}};
}

}  // namespace alcedo::vulkan::texture_kernels

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include "color/color_encoding_catalog.hpp"
#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/operators/utils/color_utils.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace alcedo {

/// Output encoding of the already rendered display pixels.
struct TextureDisplayEncoding {
  color::ColorGamutId gamut;
  ColorUtils::EOTF    transfer;
};

/**
 * @brief Records a display-referred Texture pass in the current Vulkan render.
 *
 * @param amount Signed unit amount in [-1, 1].
 * @return True when the destination is written. At zero the source remains the output.
 * @throws std::invalid_argument For invalid amount, encoding, extent or aliasing bindings.
 * @throws std::runtime_error Or VulkanError if recording fails.
 */
auto RecordVulkanTexture(VulkanRenderDevice& device, const FrameSceneBinding& source,
                         const FrameSceneBinding& destination, float amount,
                         const ResolvedRenderGeometry& geometry, TextureDisplayEncoding encoding)
    -> bool;

}  // namespace alcedo

#endif  // HAVE_VULKAN

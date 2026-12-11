//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#ifdef HAVE_VULKAN

#include "edit/runtime/vulkan/vulkan_texture_pass.hpp"

#include <array>
#include <cmath>
#include <stdexcept>

#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "edit/runtime/vulkan/vulkan_scene_view.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_texture_kernels.hpp"

namespace alcedo {

auto RecordVulkanTexture(VulkanRenderDevice& device, const FrameSceneBinding& source,
                         const FrameSceneBinding& destination, float amount,
                         const ResolvedRenderGeometry& geometry, TextureDisplayEncoding encoding,
                         float mix, const GraphValueId* mask) -> bool {
  namespace kernels = vulkan::texture_kernels;
  if (!std::isfinite(amount) || std::abs(amount) > 1.0f) {
    throw std::invalid_argument("Texture: amount must be finite and within [-1, 1]");
  }
  if (!std::isfinite(mix) || mix < 0.0f || mix > 1.0f) {
    throw std::invalid_argument("Texture: Mix must be finite and within [0, 1]");
  }
  if (amount == 0.0f) {
    return false;
  }
  if (!device.Workspace().IsRendering()) {
    throw std::runtime_error("Texture: BeginRender has not been called");
  }

  const auto src    = VulkanBindScene(device, source);
  const auto dst    = VulkanBindScene(device, destination);
  const auto extent = geometry.render_extent;
  if (extent.Empty() || src.width != extent.width || src.height != extent.height ||
      dst.width != extent.width || dst.height != extent.height) {
    throw std::invalid_argument("Texture: source and destination must have the render size");
  }
  if (src.IsBuffer() ? src.buffer == dst.buffer : src.image == dst.image) {
    throw std::invalid_argument("Texture: source and destination must be distinct");
  }

  const auto transfer = static_cast<int>(encoding.transfer);
  if (transfer < CE_TF_LINEAR || transfer > CE_TF_SRGB) {
    throw std::invalid_argument("Texture: unsupported display transfer function");
  }
  const auto light = color::RgbToXyzMatrix(encoding.gamut);
  const auto limit =
      vulkan::VulkanContext::Instance().Capabilities().limits.maxComputeSharedMemorySize;
  if (limit < kernels::kSharedBytes) {
    throw std::runtime_error("Texture: insufficient Vulkan workgroup memory");
  }
  float white_scale = 1.0f;
  if (transfer == CE_TF_ST2084) {
    white_scale = CE_PQ_PEAK_NITS / ColorUtils::ref_lum;
  } else if (transfer == CE_TF_HLG) {
    white_scale = ColorUtils::kHlgReferenceDisplayPeakNits / ColorUtils::ref_lum;
  }

  auto&       backend  = device.Workspace().Device();
  const auto& coverage = mask != nullptr ? VulkanRequireSceneMask(device, *mask, extent.width,
                                                                  extent.height, "Texture")
                                         : backend.DummyStorageImage(TextureFormat::R8);
  const kernels::TexturePushConstants push{src.buffer,
                                           dst.buffer,
                                           extent.width,
                                           extent.height,
                                           RenderAxisScale(geometry, true),
                                           RenderAxisScale(geometry, false),
                                           amount,
                                           transfer,
                                           static_cast<float>(light[3]),
                                           static_cast<float>(light[4]),
                                           static_cast<float>(light[5]),
                                           white_scale,
                                           mix,
                                           mask != nullptr ? 1U : 0U};
  static const auto                   kernel = kernels::AdjustDescriptor();
  const std::array                    images{
      VulkanImageBinding{kernels::kSourceBinding, VulkanSceneImageBinding(backend, src)},
      VulkanImageBinding{kernels::kDestinationBinding, VulkanSceneImageBinding(backend, dst)},
      VulkanImageBinding{kernels::kMaskBinding, &coverage},
  };
  RecordKernelDispatch(
      backend, device.CommandContext(), kernel, images, PushConstantBytes(push),
      WorkgroupsCovering(extent.width, extent.height, kernels::kGroupEdge, kernels::kGroupEdge));
  return true;
}

}  // namespace alcedo

#endif  // HAVE_VULKAN

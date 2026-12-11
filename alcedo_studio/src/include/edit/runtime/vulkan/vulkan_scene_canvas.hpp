//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include <algorithm>
#include <cstdint>

#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/runtime/diffusion_filter_plan.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace alcedo {

/// The full-frame pixel density a canvas must represent at the requested sampling grid.
[[nodiscard]] inline auto SceneCanvasSourceDetail(const ExecutionPlan& plan) -> std::uint32_t {
  const auto extent =
      plan.canvas_geometry ? plan.canvas_geometry->render_extent : plan.geometry.render_extent;
  const auto edge = (std::max)(extent.width, extent.height);
  return DiffusionScatterRequiredDetail(plan.canvas_geometry || CoversFullEditSpace(plan.geometry),
                                        edge);
}

/// Read a matching canvas from this recording or the workspace's published cache.
[[nodiscard]] inline auto BindVulkanSceneCanvas(VulkanRenderDevice&  device,
                                                const ExecutionPlan& plan, const GraphValueId& id,
                                                ImageExtent extent)
    -> ResourceLease<VulkanBackend>* {
  auto&       workspace      = device.Workspace();
  const auto& invalidation   = workspace.ResultInvalidation();
  const auto  revision       = invalidation.RequiredRevision(id);
  const auto  representation = invalidation.MakeImageRepresentation(
      id, extent, TextureFormat::Rgba32f, SceneCanvasSourceDetail(plan));
  if (auto* recorded = workspace.Images().FindRecordedResult(
          id, revision, representation, device.CommandContext().SubmissionId())) {
    return recorded;
  }
  if (workspace.PersistsResult(id)) {
    return workspace.Images().BindValidResult(id, revision, representation,
                                              workspace.Device().CompletedSubmission());
  }
  return nullptr;
}

}  // namespace alcedo

#endif  // HAVE_VULKAN

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace alcedo {

/**
 * @brief Decode ACEScc AP1 when needed, then apply the diffusion filter (phase
 *        VK12): the Vulkan form of `ExecuteOpenClDiffusionFilter`.
 *
 * Writes the scene-work member that @ref DestinationWorkMember selects for @p scene. With strength
 * 0 the pass only decodes. A Dehaze request brings a linear input, so the pass omits the decode.
 * With a positive strength a render that covers the full edit space
 * builds the scatter image on the canvas of @ref DiffusionCanvasExtent and publishes it as
 * @ref DiffusionScatterId. A viewport with bound canvas geometry requires that scatter and
 * samples it at each pixel's reference position. @p prepare_canvas records the scatter on the
 * complete edit grid even when results are submission-local. Standalone callers without bound
 * canvas geometry can supply a scene directly. Temporary pyramid levels return to the pool
 * after recording, and this pass submits nothing.
 * @return The scene-work binding that holds linear AP1.
 * @throws std::runtime_error when rendering has not begun, the DRT node is missing, the scene-work
 *         member has another extent than @p scene, or a dispatch fails; nothing is dispatched for
 *         the first three.
 */
[[nodiscard]] auto ExecuteVulkanDiffusionFilter(VulkanRenderDevice&      device,
                                                const ExecutionPlan&     plan,
                                                const PipelineDocument&  document,
                                                const FrameSceneBinding& scene,
                                                bool prepare_canvas = false) -> FrameSceneBinding;

/// True when Diffusion is disabled or its whole-image scatter is already available.
[[nodiscard]] auto HasVulkanDiffusionCanvas(VulkanRenderDevice& device, const ExecutionPlan& plan,
                                            const DrtNodeModel& drt) -> bool;

/// Decode ACEScc into the free linear AP1 work member on the open Vulkan recording.
[[nodiscard]] auto DecodeVulkanSceneToLinear(VulkanRenderDevice&      device,
                                             const FrameSceneBinding& scene) -> FrameSceneBinding;

}  // namespace alcedo

#endif  // HAVE_VULKAN

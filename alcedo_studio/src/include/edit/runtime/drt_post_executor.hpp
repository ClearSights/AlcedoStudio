//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/runtime/adjustment_runtime.hpp"
#include "edit/runtime/drt/drt_output_resolver.hpp"
#include "edit/runtime/drt_post_film_grain.hpp"
#include "edit/runtime/drt_post_schedule.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/film_grain_plan.hpp"
#include "edit/runtime/film_print_plan.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/neighbor_executor.hpp"
#include "edit/runtime/parameter_binding.hpp"
#include "gpu/transient_allocation_policy.hpp"

namespace alcedo {

/**
 * @brief Shared DRT/Post encode outcome used by CUDA, OpenCL, and Metal wrappers.
 */
struct DrtPostExecutionResult {
  GraphValueId         output{NodeId{"drt"}, PortId{"display"}};
  GraphValueId         display_post{NodeId{"drt"}, PortId{"display"}};
  std::uint32_t        post_neighborhood_count = 0;
  DrtPostDecisionTrace trace;
};

/**
 * @brief Common display transform followed by DRT/Post neighborhood processing.
 *
 * @tparam Ops Backend neighborhood starts, display bind/start, and native errors.
 *         Shared code owns skip, destinations, scratch lifetime, and display position.
 */
template <class Ops>
class DrtPostExecutor {
 public:
  using Device     = typename Ops::Device;
  using LutBinding = typename Ops::LutBinding;

  /**
   * @brief Apply the display transform, then enabled display-referred neighborhood writes.
   *
   * The last write is always the existing display output. Intermediate Post writes use
   * the free scene-work member. Parameter slots are uploaded before any GPU start.
   * A failed dispatch throws after Ops::CheckAfterEncode. A film print on a backend with no film
   * print kernels throws before any GPU start; an encoding that the film print does not support
   * reports its own error first. On a backend with these kernels, Ops::DispatchFilmPrint replaces
   * the display parameter bind and the display transform dispatch, and it receives the colour
   * temperature of the RAW decode of @p document for scene light As Shot. The Film Grain write
   * runs Ops::DispatchFilmGrain with the grain plan of this render; the other writes run the
   * neighborhood kernels. The film print skips the Film Grain write, and Ops::DispatchFilmPrint
   * receives the stored strength of Film Grain (0 when it is disabled) for the grain of its
   * negative (decision U4). A backend with `Ops::kImplementsAldrt` false throws
   * `<prefix>: ALDRT is not implemented on <Ops::kBackendName>.` before any GPU start when the
   * display transform of @p document is ALDRT (method ALDRT, and the Negative Scan form of the film
   * print); no other method is substituted. The linear AP1 test output of Negative Scan
   * (`ExecutionPlan::film_scan_linear_output`) reads no display transform and runs.
   */
  static auto Execute(Device& device, const ExecutionPlan& plan, const PipelineDocument& document,
                      const FrameSceneBinding& scene, const GraphValueId& display_output)
      -> DrtPostExecutionResult {
    auto& workspace = device.Workspace();
    if (!workspace.IsRendering()) {
      throw std::runtime_error(std::string{Ops::kErrorPrefix} + ": BeginRender has not been called");
    }
    const auto* drt = document.Drt();
    if (drt == nullptr) {
      throw std::runtime_error(std::string{Ops::kErrorPrefix} + ": missing DRT endpoint");
    }
    if constexpr (!Ops::kImplementsAldrt) {
      // The linear AP1 of Negative Scan (the test output ExecutionPlan::film_scan_linear_output)
      // ends before the display transform, so it reads no ALDRT; the scan stages run.
      const bool scan_linear_output =
          plan.film_scan_linear_output && drt->Params().Method() == DrtMethod::FilmPrint;
      if (!scan_linear_output && DrtOutputResolver::ResolveNodeMethod(*drt, Ops::kErrorPrefix) ==
                                     ColorUtils::ODTMethod::ALDRT) {
        throw std::runtime_error(std::string{Ops::kErrorPrefix} + ": ALDRT is not implemented on " +
                                 Ops::kBackendName + ".");
      }
    }
    const auto method = drt->Params().Method();
    if constexpr (!Ops::kImplementsFilmPrint) {
      if (method == DrtMethod::FilmPrint) {
        (void)DrtOutputResolver::ResolveNode(*drt, plan.output_color_override, Ops::kErrorPrefix);
        throw std::runtime_error(std::string{Ops::kErrorPrefix} +
                                 ": the film print is not implemented on this backend");
      }
    }
    const auto width  = Ops::BindingWidth(device, scene);
    const auto height = Ops::BindingHeight(device, scene);

    struct PostWork {
      NeighborWork                    command;
      const BoundGradePostAdjustment* local = nullptr;
    };
    std::vector<PostWork> works;
    const auto post_count = plan.drt.post_adjustments.size() + plan.grade_post_adjustments.size();
    works.reserve(post_count);
    std::vector<std::uint32_t> command_offsets;
    command_offsets.reserve(post_count);
    auto                         next_local = plan.grade_post_adjustments.begin();
    const bool                   film_print   = method == DrtMethod::FilmPrint;
    const bool                   linear_scan  = film_print && plan.film_scan_linear_output;
    const auto                   append_local = [&](AdjustmentBehavior behavior) {
      while (next_local != plan.grade_post_adjustments.end() &&
             next_local->params.behavior == static_cast<std::uint32_t>(behavior)) {
        if (behavior != AdjustmentBehavior::Texture || !linear_scan) {
          command_offsets.push_back(0);
          works.push_back(
              {{next_local->params, next_local->owner, 0, static_cast<std::uint32_t>(works.size())},
               &*next_local});
        }
        ++next_local;
      }
    };
    const bool has_global_texture = drt->FindAdjustmentByType(type_ids::Texture()) != nullptr;
    // The grain plan of the Film Grain write (Ops::DispatchFilmGrain).
    std::optional<FilmGrainPlan> film_grain;
    // The Film Grain strength of the negative of the film print; 0 with no enabled Film Grain.
    float                        film_print_grain = 0.0f;
    for (const auto& compiled : plan.drt.post_adjustments) {
      const auto* model = drt->FindAdjustment(compiled.instance_id);
      if (model == nullptr || model->Type() != compiled.type) {
        throw std::runtime_error(std::string{Ops::kErrorPrefix} +
                                 ": compiled DRT/Post adjustment no longer matches");
      }
      const auto behavior = TryResolveAdjustmentBehavior(compiled.type);
      if (!behavior.has_value() || !IsNeighborhoodBehavior(*behavior)) {
        throw std::runtime_error(std::string{Ops::kErrorPrefix} +
                                 ": DRT/Post adjustment is not a neighborhood operation");
      }
      if (*behavior == AdjustmentBehavior::Clarity && !has_global_texture) {
        append_local(AdjustmentBehavior::Texture);
      }
      if (*behavior == AdjustmentBehavior::Texture && linear_scan) {
        append_local(*behavior);
        continue;
      }
      const ParameterSlotKey key{drt->Id(), compiled.instance_id};
      Ops::RefreshNeighborhoodAdjustment(device, *model, key, *behavior);
      const auto neighbor = MakeGradeNeighborParams(*model, *behavior, plan.geometry);
      if (DrtPostNeighborhoodRuns(method, neighbor)) {
        if (*behavior == AdjustmentBehavior::FilmGrain) {
          film_grain = MakeDrtPostFilmGrainPlan(*drt, *model, plan.geometry);
        }
        const auto offset =
            workspace.Parameters().Contains(key) ? workspace.Parameters().Binding(key).offset : 0;
        command_offsets.push_back(offset);
        works.push_back({{neighbor, drt->Id(), offset, static_cast<std::uint32_t>(works.size())}});
      } else if (method == DrtMethod::FilmPrint && neighbor.enabled != 0U &&
                 *behavior == AdjustmentBehavior::FilmGrain) {
        film_print_grain = DrtFilmGrainStrength(*model);
      }
      // A neutral whole-image value still marks the insertion position for grade edits.
      append_local(*behavior);
    }

    if (next_local != plan.grade_post_adjustments.end()) {
      throw std::runtime_error(std::string{Ops::kErrorPrefix} + ": invalid grade post order");
    }
    if (!film_print) {
      Ops::BindDisplayParams(device, plan, *drt);
    }
    workspace.Parameters().UploadDirty(device.CommandContext());
    Ops::PrepareNeighborCommands(device, drt->Id(), command_offsets);

    DrtPostExecutionResult result;
    result.output                  = display_output;
    result.display_post            = display_output;
    result.post_neighborhood_count = static_cast<std::uint32_t>(works.size());
    result.trace                   = {works.empty(), works.size(), true};
    const bool exact_release =
        workspace.TransientBuffers().allocation_policy() == TransientAllocationPolicy::ExactRelease;

    const auto free_member =
        scene.IsWorkImage() ? PeerOf(scene.member) : SceneWorkMember::Member0;
    const auto sequence = DrtWriteSequence(works.size());
    auto MakeDest = [&](DrtWriteTarget target) -> FrameSceneBinding {
      if (target == DrtWriteTarget::Display) {
        return FrameSceneBinding::DisplayImage(display_output);
      }
      return FrameSceneBinding::WorkImage(free_member);
    };

    Ops::AcquireDisplayOutput(device, display_output, width, height);
    FrameSceneBinding current = scene;
    for (std::size_t index = 0; index < sequence.size(); ++index) {
      const auto dest = MakeDest(sequence[index]);
      if (index == 0) {
        if constexpr (Ops::kImplementsFilmPrint) {
          if (film_print) {
            Ops::DispatchFilmPrint(device, plan, *drt, FilmSceneRawWhite(document), current, dest,
                                   width, height, film_print_grain);
          } else {
            Ops::DispatchDisplayTransform(device, current, dest, drt->Id(), width, height);
          }
        } else {
          Ops::DispatchDisplayTransform(device, current, dest, drt->Id(), width, height);
        }
      } else {
        const auto& post     = works[index - 1];
        const auto& work     = post.command;
        const auto  behavior = static_cast<AdjustmentBehavior>(work.params.behavior);
        const auto* mask     = post.local && post.local->mask ? &*post.local->mask : nullptr;
        const float mix      = post.local ? post.local->mix : 1.0f;
        if (behavior == AdjustmentBehavior::Texture) {
          Ops::DispatchTexture(device, current, dest, work.params.amount, plan, *drt, mix, mask);
        } else if (behavior == AdjustmentBehavior::FilmGrain) {
          Ops::DispatchFilmGrain(device, current, dest, *film_grain,
                                 MakeDrtPostFilmGrainEncoding(*drt, plan, Ops::kErrorPrefix),
                                 plan.geometry, width, height);
        } else {
          const auto lut = Ops::NeighborLut(device);
          NeighborExecutor<Ops>::Execute(device, current, dest, current, lut, work, mix, mask,
                                         width, height);
        }
        if (exact_release && mask && post.local->last_mask_reader) {
          workspace.ReleaseConsumedImage(*mask);
        }
      }
      current = dest;
    }
    if (exact_release && linear_scan) {
      for (const auto& local : plan.grade_post_adjustments) {
        if (local.params.behavior == static_cast<std::uint32_t>(AdjustmentBehavior::Texture) &&
            local.last_mask_reader && local.mask) {
          workspace.ReleaseConsumedImage(*local.mask);
        }
      }
    }
    Ops::CheckAfterEncode(device);
    return result;
  }
};

}  // namespace alcedo

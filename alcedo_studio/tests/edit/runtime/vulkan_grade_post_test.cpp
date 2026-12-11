//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/neighbor_executor.hpp"
#include "edit/runtime/plan_executor.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/texture_pool.hpp"
#include "edit/runtime/vulkan/vulkan_neighbor_dispatch.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "io/image/export_color_profile_config.hpp"
#include "vulkan_mask_test_support.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace alcedo {
namespace {

using vulkan_mask_test::Compile;
using vulkan_mask_test::DownloadR8;
using vulkan_mask_test::MakeDocument;
using vulkan_pass_test::DownloadImage;

constexpr Extent2D kFrame{256, 160};
constexpr float    kTolerance = 2e-6f;

/// A soft edge with a weak upper half and strong lower half, plus a varying alpha channel.
auto               EdgeInput() -> PreparedRawInput {
  auto rgba = std::make_shared<std::vector<float>>(kFrame.width * kFrame.height * 4);
  for (std::uint32_t y = 0; y < kFrame.height; ++y) {
    for (std::uint32_t x = 0; x < kFrame.width; ++x) {
      const float contrast = y < kFrame.height / 2 ? 0.009f : 0.11f;
      const float distance = (static_cast<float>(x) - 127.5f) / 2.0f;
      const float value    = 0.15f + contrast * std::tanh(distance);
      const auto  i        = (y * kFrame.width + x) * 4;
      (*rgba)[i] = (*rgba)[i + 1] = (*rgba)[i + 2] = value;
      (*rgba)[i + 3] = 0.4f + 0.6f * static_cast<float>(y) / kFrame.height;
    }
  }
  HostImagePlane plane;
  plane.extent       = kFrame;
  plane.stride_bytes = kFrame.width * 4 * sizeof(float);
  plane.format       = HostPixelFormat::F32Rgba;
  plane.bytes        = {rgba, reinterpret_cast<const std::byte*>(rgba->data())};
  return RawInputLoader::FromDirectRgb(std::move(plane),
                                       gpu_dag_test::FullSensor(kFrame.width, kFrame.height));
}

/// Medium-scale detail in both axes and varying alpha, on a known full-frame grid.
auto TextureInput() -> PreparedRawInput {
  auto rgba = std::make_shared<std::vector<float>>(kFrame.width * kFrame.height * 4);
  for (std::uint32_t y = 0; y < kFrame.height; ++y) {
    for (std::uint32_t x = 0; x < kFrame.width; ++x) {
      const float a     = static_cast<float>(x) * std::numbers::pi_v<float> / 4.0f;
      const float b     = static_cast<float>(y) * std::numbers::pi_v<float> / 5.0f;
      const float level = 0.28f * std::exp2(0.15f * std::cos(a) + 0.09f * std::sin(b));
      const auto  i     = (y * kFrame.width + x) * 4;
      (*rgba)[i]        = level;
      (*rgba)[i + 1]    = 0.80f * level;
      (*rgba)[i + 2]    = 0.65f * level;
      (*rgba)[i + 3]    = 0.2f + 0.8f * static_cast<float>(y) / kFrame.height;
    }
  }
  HostImagePlane plane;
  plane.extent       = kFrame;
  plane.stride_bytes = kFrame.width * 4 * sizeof(float);
  plane.format       = HostPixelFormat::F32Rgba;
  plane.bytes        = {rgba, reinterpret_cast<const std::byte*>(rgba->data())};
  return RawInputLoader::FromDirectRgb(std::move(plane),
                                       gpu_dag_test::FullSensor(kFrame.width, kFrame.height));
}

void SetGradeTexture(ColorGradeNodeModel& grade, float amount) {
  grade.RestoreDetailAdjustment(type_ids::Texture(), {{"texture", amount}});
}

void AddGradient(ColorGradeNodeModel& grade, const char* id, float start = 0.0f, float end = 1.0f) {
  LinearGradientMaskSource gradient;
  gradient.origin_x            = 0.5f;
  gradient.normal_x            = 1.0f;
  gradient.normal_y            = 0.0f;
  gradient.transition_distance = 0.52f;
  gradient.start_value         = start;
  gradient.end_value           = end;
  grade.AddMask(grade_mask_test::MakeLinearGradientMask(MaskId{id}, gradient), grade.MaskCount());
}

void SetGradeSharpen(ColorGradeNodeModel& grade, float radius, float threshold) {
  grade.RestoreDetailAdjustment(type_ids::Sharpen(),
                                {{"amount", 100.0f}, {"radius", radius}, {"threshold", threshold}});
}

auto Render(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput& input,
            const PipelineDocument&   document,
            TransientAllocationPolicy policy = TransientAllocationPolicy::SessionPacked)
    -> std::vector<float> {
  const auto id = PlanExecutor<VulkanBackend>::Execute(
      device, plan, input, document, policy != TransientAllocationPolicy::ExactRelease, policy);
  device.WaitIdle();
  return DownloadImage(device, id);
}

/// Apply the two specified Sharpen operations to an already rendered display image.
auto ApplySharpenSequence(std::span<const float> base, const ResolvedRenderGeometry& geometry,
                          const SharpenModel& first, const SharpenModel& second)
    -> std::vector<float> {
  VulkanRenderDevice device;
  device.BeginRender();
  try {
    auto&                workspace = device.Workspace();
    const GraphValueId   source{NodeId{"display.input"}, PortId{"image"}};
    const GraphValueId   middle{NodeId{"display.middle"}, PortId{"image"}};
    const GraphValueId   final{NodeId{"display.final"}, PortId{"image"}};
    const TextureRequest extent{kFrame.width, kFrame.height, TextureFormat::Rgba32f};
    auto&                source_image = workspace.AcquireImageForWrite(source, extent).Texture();
    workspace.Device().UploadTexture2D(source_image, std::as_bytes(base), device.CommandContext());
    (void)workspace.AcquireImageForWrite(middle, extent);
    (void)workspace.AcquireImageForWrite(final, extent);
    const auto apply = [&](const GraphValueId& src, const GraphValueId& dst,
                           const SharpenModel& model) {
      NeighborWork work;
      work.owner       = dst.producer;
      work.params      = MakeGradeNeighborParams(model, AdjustmentBehavior::Sharpen, geometry);
      const auto input = FrameSceneBinding::CachedImage(src);
      NeighborExecutor<VulkanNeighborOps>::Execute(
          device, input, FrameSceneBinding::CachedImage(dst), input, workspace.Device().DummyLut(),
          work, 1.0f, nullptr, kFrame.width, kFrame.height);
    };
    apply(source, middle, first);
    apply(middle, final, second);
    device.EndRender();
    device.WaitIdle();
    return DownloadImage(device, final);
  } catch (...) {
    device.CancelRender();
    throw;
  }
}

/// Peak change on one row across the synthetic edge.
auto PeakChange(std::span<const float> before, std::span<const float> after, unsigned y,
                unsigned begin = 0, unsigned end = kFrame.width) -> float {
  float peak = 0.0f;
  for (auto x = begin; x < end; ++x) {
    const auto i = 4 * (y * kFrame.width + x);
    peak         = std::max(peak, std::abs(before[i] - after[i]));
  }
  return peak;
}

class VulkanGradePostTest : public vulkan_workspace_test::VulkanWorkspaceFixture {};

TEST_F(VulkanGradePostTest, ClarityBlendsZeroFractionalAndFullUnionCoverage) {
  auto  document = MakeDocument();
  auto& grade    = *document.PrimaryGrade();
  AddGradient(grade, "feather");
  const auto         input = EdgeInput();
  VulkanRenderDevice device;
  const auto         neutral = Render(device, Compile(document, input), input, document);
  auto&              global =
      dynamic_cast<ClarityModel&>(*document.Drt()->FindAdjustmentByType(type_ids::Clarity()));
  global.SetValue(65.0f);
  const auto full = Render(device, Compile(document, input), input, document);
  global.SetValue(0.0f);
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 65.0f}});
  const auto plan   = Compile(document, input);
  const auto masked = Render(device, plan, input, document);
  const auto codes  = DownloadR8(device, plan.FirstGrade()->mask_output);
  ASSERT_EQ(codes.size() * 4, masked.size());
  ASSERT_EQ(neutral.size(), masked.size());
  ASSERT_EQ(full.size(), masked.size());
  vulkan_pass_test::ExpectFiniteImage("masked Clarity", masked, kFrame.width, kFrame.height);
  EXPECT_GT(PeakChange(neutral, masked, 100), 1e-4f);
  std::size_t zeros = 0, fractional = 0, ones = 0;
  for (std::size_t p = 0; p < codes.size(); ++p) {
    zeros += codes[p] == 0;
    ones += codes[p] == 255;
    fractional += codes[p] != 0 && codes[p] != 255;
    const float mix = static_cast<float>(codes[p]) / 255.0f;
    for (std::size_t channel = 0; channel < 3; ++channel) {
      const auto i = p * 4 + channel;
      if (mix == 0.0f)
        EXPECT_EQ(masked[i], neutral[i]);
      else if (mix == 1.0f)
        EXPECT_EQ(masked[i], full[i]);
      else
        EXPECT_NEAR(masked[i], std::lerp(neutral[i], full[i], mix), kTolerance);
    }
    EXPECT_EQ(masked[p * 4 + 3], neutral[p * 4 + 3]);
  }
  EXPECT_GT(zeros, 0U);
  EXPECT_GT(ones, 0U);
  EXPECT_GT(fractional, 0U);
}

TEST_F(VulkanGradePostTest, FeatheredTextureBlendsItsSignedResult) {
  const auto input = TextureInput();
  for (const auto encoding : {
           ExportColorProfileConfig{ColorUtils::ColorSpace::REC709,
                                    ColorUtils::EOTF::SRGB_PIECEWISE, 100.0f},
           ExportColorProfileConfig{ColorUtils::ColorSpace::REC2020, ColorUtils::EOTF::ST2084,
                                    600.0f},
           ExportColorProfileConfig{ColorUtils::ColorSpace::REC2020, ColorUtils::EOTF::HLG,
                                    1000.0f},
       }) {
    SCOPED_TRACE(static_cast<int>(encoding.encoding_eotf));
    auto  document = MakeDocument();
    auto& grade    = *document.PrimaryGrade();
    AddGradient(grade, "texture-feather");
    VulkanRenderDevice device;
    const auto         compile = [&] {
      auto plan                  = Compile(document, input);
      plan.output_color_override = encoding;
      return plan;
    };

    for (const auto amount : {-85.0f, 85.0f}) {
      SCOPED_TRACE(amount);
      for (const float mix : {1.0f, 0.45f}) {
        SCOPED_TRACE(mix);
        // Grade Mix also changes the ordinary grade's output. Keep it fixed in all three renders.
        grade.SetMix(mix);
        SetGradeTexture(grade, 0.0f);
        const auto neutral = Render(device, compile(), input, document);
        document.Drt()->SetTextureAmount(amount);
        const auto full = Render(device, compile(), input, document);
        document.Drt()->RemoveTexture();
        ASSERT_GT(PeakChange(neutral, full, 80), 1e-4f);

        SetGradeTexture(grade, amount);
        const auto plan = compile();
        ASSERT_EQ(plan.grade_post_adjustments.size(), 1U);
        const auto masked = Render(device, plan, input, document);
        const auto codes  = DownloadR8(device, plan.FirstGrade()->mask_output);
        vulkan_pass_test::ExpectFiniteImage("masked Texture", masked, kFrame.width, kFrame.height);
        vulkan_pass_test::ExpectInRange("masked Texture", masked, 0.0f, 1.0f);
        ASSERT_EQ(neutral.size(), masked.size());
        ASSERT_EQ(full.size(), masked.size());
        ASSERT_EQ(codes.size() * 4, masked.size());
        std::size_t zero            = 0;
        std::size_t one             = 0;
        std::size_t visible_feather = 0;
        for (std::size_t p = 0; p < codes.size(); ++p) {
          const float coverage = mix * (static_cast<float>(codes[p]) / 255.0f);
          zero += codes[p] == 0;
          one += codes[p] == 255;
          for (std::size_t c = 0; c < 3; ++c) {
            const std::size_t i = 4 * p + c;
            if (coverage == 0.0f) {
              ASSERT_EQ(masked[i], neutral[i]) << i;
            } else if (coverage == 1.0f) {
              ASSERT_EQ(masked[i], full[i]) << i;
            } else {
              ASSERT_NEAR(masked[i], std::lerp(neutral[i], full[i], coverage), kTolerance) << i;
              visible_feather += codes[p] != 255 && std::abs(masked[i] - neutral[i]) > 1e-4f;
            }
          }
          ASSERT_EQ(masked[4 * p + 3], neutral[4 * p + 3]) << p;
        }
        EXPECT_GT(zero, 0U);
        EXPECT_GT(one, 0U);
        EXPECT_GT(visible_feather, 0U);
      }
    }
  }
}

TEST_F(VulkanGradePostTest, LocalOnlyTexturePrecedesClarityLikeWholeImageTexture) {
  const auto input    = TextureInput();
  auto       document = MakeDocument();
  auto&      clarity =
      dynamic_cast<ClarityModel&>(*document.Drt()->FindAdjustmentByType(type_ids::Clarity()));
  clarity.SetValue(90.0f);
  VulkanRenderDevice device;
  const auto         no_texture = Render(device, Compile(document, input), input, document);
  document.Drt()->SetTextureAmount(80.0f);
  const auto global = Render(device, Compile(document, input), input, document);
  ASSERT_GT(PeakChange(no_texture, global, 80), 1e-4f);
  document.Drt()->RemoveTexture();
  SetGradeTexture(*document.PrimaryGrade(), 80.0f);
  const auto plan = Compile(document, input);
  ASSERT_EQ(plan.grade_post_adjustments.size(), 1U);
  EXPECT_FALSE(plan.grade_post_adjustments.front().mask);
  EXPECT_EQ(Render(device, plan, input, document), global);
}

TEST_F(VulkanGradePostTest, MaskedTexturePanMatchesCroppedFullFrame) {
  auto  document = MakeDocument();
  auto& grade    = *document.PrimaryGrade();
  AddGradient(grade, "texture-crosses-viewport");
  SetGradeTexture(grade, 95.0f);
  constexpr unsigned width               = 64;
  constexpr unsigned height              = 64;
  constexpr int      one_texture_support = 14;
  const auto         input               = TextureInput();
  VulkanRenderDevice device;

  for (const float global_amount : {0.0f, 75.0f}) {
    SCOPED_TRACE(global_amount);
    document.Drt()->SetTextureAmount(global_amount);
    const int  pad  = global_amount == 0.0f ? one_texture_support : 2 * one_texture_support;
    const auto full = Render(device, Compile(document, input), input, document);
    ASSERT_EQ(full.size(), kFrame.width * kFrame.height * 4);

    for (const unsigned left : {64u, 104u}) {
      constexpr unsigned top = 48;
      SCOPED_TRACE(left);
      RenderRequest request;
      request.view.visible_rect_in_edit_space = {
          float(left) / kFrame.width, float(top) / kFrame.height, float(width) / kFrame.width,
          float(height) / kFrame.height};
      request.view.viewport_extent = {width, height};
      const auto plan              = Compile(document, input, request);
      ASSERT_TRUE(plan.geometry.visible_render_rect);
      EXPECT_EQ(*plan.geometry.visible_render_rect, (RectI{pad, pad, width, height}));
      const auto total_pad = 2 * static_cast<unsigned>(pad);
      EXPECT_EQ(plan.geometry.render_extent, (Extent2D{width + total_pad, height + total_pad}));
      const auto visible = Render(device, plan, input, document);
      ASSERT_EQ(visible.size(), width * height * 4);
      for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
          for (unsigned c = 0; c < 4; ++c) {
            const auto a = full[4 * ((y + top) * kFrame.width + x + left) + c];
            const auto b = visible[4 * (y * width + x) + c];
            ASSERT_NEAR(a, b, 4e-5f) << x << ',' << y << ',' << c;
          }
        }
      }
    }
  }
}

TEST_F(VulkanGradePostTest, MissingTextureMaskCancelsTheDisplayAndKeepsTheNextRenderUsable) {
  auto  document = MakeDocument();
  auto& grade    = *document.PrimaryGrade();
  AddGradient(grade, "texture-union");
  SetGradeTexture(grade, 80.0f);
  const auto input = TextureInput();
  const auto plan  = Compile(document, input);
  ASSERT_EQ(plan.grade_post_adjustments.size(), 1U);
  auto broken                                = plan;
  broken.grade_post_adjustments.front().mask = GraphValueId{NodeId{"missing"}, PortId{"coverage"}};
  VulkanRenderDevice device;
  try {
    (void)Render(device, broken, input, document);
    FAIL() << "missing Texture mask did not fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_NE(std::string_view{ex.what()}.find("Texture: compiled mask output is missing"),
              std::string_view::npos);
  }
  EXPECT_EQ(device.Workspace().Images().PublishedLastWriter(plan.display_output), 0U);
  EXPECT_FALSE(device.Workspace().IsRendering());
  ASSERT_FALSE(
      Render(device, plan, input, document, TransientAllocationPolicy::ExactRelease).empty());
  EXPECT_EQ(device.Workspace().Images().Find(plan.FirstGrade()->mask_output), nullptr);
}

TEST_F(VulkanGradePostTest, OverlappingGradeDetailFollowsBackboneOrder) {
  auto         document = MakeDocument();
  const NodeId second_id{"grade.second"};
  ASSERT_TRUE(AddCleanColorGrade(document, document.Drt()->Id(), second_id).empty());
  auto& first  = *document.PrimaryGrade();
  auto& second = dynamic_cast<ColorGradeNodeModel&>(*document.Graph().FindNode(second_id));
  AddGradient(first, "first-overlap", 1.0f, 1.0f);
  AddGradient(second, "second-overlap", 1.0f, 1.0f);
  const auto         input = EdgeInput();
  VulkanRenderDevice device;
  const auto         baseline = Render(device, Compile(document, input), input, document);
  SetGradeSharpen(first, 1.2f, 0.0f);
  SetGradeSharpen(second, 4.5f, 0.025f);
  const auto& a =
      dynamic_cast<const SharpenModel&>(*first.FindAdjustmentByType(type_ids::Sharpen()));
  const auto& b =
      dynamic_cast<const SharpenModel&>(*second.FindAdjustmentByType(type_ids::Sharpen()));
  const auto forward     = Compile(document, input);
  const auto expected_ab = ApplySharpenSequence(baseline, forward.geometry, a, b);
  const auto expected_ba = ApplySharpenSequence(baseline, forward.geometry, b, a);
  EXPECT_GT(PeakChange(expected_ab, expected_ba, 100), 1e-4f);
  const auto actual_ab = Render(device, forward, input, document);
  vulkan_pass_test::ExpectEqualToReference("backbone A then B", expected_ab, actual_ab,
                                           kFrame.width, vulkan_pass_test::Uniform(kTolerance),
                                           "two ordered Vulkan kernels");
  ASSERT_TRUE(
      ReconnectColorGrade(document, second_id, document.Develop()->Id(), first.Id()).empty());
  const auto actual_ba = Render(device, Compile(document, input), input, document);
  vulkan_pass_test::ExpectEqualToReference("backbone B then A", expected_ba, actual_ba,
                                           kFrame.width, vulkan_pass_test::Uniform(kTolerance),
                                           "two reversed Vulkan kernels");
}

TEST_F(VulkanGradePostTest, MaskedSharpenUsesItsOwnRadiusAndThreshold) {
  auto  document = MakeDocument();
  auto& grade    = *document.PrimaryGrade();
  AddGradient(grade, "selected", 1.0f, 1.0f);
  const auto         input = EdgeInput();
  VulkanRenderDevice device;
  const auto         neutral = Render(device, Compile(document, input), input, document);
  SetGradeSharpen(grade, 0.8f, 0.0f);
  const auto narrow = Render(device, Compile(document, input), input, document);
  SetGradeSharpen(grade, 5.0f, 0.0f);
  const auto wide = Render(device, Compile(document, input), input, document);
  SetGradeSharpen(grade, 5.0f, 0.035f);
  const auto thresholded = Render(device, Compile(document, input), input, document);
  EXPECT_GT(PeakChange(neutral, wide, 100, 118, 121),
            3.0f * PeakChange(neutral, narrow, 100, 118, 121));
  EXPECT_GT(PeakChange(neutral, wide, 40), 1e-4f);
  EXPECT_EQ(PeakChange(neutral, thresholded, 40), 0.0f);
  EXPECT_GT(PeakChange(neutral, thresholded, 100), 1e-3f);
  EXPECT_FLOAT_EQ(
      dynamic_cast<const SharpenModel&>(*document.Drt()->FindAdjustmentByType(type_ids::Sharpen()))
          .Amount(),
      0.0f);
}

TEST_F(VulkanGradePostTest, ExactRenderReleasesTheUnionAfterBothPostReaders) {
  auto  document = MakeDocument();
  auto& grade    = *document.PrimaryGrade();
  AddGradient(grade, "shared-union");
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 60.0f}});
  SetGradeSharpen(grade, 3.0f, 0.0f);
  const auto    input = EdgeInput();
  RenderRequest request;
  request.resolution.quality = RenderQuality::Export;
  const auto plan            = Compile(document, input, request);
  ASSERT_EQ(plan.grade_post_adjustments.size(), 2U);
  EXPECT_FALSE(plan.grade_post_adjustments[0].last_mask_reader);
  EXPECT_TRUE(plan.grade_post_adjustments[1].last_mask_reader);
  VulkanRenderDevice regular;
  const auto         expected = Render(regular, plan, input, document);
  VulkanRenderDevice exact;
  const auto actual = Render(exact, plan, input, document, TransientAllocationPolicy::ExactRelease);
  vulkan_pass_test::ExpectEqualToReference("exact export", expected, actual, kFrame.width,
                                           vulkan_pass_test::Uniform(kTolerance),
                                           "same Vulkan render with session allocations");
  EXPECT_EQ(exact.Workspace().Images().Find(plan.FirstGrade()->mask_output), nullptr);
}

TEST_F(VulkanGradePostTest, AFailedGradePostMaskBindPublishesNoDisplay) {
  auto document = MakeDocument();
  AddGradient(*document.PrimaryGrade(), "valid");
  SetGradeSharpen(*document.PrimaryGrade(), 2.0f, 0.0f);
  const auto input = EdgeInput();
  auto       plan  = Compile(document, input);
  ASSERT_EQ(plan.grade_post_adjustments.size(), 1U);
  plan.grade_post_adjustments.front().mask = GraphValueId{NodeId{"missing"}, PortId{"mask"}};
  VulkanRenderDevice device;
  try {
    (void)Render(device, plan, input, document);
    FAIL() << "missing post mask did not fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_NE(std::string_view{ex.what()}.find("mask output is missing"), std::string_view::npos);
  }
  EXPECT_EQ(device.Workspace().Images().PublishedLastWriter(plan.display_output), 0U);
  EXPECT_FALSE(device.Workspace().IsRendering());
  EXPECT_FALSE(Render(device, Compile(document, input), input, document).empty());
}

TEST_F(VulkanGradePostTest, CumulativeViewportPaddingMatchesTheFullFrameAtTheVisibleEdges) {
  auto  document = MakeDocument();
  auto& grade    = *document.PrimaryGrade();
  AddGradient(grade, "viewport-edge");
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 85.0f}});
  SetGradeSharpen(grade, 5.0f, 0.0f);
  auto& global =
      dynamic_cast<SharpenModel&>(*document.Drt()->FindAdjustmentByType(type_ids::Sharpen()));
  global.ApplyUpdate({70.0f, 2.0f, 0.0f});
  const auto         input = EdgeInput();
  VulkanRenderDevice device;
  const auto         full = Render(device, Compile(document, input), input, document);
  constexpr unsigned left = 96, top = 48, width = 64, height = 64;
  RenderRequest      request;
  request.view.visible_rect_in_edit_space = {float(left) / kFrame.width, float(top) / kFrame.height,
                                             float(width) / kFrame.width,
                                             float(height) / kFrame.height};
  request.view.viewport_extent            = {width, height};
  const auto plan                         = Compile(document, input, request);
  ASSERT_TRUE(plan.geometry.visible_render_rect);
  ASSERT_EQ(plan.grade_post_adjustments.size(), 2U);
  const auto support =
      plan.grade_post_adjustments[0].params.radius + plan.grade_post_adjustments[1].params.radius +
      MakeGradeNeighborParams(global, AdjustmentBehavior::Sharpen, plan.geometry).radius;
  EXPECT_EQ(plan.geometry.visible_render_rect->x, support);
  const auto visible = Render(device, plan, input, document);
  ASSERT_EQ(visible.size(), width * height * 4);
  ASSERT_EQ(full.size(), kFrame.width * kFrame.height * 4);
  for (unsigned y = 0; y < height; ++y) {
    for (unsigned x = 0; x < width; ++x) {
      for (unsigned c = 0; c < 4; ++c) {
        const auto a = full[4 * ((y + top) * kFrame.width + x + left) + c];
        const auto b = visible[4 * (y * width + x) + c];
        ASSERT_NEAR(a, b, 4e-5f) << x << ',' << y << ',' << c;
      }
    }
  }
}

TEST_F(VulkanGradePostTest, ChangingLocalAmountInvalidatesOnlyTheDisplayAndNeutralAddsNoPasses) {
  auto       document = MakeDocument();
  const auto input    = EdgeInput();
  auto&      grade    = *document.PrimaryGrade();
  AddGradient(grade, "cached-union");
  const auto         neutral_plan = Compile(document, input);
  VulkanRenderDevice device;
  const auto         neutral = Render(device, neutral_plan, input, document);
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 63.0f}});
  const auto changed_plan = Compile(document, input);
  const auto neutral_keys = BuildFrameResultContentKeys(neutral_plan, input, document);
  const auto changed_keys = BuildFrameResultContentKeys(changed_plan, input, document);
  EXPECT_EQ(neutral_keys.primary_grade, changed_keys.primary_grade);
  EXPECT_NE(neutral_keys.drt_display, changed_keys.drt_display);
  const auto before  = device.PassStats();
  const auto changed = Render(device, changed_plan, input, document);
  EXPECT_GT(PeakChange(neutral, changed, 100), 1e-4f);
  EXPECT_EQ(device.PassStats().mask_union_execute, before.mask_union_execute);
  EXPECT_EQ(device.PassStats().drt_execute, before.drt_execute + 1);
  EXPECT_EQ(Render(device, changed_plan, input, document), changed);
  EXPECT_EQ(device.PassStats().drt_execute, before.drt_execute + 1);
  grade.SetMaskEnabled(MaskId{"cached-union"}, false);
  const auto disabled_plan = Compile(document, input);
  EXPECT_TRUE(disabled_plan.grade_post_adjustments.empty());
  const auto disabled = Render(device, disabled_plan, input, document);
  // The mask also controls the ordinary Color Grade. Compare with the same disabled mask.
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 0.0f}});
  VulkanRenderDevice fresh;
  EXPECT_EQ(disabled, Render(fresh, Compile(document, input), input, document));
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 63.0f}});
  grade.SetMaskEnabled(MaskId{"cached-union"}, true);
  grade.SetMix(0.0f);
  EXPECT_TRUE(Compile(document, input).grade_post_adjustments.empty());
  grade.SetMix(1.0f);
  grade.RestoreDetailAdjustment(type_ids::Clarity(), {{"clarity", 0.0f}});
  EXPECT_EQ(BuildFrameResultContentKeys(Compile(document, input), input, document).drt_display,
            neutral_keys.drt_display);
}

}  // namespace
}  // namespace alcedo

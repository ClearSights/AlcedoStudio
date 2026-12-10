//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/geometry/render_request.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/develop_color_transform.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/runtime/dehaze_analysis_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/result_persistence.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "gpu/transient_allocation_policy.hpp"
#include "image/image.hpp"
#include "image/metadata_extractor.hpp"
#include "io/image/export_color_profile_config.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace alcedo {
namespace {

using vulkan_pass_test::DownloadImage;
using vulkan_pass_test::ExpectFiniteImage;

constexpr Extent2D kExtent{192, 96};

/// The right half of the image holds airlight outside the detail region.
auto               SceneInput(float extra_light = 0.0F) -> PreparedRawInput {
  const auto [width, height] = kExtent;
  HostImagePlane plane;
  plane.extent       = kExtent;
  plane.stride_bytes = width * 4 * sizeof(float);
  plane.format       = HostPixelFormat::F32Rgba;
  auto  storage      = std::shared_ptr<std::byte[]>(new std::byte[plane.ByteCount()]);
  auto* pixel        = reinterpret_cast<float*>(storage.get());
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const float value =
          x >= width * 3 / 4 ? 0.80F : 0.36F + 0.01F * static_cast<float>((x + y) % 9);
      pixel[0] = pixel[1] = pixel[2] = value + extra_light;
      pixel[3]                       = 1.0F;
      pixel += 4;
    }
  }
  plane.bytes = std::shared_ptr<const std::byte>(storage, storage.get());
  return RawInputLoader::FromDirectRgb(std::move(plane), gpu_dag_test::FullSensor(width, height));
}

auto Document() -> PipelineDocument {
  auto document = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(document);
  return document;
}

auto DehazePlan(const PipelineDocument& document, const PreparedRawInput& input, float strength,
                const RenderRequest& request = {}) -> ExecutionPlan {
  auto plan = GraphCompiler::Compile(document, input.CompileSource(), request);
  GraphCompiler::BindDehaze(plan, document, strength);
  return plan;
}

/// The middle-left rectangle with integer boundaries and the original pixel footprint.
auto DetailRequest() -> RenderRequest {
  RenderRequest request;
  request.view.visible_rect_in_edit_space = {0.125F, 0.25F, 0.5F, 0.5F};
  return request;
}

/// Execute the ordinary Vulkan graph, publish on success, then read the display texture.
auto Render(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput& input,
            const PipelineDocument&   document,
            ResultPersistenceScope    persistence = ResultPersistenceScope::AllCurrentResults,
            TransientAllocationPolicy allocation  = TransientAllocationPolicy::SessionPacked)
    -> std::vector<float> {
  device.ResetPassStats();
  const auto result = device.Execute(plan, input, document, true, allocation, persistence);
  device.WaitIdle();
  return DownloadImage(device, result);
}

using VulkanDehazeRenderTest = vulkan_workspace_test::VulkanWorkspaceFixture;

TEST_F(VulkanDehazeRenderTest, FirstDetailRequestUsesWholeImageAnalysis) {
  const auto         document = Document();
  const auto         input    = SceneInput();
  VulkanRenderDevice detail_device;
  VulkanRenderDevice full_device;
  const auto         detail_plan = DehazePlan(document, input, 50.0F, DetailRequest());
  const auto         detail      = Render(detail_device, detail_plan, input, document);
  const auto full = Render(full_device, DehazePlan(document, input, 50.0F), input, document);
  EXPECT_EQ(detail_device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_EQ(detail_device.PassStats().dehaze_analysis_reuse, 0U);

  const auto extent = detail_plan.geometry.render_extent;
  ASSERT_EQ(extent, (Extent2D{96, 48}));
  ASSERT_EQ(detail.size(), 4U * extent.width * extent.height);
  ASSERT_EQ(full.size(), 4U * kExtent.width * kExtent.height);
  const auto zero =
      Render(detail_device, DehazePlan(document, input, 0.0F, DetailRequest()), input, document);
  EXPECT_NE(detail, zero);
  EXPECT_EQ(detail_device.PassStats().dehaze_analysis_build, 0U);
  const auto& transform = detail_plan.geometry.render_to_reference.m;
  ASSERT_FLOAT_EQ(transform[0], 1.0F);
  ASSERT_FLOAT_EQ(transform[4], 1.0F);
  const auto offset_x = static_cast<std::uint32_t>(transform[2]);
  const auto offset_y = static_cast<std::uint32_t>(transform[5]);
  float      largest  = 0.0F;
  for (std::uint32_t y = 0; y < extent.height; ++y) {
    for (std::uint32_t x = 0; x < extent.width * 4U; ++x) {
      const float reference = full[((y + offset_y) * kExtent.width + offset_x) * 4 + x];
      const float error     = std::abs(detail[y * extent.width * 4 + x] - reference);
      largest               = std::max(largest, error / std::max(1.0F, std::abs(reference)));
    }
  }
  EXPECT_LE(largest, 1e-4F);
  RecordProperty("matched_relative_pixel_error", std::to_string(largest));
}

TEST_F(VulkanDehazeRenderTest, QualityBaseRetainsAnalysisForDetailPatch) {
  const auto         document = Document();
  const auto         input    = SceneInput();
  VulkanRenderDevice device;
  RenderRequest      base;
  base.resolution.max_edge = 72;
  const auto base_plan     = DehazePlan(document, input, 32.0F, base);
  (void)Render(device, base_plan, input, document, ResultPersistenceScope::SensorDevelopOnly);
  const auto id             = DehazeTransmissionId(base_plan.drt.node_id);
  const auto atmosphere     = DehazeAtmosphereId(base_plan.drt.node_id);
  const auto representation = device.Workspace().Images().PublishedRepresentation(id);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_NE(representation.identity, 0U);
  EXPECT_EQ(representation.extent, (ImageExtent{kExtent.width, kExtent.height}));
  EXPECT_NE(device.Workspace().Images().PublishedRevision(atmosphere), 0U);
  EXPECT_EQ(device.Workspace().Images().PublishedRevision(base_plan.display_output), 0U);

  (void)Render(device, DehazePlan(document, input, 32.0F, DetailRequest()), input, document);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 0U);
  EXPECT_EQ(device.PassStats().dehaze_analysis_reuse, 1U);
  EXPECT_EQ(device.Workspace().Images().PublishedRepresentation(id).identity,
            representation.identity);
}

TEST_F(VulkanDehazeRenderTest, StrengthChangesReuseAnalysisAndGradeChangesRebuildIt) {
  auto               document = Document();
  const auto         input    = SceneInput();
  VulkanRenderDevice device;
  const auto         id   = DehazeTransmissionId(document.Drt()->Id());
  const auto         draw = [&](const PreparedRawInput& source, float strength) {
    return Render(device, DehazePlan(document, source, strength), source, document);
  };
  const auto key = [&] { return device.Workspace().Images().PublishedRepresentation(id).identity; };

  // Exercise active Diffusion as a linear consumer of both signs of Dehaze.
  document.Drt()->Params().ApplyDiffusionStrength(0.2F);
  const auto first     = draw(input, 35.0F);
  const auto first_key = key();
  const auto first_display_key =
      BuildFrameResultContentKeys(DehazePlan(document, input, 35.0F), input, document).drt_display;
  const auto changed_display_key =
      BuildFrameResultContentKeys(DehazePlan(document, input, -20.0F), input, document).drt_display;
  EXPECT_NE(first_display_key, changed_display_key);
  const auto changed = draw(input, -20.0F);
  EXPECT_NE(first, changed);
  EXPECT_EQ(device.PassStats().dehaze_analysis_reuse, 1U);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 0U);
  EXPECT_EQ(device.PassStats().diffusion_scatter_rebuild, 1U);
  EXPECT_EQ(key(), first_key);
  document.Drt()->Params().ApplyDiffusionStrength(0.35F);
  (void)draw(input, -20.0F);
  EXPECT_EQ(device.PassStats().dehaze_analysis_reuse, 1U);
  EXPECT_EQ(key(), first_key);

  auto* exposure = dynamic_cast<ExposureModel*>(
      document.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure()));
  ASSERT_NE(exposure, nullptr);
  exposure->SetValue(0.4F);
  (void)draw(input, 35.0F);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  const auto exposure_key = key();
  EXPECT_NE(exposure_key, first_key);

  grade_mask_test::AddRadialMask(document, MaskId{"mask.dehaze"});
  (void)draw(input, 35.0F);
  const auto mask_key = key();
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_NE(mask_key, exposure_key);
  document.PrimaryGrade()->SetMaskOpacity(MaskId{"mask.dehaze"}, 0.4F);
  (void)draw(input, 35.0F);
  const auto opacity_key = key();
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_NE(opacity_key, mask_key);

  const auto new_input = SceneInput(0.08F);
  (void)draw(new_input, 35.0F);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_NE(key(), opacity_key);
}

TEST_F(VulkanDehazeRenderTest, FrameBindingUsesDocumentStrengthWithoutRecompilingTheStaticPlan) {
  auto               document = Document();
  const auto         input    = SceneInput();
  VulkanRenderDevice device;
  auto               plan    = GraphCompiler::CompileStatic(document, input.CompileSource());
  const auto         request = DetailRequest();
  const auto         draw    = [&] {
    GraphCompiler::BindFrameGeometry(plan, document, request);
    return Render(device, plan, input, document);
  };
  const auto original = draw();
  EXPECT_FALSE(plan.dehaze.has_value());

  document.Drt()->Params().ApplyDehazeStrength(-42.0f);
  const auto edited = draw();
  ASSERT_TRUE(plan.dehaze.has_value());
  EXPECT_FLOAT_EQ(plan.dehaze->strength, -42.0f);
  EXPECT_NE(edited, original);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);

  document.Drt()->Params().ApplyDehazeStrength(0.0f);
  EXPECT_EQ(draw(), original);
  EXPECT_FALSE(plan.dehaze.has_value());
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 0U);
}

TEST_F(VulkanDehazeRenderTest, FailedAnalysisDoesNotPublishCacheResult) {
  const auto                     document = Document();
  const auto                     input    = SceneInput();
  VulkanRenderDevice             device;
  auto                           plan       = DehazePlan(document, input, 50.0F, DetailRequest());
  const auto                     id         = DehazeTransmissionId(plan.drt.node_id);
  const auto                     atmosphere = DehazeAtmosphereId(plan.drt.node_id);
  // Reject the output after analysis has recorded writes into the same workspace.
  const ExportColorProfileConfig invalid_hdr{ColorUtils::ColorSpace::REC2020,
                                             ColorUtils::EOTF::ST2084, -1.0F};
  plan.output_color_override = invalid_hdr;
  EXPECT_THROW((void)Render(device, plan, input, document), std::runtime_error);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_FALSE(device.Workspace().IsRendering());
  EXPECT_EQ(device.Workspace().Images().PublishedRevision(id), 0U);
  EXPECT_EQ(device.Workspace().Images().PublishedRevision(atmosphere), 0U);
  EXPECT_EQ(device.Workspace().Images().Find(id), nullptr);

  plan.output_color_override.reset();
  const auto recovered = Render(device, plan, input, document);
  ExpectFiniteImage("retry", recovered, plan.geometry.render_extent.width,
                    plan.geometry.render_extent.height);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_NE(device.Workspace().Images().PublishedRevision(id), 0U);
  EXPECT_NE(device.Workspace().Images().PublishedRevision(atmosphere), 0U);

  const auto previous_identity   = device.Workspace().Images().PublishedRepresentation(id).identity;
  const auto previous_revision   = device.Workspace().Images().PublishedRevision(id);
  const auto changed             = SceneInput(0.12F);
  auto       new_plan            = DehazePlan(document, changed, 50.0F, DetailRequest());
  new_plan.output_color_override = invalid_hdr;
  EXPECT_THROW((void)Render(device, new_plan, changed, document), std::runtime_error);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_EQ(device.Workspace().Images().PublishedRepresentation(id).identity, previous_identity);
  EXPECT_EQ(device.Workspace().Images().PublishedRevision(id), previous_revision);
  new_plan.output_color_override.reset();
  (void)Render(device, new_plan, changed, document);
  EXPECT_NE(device.Workspace().Images().PublishedRepresentation(id).identity, previous_identity);
}

TEST_F(VulkanDehazeRenderTest, RotatedAnalysisExcludesPaddingAndKeepsTheKeyAfterCropping) {
  auto       document = Document();
  const auto input    = SceneInput();
  document.Geometry().SetRotationDegrees(27.0F);
  VulkanRenderDevice device;
  const auto         plan = DehazePlan(document, input, -40.0F);
  (void)Render(device, plan, input, document);
  const auto  id       = DehazeTransmissionId(plan.drt.node_id);
  const auto  map      = DownloadImage(device, id);
  const auto& geometry = plan.dehaze->analysis_geometry;
  const auto  extent   = geometry.render_extent;
  ASSERT_EQ(map.size(), 4U * extent.width * extent.height);
  EXPECT_EQ(map[2], 0.0F);
  EXPECT_EQ(map[((extent.height / 2) * extent.width + extent.width / 2) * 4 + 2], 1.0F);
  const auto key = device.Workspace().Images().PublishedRepresentation(id).identity;

  document.Geometry().SetCropRect({0.15F, 0.20F, 0.62F, 0.58F});
  (void)Render(device, DehazePlan(document, input, -40.0F, DetailRequest()), input, document);
  EXPECT_EQ(device.PassStats().dehaze_analysis_reuse, 1U);
  EXPECT_EQ(device.Workspace().Images().PublishedRepresentation(id).identity, key);
}

TEST_F(VulkanDehazeRenderTest, FirstRawExportBuildsTheSameFixedAnalysisRegardlessOfOutputSize) {
  const auto path =
      std::filesystem::path{ALCEDO_CI_RAW_FIXTURE_ROOT} / "credit @ryanbreitkreutz _DSC0027.ARW";
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  ASSERT_TRUE(stream.is_open()) << path;
  const auto bytes = static_cast<std::streamsize>(stream.tellg());
  ASSERT_GT(bytes, 0);
  std::vector<std::byte> encoded(static_cast<std::size_t>(bytes));
  stream.seekg(0);
  ASSERT_TRUE(stream.read(reinterpret_cast<char*>(encoded.data()), bytes));
  const auto input    = RawInputLoader::LoadEncoded(encoded, DecodeRes::FULL);
  auto       document = CreateDefaultPipelineDocument();
  Image      source;
  MetadataExtractor::ExtractEXIF_ToImage(path, source);
  ASSERT_TRUE(source.HasRawColorContext());
  ASSERT_TRUE(source.GetRawColorContext().color_matrices_valid_);
  BindImportedCameraProfile(document, source.GetRawColorContext());
  RenderRequest export_request;
  export_request.resolution.quality  = RenderQuality::Export;
  export_request.resolution.max_edge = 640;
  const auto plan                    = DehazePlan(document, input, 25.0F, export_request);
  const auto extent                  = plan.dehaze->analysis_geometry.render_extent;
  ASSERT_EQ(std::max(extent.width, extent.height), kDehazeAnalysisLongEdge);

  VulkanRenderDevice device;
  const auto         first =
      Render(device, plan, input, document, ResultPersistenceScope::AllCurrentResults,
             TransientAllocationPolicy::ExactRelease);
  ExpectFiniteImage("cold RAW export", first, plan.geometry.render_extent.width,
                    plan.geometry.render_extent.height);
  EXPECT_EQ(device.PassStats().dehaze_analysis_build, 1U);
  EXPECT_EQ(device.PassStats().sensor_develop_execute, 1U);
  const auto id       = DehazeTransmissionId(plan.drt.node_id);
  const auto identity = device.Workspace().Images().PublishedRepresentation(id).identity;
  export_request.resolution.max_edge = 520;
  auto smaller                       = DehazePlan(document, input, 25.0F, export_request);
  smaller.output_color_override =
      ExportColorProfileConfig{ColorUtils::ColorSpace::REC2020, ColorUtils::EOTF::ST2084, 600.0F};
  const auto second =
      Render(device, smaller, input, document, ResultPersistenceScope::AllCurrentResults,
             TransientAllocationPolicy::ExactRelease);
  ExpectFiniteImage("resized RAW export", second, smaller.geometry.render_extent.width,
                    smaller.geometry.render_extent.height);
  EXPECT_EQ(device.PassStats().dehaze_analysis_reuse, 1U);
  EXPECT_EQ(device.Workspace().Images().PublishedRepresentation(id).identity, identity);
}

}  // namespace
}  // namespace alcedo

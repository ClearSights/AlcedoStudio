//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: GPL-3.0-only
//  Additional permission under GPLv3 section 7 applies; see the LICENSE file.

// G10.1: frame geometry for the Geometry panel (DocumentGeometryUse), FAST_PREVIEW ROI pixels for
// a rotated crop without the removed stage rotation check, and cancel propagation without a stage
// write. Every render goes through the GPU DAG product renderer.

#include <cuda_runtime.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <opencv2/core.hpp>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../../support/default_document_with_method.hpp"
#include "../geometry/perspective_frame_test_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/geometry/render_request.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/pipeline/pipeline_accelerator.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/cuda/cuda_product_renderer.hpp"
#include "image/image_buffer.hpp"
#include "renderer/pipeline_scheduler.hpp"
#include "renderer/pipeline_task.hpp"
#include "support/render_snapshot_source.hpp"
#include "ui/edit_viewer/frame_sink.hpp"

namespace alcedo {
namespace {

constexpr std::uint32_t kSourceWidth    = 96;
constexpr std::uint32_t kSourceHeight   = 64;
/// Bayer RCD keeps the CFA interior after removing four pixels on each edge.
constexpr Extent2D      kBayerReference{kSourceWidth - 8, kSourceHeight - 8};
constexpr float         kPixelTolerance = 1.0f / 1024.0f;

auto                    HasCudaDevice() -> bool {
  int count = 0;
  return ::cudaGetDeviceCount(&count) == cudaSuccess && count > 0;
}

auto MakeEncodedImage(std::uint8_t tag) -> std::shared_ptr<ImageBuffer> {
  std::vector<std::uint8_t> bytes(64, tag);
  bytes[1] = 0x5A;
  return std::make_shared<ImageBuffer>(std::move(bytes));
}

auto MakeUnpacker(Extent2D sensor = {kSourceWidth, kSourceHeight})
    -> PreparedSourceCache::UnpackFn {
  return [sensor](std::span<const std::byte>, DecodeRes decode_res) {
    const auto pattern = gpu_dag_test::MakeRggbPattern();
    return RawInputLoader::FromUnpackedCfa(
        gpu_dag_test::MakeU16CfaPlane(sensor.width, sensor.height, pattern), pattern,
        gpu_dag_test::DefaultLinearization(), gpu_dag_test::FullSensor(sensor.width, sensor.height),
        decode_res);
  };
}

auto HostPixels(const std::shared_ptr<ImageBuffer>& image) -> cv::Mat {
  if (!image || !image->cpu_data_valid_) {
    return {};
  }
  return image->GetCPUData();
}

/** @brief Largest absolute RGB difference; infinity when sizes, types, or finiteness differ. */
auto MaxRgbDifference(const cv::Mat& a, const cv::Mat& b) -> float {
  if (a.empty() || b.empty() || a.size() != b.size() || a.type() != CV_32FC4 ||
      b.type() != CV_32FC4) {
    return INFINITY;
  }
  float max_difference = 0.0f;
  for (int row = 0; row < a.rows; ++row) {
    const auto* pa = a.ptr<cv::Vec4f>(row);
    const auto* pb = b.ptr<cv::Vec4f>(row);
    for (int col = 0; col < a.cols; ++col) {
      for (int channel = 0; channel < 3; ++channel) {
        if (!std::isfinite(pa[col][channel]) || !std::isfinite(pb[col][channel])) {
          return INFINITY;
        }
        max_difference = std::max(max_difference, std::abs(pa[col][channel] - pb[col][channel]));
      }
    }
  }
  return max_difference;
}

auto BitwiseEqual(const cv::Mat& a, const cv::Mat& b) -> bool {
  if (a.empty() || a.size() != b.size() || a.type() != b.type()) {
    return false;
  }
  for (int row = 0; row < a.rows; ++row) {
    if (std::memcmp(a.ptr(row), b.ptr(row), a.cols * a.elemSize()) != 0) {
      return false;
    }
  }
  return true;
}

class CudaDocumentGeometryRequestFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!HasCudaDevice()) {
      GTEST_SKIP() << "No CUDA device available.";
    }
    document_ = std::make_shared<PipelineDocument>(
        test::CreateDefaultPipelineDocumentWithMethod(DrtMethod::Aces20));
    gpu_dag_test::EnsureTestCameraProfile(*document_);
    document_->Geometry().SetCropRect({0.2f, 0.1f, 0.5f, 0.6f});
    document_->Geometry().SetRotationDegrees(7.0f);
    source_   = std::make_unique<test::RenderSnapshotSource>(document_);
    renderer_ = std::make_unique<CudaProductRenderer>(ExecutorRole::Interactive, MakeUnpacker());
    image_    = MakeEncodedImage(83);
  }

  auto Render(CudaProductRenderer& renderer, const PipelineGraphSnapshot& snapshot,
              const RenderRequest& request) -> cv::Mat {
    return HostPixels(renderer.Render(snapshot, image_, DecodeRes::FULL, request, nullptr,
                                      FrameCompletionSubmission{}, true));
  }

  auto Render(const RenderRequest& request = {}) -> cv::Mat {
    return Render(*renderer_, *source_->Freeze(), request);
  }

  static auto GeometryPanelPreview() -> RenderRequest {
    RenderRequest request;
    request.document_geometry = DocumentGeometryUse::GeometryEditingSource;
    return request;
  }

  std::shared_ptr<PipelineDocument>           document_;
  std::unique_ptr<test::RenderSnapshotSource> source_;
  std::unique_ptr<CudaProductRenderer>        renderer_;
  std::shared_ptr<ImageBuffer>                image_;
};

TEST_F(CudaDocumentGeometryRequestFixture, RotatedCropFastPreviewRoiMatchesFullFramePixels) {
  const auto full = Render();
  ASSERT_FALSE(full.empty());
  ASSERT_GE(full.cols, 8);
  ASSERT_GE(full.rows, 8);

  // Pixel-aligned quarter-area region in edit space, rendered at 1:1 like a FAST_PREVIEW ROI.
  const int     x = full.cols / 4;
  const int     y = full.rows / 4;
  const int     w = full.cols / 2;
  const int     h = full.rows / 2;
  RenderRequest roi;
  roi.view.visible_rect_in_edit_space = {static_cast<float>(x) / static_cast<float>(full.cols),
                                         static_cast<float>(y) / static_cast<float>(full.rows),
                                         static_cast<float>(w) / static_cast<float>(full.cols),
                                         static_cast<float>(h) / static_cast<float>(full.rows)};
  roi.view.viewport_extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h)};

  const auto roi_pixels    = Render(roi);
  ASSERT_EQ(roi_pixels.cols, w);
  ASSERT_EQ(roi_pixels.rows, h);
  EXPECT_LE(MaxRgbDifference(roi_pixels, full(cv::Rect(x, y, w, h))), kPixelTolerance);
}

TEST_F(CudaDocumentGeometryRequestFixture, PerspectiveRoiPixelsMatchCompleteImageWithinTolerance) {
  RenderRequest request;
  request.final_frame_geometry = gpu_dag_test::kTiltedFrame;
  const auto full              = Render(request);
  ASSERT_EQ(full.size(), cv::Size(kBayerReference.width, kBayerReference.height));

  request.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.5f, 0.5f};
  const auto roi                          = Render(request);
  ASSERT_EQ(roi.size(), cv::Size(kBayerReference.width / 2, kBayerReference.height / 2));
  const cv::Rect interior(2, 2, roi.cols - 4, roi.rows - 4);
  EXPECT_LE(
      MaxRgbDifference(roi(interior), full(interior + cv::Point(full.cols / 4, full.rows / 4))),
      2.0e-4f);
}

TEST_F(CudaDocumentGeometryRequestFixture, FullResolutionExportUsesSamePerspectiveSourcePositions) {
  PipelineTask task{};
  task.pipeline_executor_                 = std::make_shared<PipelineExecutor>(ExecutorRole::Batch);
  task.options_.render_desc_.render_type_ = RenderType::FULL_RES_EXPORT;
  task.options_.render_desc_.final_frame_geometry_ = gpu_dag_test::kTiltedFrame;
  // A viewport request on the task cannot crop the full-resolution export.
  task.options_.render_desc_.scale_factor_x_       = 0.5f;
  const auto request                               = task.MakeApplyRequest();
  ASSERT_EQ(request.role, ExecutorRole::Batch);
  ASSERT_EQ(request.decode_res, DecodeRes::FULL);
  ASSERT_TRUE(request.require_host_output);
  ASSERT_TRUE(request.geometry.view.visible_rect_in_edit_space.IsFullFrame());

  constexpr Extent2D source{64, 48};
  CudaProductRenderer exporter(ExecutorRole::Batch, MakeUnpacker({source.width + 8, source.height + 8}));
  const auto          frame  = exporter.RenderImage(*source_->Freeze(), image_, request);
  const auto          pixels = HostPixels(frame.pixels);
  ASSERT_EQ(pixels.size(), cv::Size(source.width, source.height));
  ASSERT_EQ(frame.geometry.full_reference_extent, source);
  ASSERT_TRUE(frame.geometry.projective);
  EXPECT_EQ(frame.geometry.filter, TextureFilter::Bicubic);
  for (const auto& point : gpu_dag_test::kTiltedFrameProbes) {
    const auto expected = gpu_dag_test::InverseTiltedPosition(source, point.x, point.y);
    const auto actual   = frame.geometry.projective->render_to_reference.Map(point);
    EXPECT_NEAR(actual.x, expected.x, 1.0e-4);
    EXPECT_NEAR(actual.y, expected.y, 1.0e-4);
    EXPECT_GT(pixels.at<cv::Vec4f>(static_cast<int>(point.y), static_cast<int>(point.x))[1], 0.0f);
  }

  auto invalid                                 = request;
  invalid.geometry.final_frame_geometry->scale = 0.0;
  EXPECT_THROW((void)exporter.RenderImage(*source_->Freeze(), image_, invalid), std::runtime_error);
}

TEST_F(CudaDocumentGeometryRequestFixture,
       GeometryPanelFrameShowsUnstraightenedSourceAndReusesSensorDevelop) {
  const auto document_before = document_->ToJson();
  const auto cropped         = Render();
  ASSERT_FALSE(cropped.empty());

  renderer_->ResetStats();
  const auto preview = Render(GeometryPanelPreview());
  ASSERT_FALSE(preview.empty());
  const auto stats = renderer_->Stats();
  EXPECT_EQ(stats.pass.sensor_develop_execute, 0U);
  EXPECT_EQ(stats.pass.sensor_develop_skip, 1U);
  EXPECT_EQ(stats.pass.source_h2d_count, 0U);
  // The pass binds the new geometry output even when it aliases the sensor texture.
  EXPECT_EQ(stats.pass.geometry_execute, 1U);

  auto identity = std::make_shared<PipelineDocument>(
      test::CreateDefaultPipelineDocumentWithMethod(DrtMethod::Aces20));
  gpu_dag_test::EnsureTestCameraProfile(*identity);
  CudaProductRenderer reference_renderer(ExecutorRole::Interactive, MakeUnpacker());
  const auto expected = Render(reference_renderer, *test::FreezeInNewLineage(*identity), {});
  ASSERT_FALSE(expected.empty());
  EXPECT_EQ(preview.size(), expected.size());
  EXPECT_NE(preview.size(), cropped.size());
  EXPECT_LE(MaxRgbDifference(preview, expected), kPixelTolerance);
  EXPECT_EQ(document_->ToJson(), document_before);
}

TEST_F(CudaDocumentGeometryRequestFixture,
       GeometryEditingViewRendersTransformedBoundsWithoutCropOrStraightening) {
  auto request                 = GeometryPanelPreview();
  request.final_frame_geometry = ImageGeometryParams{
      .crop_rect        = {0.29f, 0.26f, 0.39f, 0.42f},
      .rotation_degrees = 12.0f,
      .horizontal       = 48.0,
      .vertical         = -32.0,
      .aspect           = 44.0,
      .scale            = 105.0,
      .offset_x         = 9.0,
      .offset_y         = -5.0,
  };
  const auto preview = Render(request);
  ASSERT_FALSE(preview.empty());
  // The spec's unstraightened homography maps the 88x56 reference to these rounded bounds.
  EXPECT_EQ(preview.size(), cv::Size(87, 82));
  const auto center = preview.at<cv::Vec4f>(preview.rows / 2, preview.cols / 2);
  EXPECT_GT(center[1], 0.0f);

  auto changed_crop                                   = request;
  changed_crop.final_frame_geometry->crop_rect        = {0.33f, 0.36f, 0.28f, 0.31f};
  changed_crop.final_frame_geometry->rotation_degrees = -18.0f;
  EXPECT_LE(MaxRgbDifference(preview, Render(changed_crop)), kPixelTolerance);

  request.document_geometry = DocumentGeometryUse::ApplyCropAndRotation;
  const auto final          = Render(request);
  ASSERT_FALSE(final.empty());
  EXPECT_LT(final.cols, preview.cols);
  EXPECT_LT(final.rows, preview.rows);
}

TEST_F(CudaDocumentGeometryRequestFixture,
       ReferenceSourceFrameMatchesTheUncroppedUnrotatedDocument) {
  const auto document_before = document_->ToJson();
  const auto cropped         = Render();
  ASSERT_FALSE(cropped.empty());

  // The AI Mask analysis frame of the cropped, rotated document reuses its sensor result.
  RenderRequest analysis;
  analysis.document_geometry = DocumentGeometryUse::ReferenceSource;
  renderer_->ResetStats();
  const auto pixels = Render(analysis);
  ASSERT_FALSE(pixels.empty());
  const auto stats = renderer_->Stats();
  EXPECT_EQ(stats.pass.sensor_develop_execute, 0U);
  EXPECT_EQ(stats.pass.sensor_develop_skip, 1U);
  EXPECT_EQ(stats.pass.source_h2d_count, 0U);

  // Reference: the same source without crop and rotation, in its own lineage.
  auto identity = std::make_shared<PipelineDocument>(
      test::CreateDefaultPipelineDocumentWithMethod(DrtMethod::Aces20));
  gpu_dag_test::EnsureTestCameraProfile(*identity);
  CudaProductRenderer identity_renderer(ExecutorRole::Interactive, MakeUnpacker());
  const auto          expected =
      Render(identity_renderer, *test::FreezeInNewLineage(*identity), RenderRequest{});
  ASSERT_FALSE(expected.empty());
  // The whole ReferenceSpace frame: the size of the uncropped source, larger than the crop.
  EXPECT_EQ(pixels.size(), expected.size());
  EXPECT_GT(pixels.cols, cropped.cols);
  EXPECT_GT(pixels.rows, cropped.rows);
  EXPECT_LE(MaxRgbDifference(pixels, expected), kPixelTolerance);
  EXPECT_EQ(document_->ToJson(), document_before);
}

TEST_F(CudaDocumentGeometryRequestFixture, RotatedFullFrameCropHasNoBorderCorners) {
  auto rotated = std::make_shared<PipelineDocument>(
      test::CreateDefaultPipelineDocumentWithMethod(DrtMethod::Aces20));
  gpu_dag_test::EnsureTestCameraProfile(*rotated);
  rotated->Geometry().SetRotationDegrees(7.0f);
  CudaProductRenderer renderer(ExecutorRole::Interactive, MakeUnpacker());
  const auto          pixels =
      Render(renderer, *test::FreezeInNewLineage(*rotated), RenderRequest{});
  ASSERT_FALSE(pixels.empty());
  // The frame shrinks inside the rotated source, so the output is smaller than the source.
  auto identity = std::make_shared<PipelineDocument>(
      test::CreateDefaultPipelineDocumentWithMethod(DrtMethod::Aces20));
  gpu_dag_test::EnsureTestCameraProfile(*identity);
  CudaProductRenderer identity_renderer(ExecutorRole::Interactive, MakeUnpacker());
  const auto          uncropped =
      Render(identity_renderer, *test::FreezeInNewLineage(*identity), RenderRequest{});
  ASSERT_FALSE(uncropped.empty());
  EXPECT_LT(pixels.cols, uncropped.cols);
  EXPECT_LT(pixels.rows, uncropped.rows);

  // The synthetic source varies by a few percent; a border corner would be black.
  const float center = pixels.at<cv::Vec4f>(pixels.rows / 2, pixels.cols / 2)[1];
  ASSERT_GT(center, 0.0f);
  for (const auto& [row, col] : {std::pair{0, 0}, std::pair{0, pixels.cols - 1},
                                 std::pair{pixels.rows - 1, 0},
                                 std::pair{pixels.rows - 1, pixels.cols - 1}}) {
    EXPECT_GT(pixels.at<cv::Vec4f>(row, col)[1], 0.5f * center)
        << "corner (" << row << ", " << col << ")";
  }
}

TEST_F(CudaDocumentGeometryRequestFixture, ClosingGeometryPanelRendersDocumentCropAgain) {
  const auto first_cropped = Render();
  ASSERT_FALSE(first_cropped.empty());
  ASSERT_FALSE(Render(GeometryPanelPreview()).empty());

  const auto after_close = Render();
  EXPECT_EQ(after_close.size(), first_cropped.size());
  EXPECT_TRUE(BitwiseEqual(after_close, first_cropped));
}

TEST(GpuDagCudaDrtProduct, CancelRequestReachesRendererWithoutStageWrite) {
  if (!HasCudaDevice()) {
    GTEST_SKIP() << "No CUDA device available.";
  }
  auto exec = std::make_shared<PipelineExecutor>(ExecutorRole::Interactive);
  exec->SetAcceleratorBackendPreference(AcceleratorBackendPreference::CUDA);
  auto document = std::make_shared<PipelineDocument>(
      test::CreateDefaultPipelineDocumentWithMethod(DrtMethod::Aces20));
  gpu_dag_test::EnsureTestCameraProfile(*document);

  bool cancel_calls_seen = false;
  auto cancel            = [&cancel_calls_seen]() {
    cancel_calls_seen = true;
    return true;
  };

  const test::RenderSnapshotSource source(document);
  PipelineTask                     task;
  task.input_                             = MakeEncodedImage(91);
  task.pipeline_executor_                 = exec;
  task.snapshot_                          = source.Freeze();
  task.options_.render_desc_.render_type_ = RenderType::QUALITY_BASE_PREVIEW;
  task.cancel_requested_                  = cancel;

  // The request carries the callback that the renderer path receives.
  const auto request                      = task.MakeApplyRequest();
  ASSERT_TRUE(static_cast<bool>(request.cancel_requested));
  EXPECT_TRUE(request.cancel_requested());
  cancel_calls_seen = false;

  auto result       = std::make_shared<std::promise<std::pair<bool, std::string>>>();
  auto completed    = result->get_future();
  task.on_complete_ = [result](bool success, std::string message) {
    result->set_value({success, std::move(message)});
  };
  PipelineScheduler scheduler(1);
  scheduler.ScheduleTask(std::move(task));

  ASSERT_EQ(completed.wait_for(std::chrono::seconds(30)), std::future_status::ready);
  const auto [success, message] = completed.get();
  EXPECT_FALSE(success);
  EXPECT_TRUE(message.empty()) << message;
  EXPECT_TRUE(cancel_calls_seen);
  // Cancelled before Apply: no product renderer was created and no frame was rendered.
  EXPECT_EQ(exec->DebugCudaRenderer(), nullptr);
}

}  // namespace
}  // namespace alcedo

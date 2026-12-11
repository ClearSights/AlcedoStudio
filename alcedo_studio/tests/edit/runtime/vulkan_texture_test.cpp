//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <vector>

#include "color/color_encoding_math.h"
#include "edit/runtime/vulkan/vulkan_texture_pass.hpp"
#include "vulkan/vulkan_api_counters.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace alcedo {
namespace {

constexpr TextureDisplayEncoding kLinear709{color::ColorGamutId::Rec709, ColorUtils::EOTF::LINEAR};
const GraphValueId               kDisplayInput{NodeId{"texture_test"}, PortId{"input"}};
const GraphValueId               kDisplayOutput{NodeId{"texture_test"}, PortId{"output"}};

class VulkanTextureTest : public vulkan_workspace_test::VulkanWorkspaceFixture {
 protected:
  static auto Apply(const std::vector<float>& input, Extent2D extent, float amount,
                    TextureDisplayEncoding encoding = kLinear709, float scale = 1.0f)
      -> std::vector<float> {
    VulkanRenderDevice device;
    device.BeginRender();
    bool recorded = false;
    try {
      auto&       workspace = device.Workspace();
      auto& source    = workspace.AcquireImageForWrite(
          kDisplayInput, {extent.width, extent.height, TextureFormat::Rgba32f});
      workspace.Device().UploadTexture2D(source.Texture(), std::as_bytes(std::span(input)),
                                         device.CommandContext());
      workspace.AcquireImageForWrite(kDisplayOutput,
                                     {extent.width, extent.height, TextureFormat::Rgba32f});
      ResolvedRenderGeometry geometry;
      geometry.render_extent       = extent;
      geometry.render_to_reference = Matrix3x3::Scale(1.0f / scale, 1.0f / scale);
      const auto before            = vulkan::ReadVulkanApiCounters();
      recorded = RecordVulkanTexture(device, FrameSceneBinding::CachedImage(kDisplayInput),
                                     FrameSceneBinding::DisplayImage(kDisplayOutput), amount,
                                     geometry, encoding);
      const auto delta = vulkan::VulkanApiCounterDelta(before, vulkan::ReadVulkanApiCounters());
      EXPECT_EQ(recorded, amount != 0.0f);
      EXPECT_EQ(delta.dispatches, recorded ? 1U : 0U);
      EXPECT_EQ(delta.buffer_creations, 0U);
      EXPECT_EQ(delta.submits, 0U);
      device.EndRender();
      device.WaitIdle();
    } catch (...) {
      device.CancelRender();
      throw;
    }
    return vulkan_pass_test::DownloadImage(device, recorded ? kDisplayOutput : kDisplayInput);
  }
};

template <typename MakePixel>
auto MakeImage(Extent2D extent, MakePixel pixel) -> std::vector<float> {
  std::vector<float> result;
  result.reserve(static_cast<std::size_t>(extent.width) * extent.height * 4);
  for (std::uint32_t y = 0; y < extent.height; ++y) {
    for (std::uint32_t x = 0; x < extent.width; ++x) {
      const auto rgba = pixel(x, y);
      result.insert(result.end(), rgba.begin(), rgba.end());
    }
  }
  return result;
}

auto Contrast(const std::vector<float>& rgba, Extent2D extent, float period) -> double {
  double sum = 0.0;
  for (std::uint32_t x = 16; x < 144; ++x) {
    const auto index = (static_cast<std::size_t>(extent.width) * (extent.height / 2) + x) * 4;
    sum += std::log2(rgba.at(index)) * std::cos(2.0 * std::numbers::pi * x / period);
  }
  return sum;
}

TEST_F(VulkanTextureTest, SignedAmountsChangeMediumDetailAndPreserveFineAndBroadDetail) {
  constexpr Extent2D extent{161, 11};
  for (const float scale : {1.0f, 0.5f}) {
    for (const float reference_period : {2.0f, 8.0f, 64.0f}) {
      const float period = reference_period * scale;
      if (period < 2.0f) continue;
      SCOPED_TRACE(reference_period);
      SCOPED_TRACE(scale);
      const auto   input    = MakeImage(extent, [period](auto x, auto) {
        const float phase = 2.0f * std::numbers::pi_v<float> * static_cast<float>(x) / period;
        const float level = 0.4f * std::exp2(0.09f * std::cos(phase));
        return std::array{level, level, level, 0.6f};
      });
      const auto   enhanced = Apply(input, extent, 1.0f, kLinear709, scale);
      const auto   softened = Apply(input, extent, -1.0f, kLinear709, scale);
      const double baseline = Contrast(input, extent, period);
      if (reference_period == 8.0f) {
        EXPECT_GT(Contrast(enhanced, extent, period) / baseline, 1.15);
        EXPECT_LT(Contrast(softened, extent, period) / baseline, 0.85);
      } else {
        EXPECT_NEAR(Contrast(enhanced, extent, period) / baseline, 1.0, 0.05);
        EXPECT_NEAR(Contrast(softened, extent, period) / baseline, 1.0, 0.05);
      }
    }
  }
}

TEST_F(VulkanTextureTest, NeutralSkipsThePassAndConstantsPreserveEveryChannel) {
  for (const Extent2D extent : {Extent2D{1, 1}, Extent2D{33, 19}}) {
    const auto input = MakeImage(extent, [](auto, auto y) {
      return std::array{0.91f, 0.23f, 0.05f, 0.1f + static_cast<float>(y) / 32.0f};
    });
    EXPECT_EQ(Apply(input, extent, 0.0f), input);
    EXPECT_EQ(Apply(input, extent, 1.0f), input);
    EXPECT_EQ(Apply(input, extent, -1.0f), input);
  }
}

TEST_F(VulkanTextureTest, StrongContourStaysWithinFiveThousandthsOfAStop) {
  constexpr Extent2D extent{59, 17};
  const auto         input = MakeImage(extent, [](auto x, auto) {
    const float level = x < 29 ? 0.25f : 0.25f * std::exp2(0.5f);
    return std::array{level, level, level, 1.0f};
  });
  for (const auto amount : {-1.0f, 1.0f}) {
    const auto output = Apply(input, extent, amount);
    ASSERT_EQ(output.size(), input.size());
    for (std::size_t i = 0; i < input.size(); i += 4) {
      EXPECT_NEAR(std::log2(output[i] / input[i]), 0.0f, 0.005f);
    }
  }
}

TEST_F(VulkanTextureTest, EncodedSaturatedColorsRetainChromaticityAndHdrHeadroom) {
  constexpr Extent2D extent{99, 19};
  for (const auto eotf :
       {ColorUtils::EOTF::SRGB_PIECEWISE, ColorUtils::EOTF::ST2084, ColorUtils::EOTF::HLG}) {
    const auto transfer = static_cast<int>(eotf);
    SCOPED_TRACE(transfer);
    const auto input  = MakeImage(extent, [transfer](auto x, auto) {
      const float phase = std::numbers::pi_v<float> * static_cast<float>(x) / 4.0f;
      const float peak  = transfer == CE_TF_ST2084 ? 0.04f : 0.87f;
      const float level = peak * std::exp2(0.14f * std::cos(phase));
      return std::array{CeEncode(transfer, level), CeEncode(transfer, 0.25f * level),
                        CeEncode(transfer, 0.08f * level), 0.42f};
    });
    const auto output = Apply(input, extent, 1.0f, {color::ColorGamutId::Rec2020, eotf});
    vulkan_pass_test::ExpectFiniteImage("encoded Texture", output, extent.width, extent.height);
    vulkan_pass_test::ExpectInRange("encoded Texture", output, 0.0f, 1.0f);
    ASSERT_EQ(output.size(), input.size());
    EXPECT_NE(output, input);
    for (std::size_t i = 0; i < output.size(); i += 4) {
      const float red = CeDecode(transfer, output[i]);
      EXPECT_NEAR(CeDecode(transfer, output[i + 1]) / red, 0.25f, 4e-5f);
      EXPECT_NEAR(CeDecode(transfer, output[i + 2]) / red, 0.08f, 4e-5f);
      EXPECT_EQ(output[i + 3], input[i + 3]);
      if (transfer == CE_TF_ST2084) {
        EXPECT_GT(red * CE_PQ_PEAK_NITS, 100.0f);
      }
    }
  }
}

TEST_F(VulkanTextureTest, InvalidExtentAndTransferFailBeforeDispatch) {
  VulkanRenderDevice device;
  device.BeginRender();
  try {
    const TextureRequest extent{12, 8, TextureFormat::Rgba32f};
    (void)device.Workspace().AcquireImageForWrite(kDisplayInput, extent);
    (void)device.Workspace().AcquireImageForWrite(kDisplayOutput, extent);
    const auto             input  = FrameSceneBinding::CachedImage(kDisplayInput);
    const auto             output = FrameSceneBinding::DisplayImage(kDisplayOutput);
    ResolvedRenderGeometry geometry;
    geometry.render_extent = {12, 9};
    const auto before      = vulkan::ReadVulkanApiCounters();
    EXPECT_THROW(RecordVulkanTexture(device, input, output, 0.7f, geometry, kLinear709),
                 std::invalid_argument);
    geometry.render_extent = {12, 8};
    EXPECT_THROW(
        RecordVulkanTexture(device, input, output, 0.7f, geometry,
                            {color::ColorGamutId::Rec709, static_cast<ColorUtils::EOTF>(-1)}),
        std::invalid_argument);
    const auto delta = vulkan::VulkanApiCounterDelta(before, vulkan::ReadVulkanApiCounters());
    EXPECT_EQ(delta.dispatches, 0U);
    device.CancelRender();
  } catch (...) {
    device.CancelRender();
    throw;
  }
}

TEST_F(VulkanTextureTest, InvalidAmountFailsBeforeRecording) {
  VulkanRenderDevice     device;
  ResolvedRenderGeometry geometry;
  const auto             input  = FrameSceneBinding::CachedImage(kDisplayInput);
  const auto             output = FrameSceneBinding::DisplayImage(kDisplayOutput);
  EXPECT_THROW(RecordVulkanTexture(device, input, output, std::numeric_limits<float>::infinity(),
                                   geometry, kLinear709),
               std::invalid_argument);
  EXPECT_THROW(RecordVulkanTexture(device, input, output, -1.01f, geometry, kLinear709),
               std::invalid_argument);
}

}  // namespace
}  // namespace alcedo

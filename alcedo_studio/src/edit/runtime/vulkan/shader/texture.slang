//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "color/color_encoding_math.h"

[[vk::binding(0, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> source_image;
[[vk::binding(1, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> destination_image;
[[vk::binding(2, 0)]] [vk::image_format("r8")] RWTexture2D<float> mask_image;

struct TexturePush {
  uint64_t source;
  uint64_t destination;
  uint width;
  uint height;
  float scale_x;
  float scale_y;
  float amount;
  int transfer;
  float luma_r;
  float luma_g;
  float luma_b;
  float reference_white_scale;
  float grade_mix;
  uint has_mask;
};

static const int kGroupEdge = 8;
static const int kThreadCount = kGroupEdge * kGroupEdge;
// The three sequential filter radii sum to at most 2 + 4 + 8 pixels per axis.
static const int kMaxTileEdge = kGroupEdge + 2 * 14;
static const float kSpatialWeights[5] = {1.0f, 4.0f, 6.0f, 4.0f, 1.0f};
groupshared float log_light[kMaxTileEdge * kMaxTileEdge];
groupshared float horizontal_light[kMaxTileEdge * kMaxTileEdge];
groupshared float smoothed_light[kMaxTileEdge * kMaxTileEdge];

static float4 ReadSource(int2 pixel, TexturePush push) {
  const uint index = uint(pixel.y) * push.width + uint(pixel.x);
  return push.source == 0 ? source_image[pixel] : ((float4*)push.source)[index];
}

static float3 DecodeLight(float3 code, int transfer) {
  float3 light = float3(CeDecode(transfer, code.r), CeDecode(transfer, code.g),
                        CeDecode(transfer, code.b));
  if (transfer == CE_TF_HLG) {
    light *= CeHlgOotfGain(dot(light, float3(CE_BT2100_LUMA_R, CE_BT2100_LUMA_G,
                                            CE_BT2100_LUMA_B)));
  }
  return light;
}

static float3 EncodeLight(float3 light, int transfer) {
  if (transfer == CE_TF_HLG) {
    light *= CeHlgDisplayGain(light.r, light.g, light.b);
  }
  return float3(CeEncode(transfer, light.r), CeEncode(transfer, light.g),
                CeEncode(transfer, light.b));
}

static uint TileIndex(int2 pixel, int pitch) {
  return uint(pixel.y * pitch + pixel.x);
}

static void AddTap(uint tap, float spatial_weight, float center, bool horizontal, bool first,
                   inout float total, inout float weight_sum) {
  const float weight = spatial_weight *
      (1.0f - smoothstep(0.10f, 0.35f, abs(log_light[tap] - center)));
  const float sample = horizontal ? (first ? log_light[tap] : smoothed_light[tap])
                                  : horizontal_light[tap];
  total += weight * sample;
  weight_sum += weight;
}

// Filter only the rectangle required by subsequent stages. Each step removes its own halo
// from one axis. Clamp taps to real image pixels before reading prior stages.
static void FilterAxis(int lane, int2 tile_extent, int2 margin, int2 origin,
                       int2 image_extent, float spacing, bool horizontal, bool first) {
  const int2 filtered_extent = tile_extent - 2 * margin;
  const int stride = horizontal ? 1 : tile_extent.x;
  const int axis_origin = horizontal ? origin.x : origin.y;
  const int axis_max = (horizontal ? image_extent.x : image_extent.y) - 1;
  for (int i = lane; i < filtered_extent.x * filtered_extent.y; i += kThreadCount) {
    const int2 local = margin + int2(i % filtered_extent.x, i / filtered_extent.x);
    const int2 global = origin + local;
    if (any(global < 0) || any(global >= image_extent)) continue;
    const int axis = horizontal ? global.x : global.y;
    const int other = horizontal ? local.y * tile_extent.x : local.x;
    const uint index = TileIndex(local, tile_extent.x);
    const float center = log_light[index];
    float total = 0.0f;
    float weight = 0.0f;
    [unroll]
    for (int j = 0; j < 5; ++j) {
      const float offset = float(j - 2) * spacing;
      const int lower = int(floor(offset));
      const float fraction = offset - float(lower);
      const int tap = clamp(axis + lower, 0, axis_max) - axis_origin;
      AddTap(uint(other + tap * stride), kSpatialWeights[j] * (1.0f - fraction), center,
             horizontal, first, total, weight);
      if (fraction > 0.0f) {
        const int next = clamp(axis + lower + 1, 0, axis_max) - axis_origin;
        AddTap(uint(other + next * stride), kSpatialWeights[j] * fraction, center, horizontal,
               first, total, weight);
      }
    }
    const float result = total / weight;
    if (horizontal) {
      horizontal_light[index] = result;
    } else {
      smoothed_light[index] = result;
    }
  }
  GroupMemoryBarrierWithGroupSync();
}

static void FilterBand(int lane, int2 tile_extent, inout int2 margin, int2 origin,
                        int2 image_extent, float2 spacing, bool first) {
  margin.x += int(ceil(2.0f * spacing.x));
  FilterAxis(lane, tile_extent, margin, origin, image_extent, spacing.x, true, first);
  margin.y += int(ceil(2.0f * spacing.y));
  FilterAxis(lane, tile_extent, margin, origin, image_extent, spacing.y, false, first);
}

static float FineBandRms(int2 pixel, int2 origin, int2 extent, int pitch) {
  const int2 offsets[5] = {int2(0, 0), int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1)};
  float squared = 0.0f;
  [unroll]
  for (int i = 0; i < 5; ++i) {
    const uint index = TileIndex(clamp(pixel + offsets[i], int2(0), extent - 1) - origin, pitch);
    const float residual = log_light[index] - smoothed_light[index];
    squared += residual * residual;
  }
  return sqrt(0.2f * squared);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void texture_adjust_rgba32f(uint3 group: SV_GroupID, uint3 thread: SV_GroupThreadID,
                            uint lane: SV_GroupIndex, uniform TexturePush push) {
  const float2 scale = float2(push.scale_x, push.scale_y);
  const int2 radius = int2(ceil(2.0f * scale));
  const int2 pad = max(radius + int2(ceil(4.0f * scale)) + int2(ceil(8.0f * scale)), radius + 1);
  const int2 image_extent = int2(push.width, push.height);
  const int2 origin = int2(group.xy) * kGroupEdge - pad;
  const int2 tile_extent = kGroupEdge + 2 * pad;
  const int2 local = int2(thread.xy) + pad;
  const int2 pixel = origin + local;
  const bool inside = all(pixel < image_extent);
  const uint index = TileIndex(local, tile_extent.x);
  const float3 luma = float3(push.luma_r, push.luma_g, push.luma_b);
  for (int i = int(lane); i < tile_extent.x * tile_extent.y; i += kThreadCount) {
    const int2 tap = origin + int2(i % tile_extent.x, i / tile_extent.x);
    if (any(tap < 0) || any(tap >= image_extent)) continue;
    const float3 light = DecodeLight(ReadSource(tap, push).rgb, push.transfer);
    log_light[i] = log2(max(dot(luma, light) * push.reference_white_scale, 1.0f / 16384.0f));
  }
  GroupMemoryBarrierWithGroupSync();

  int2 margin = int2(0);
  FilterBand(int(lane), tile_extent, margin, origin, image_extent, scale, true);
  const float first = inside ? smoothed_light[index] : 0.0f;
  const float noise = inside && push.amount > 0.0f
      ? FineBandRms(pixel, origin, image_extent, tile_extent.x) : 0.0f;
  FilterBand(int(lane), tile_extent, margin, origin, image_extent, 2.0f * scale, false);
  const float second = inside ? smoothed_light[index] : 0.0f;
  FilterBand(int(lane), tile_extent, margin, origin, image_extent, 4.0f * scale, false);
  if (!inside) return;

  float detail = 0.7f * (first - second) + 0.3f * (second - smoothed_light[index]);
  if (push.amount > 0.0f) {
    detail *= smoothstep(0.25f * noise + 0.002f, 0.50f * noise + 0.004f, abs(detail));
  }
  const float gain = push.amount > 0.0f ? 0.80f : 0.75f;
  const float delta = clamp(gain * push.amount * detail, -0.25f, 0.25f);
  float4 result = ReadSource(pixel, push);
  const float coverage = push.grade_mix * (push.has_mask != 0u ? mask_image[pixel] : 1.0f);
  if (coverage > 0.0f && abs(delta) > 1e-6f) {
    const float3 light = DecodeLight(result.rgb, push.transfer);
    float factor = exp2(delta);
    if (delta > 0.0f && push.transfer != CE_TF_LINEAR) {
      // The HLG ceiling depends on the inverse OOTF of the whole pixel.
      const float hlg_gain = push.transfer == CE_TF_HLG
          ? CeHlgDisplayGain(light.r, light.g, light.b) : 1.0f;
      const float peak = max(light.r, max(light.g, light.b)) * hlg_gain;
      if (peak > 0.0f) {
        const float ceiling = push.transfer == CE_TF_HLG ? pow(1.0f / peak, 1.2f) : 1.0f / peak;
        factor = min(factor, max(1.0f, ceiling));
      }
    }
    const float3 filtered = EncodeLight(light * factor, push.transfer);
    result.rgb = coverage < 1.0f ? lerp(result.rgb, filtered, coverage) : filtered;
  }
  if (push.destination == 0) {
    destination_image[pixel] = result;
  } else {
    ((float4*)push.destination)[uint(pixel.y) * push.width + uint(pixel.x)] = result;
  }
}

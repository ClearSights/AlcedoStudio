//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/adjustment_ownership.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>

#include "edit/graph/copy_on_write.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"

namespace alcedo {
namespace {

auto OwnerName(AdjustmentParameterOwner owner) -> const char* {
  switch (owner) {
    case AdjustmentParameterOwner::ColorGrade:
      return "Color Grade";
    case AdjustmentParameterOwner::DrtPost:
      return "DRT/Post";
    case AdjustmentParameterOwner::Unsupported:
      return "an unsupported owner";
  }
  return "an unsupported owner";
}

}  // namespace

auto MutableAdjustmentModel(AdjustmentModelEntry& entry) -> IOperatorModel& {
  return UnshareForWrite(entry.model, [](const IOperatorModel& model) {
    return std::shared_ptr<IOperatorModel>(model.Clone());
  });
}

auto ColorGradeAdjustmentTypes() -> std::array<OperatorTypeId, 13> {
  return {type_ids::Cat02WhiteBalance(), type_ids::Exposure(), type_ids::Contrast(),
          type_ids::White(),             type_ids::Black(),    type_ids::Shadows(),
          type_ids::Highlights(),        type_ids::Curve(),    type_ids::Hls(),
          type_ids::Saturation(),        type_ids::Vibrance(), type_ids::ColorWheel(),
          type_ids::Lmt()};
}

auto DrtPostAdjustmentTypes() -> std::array<OperatorTypeId, 4> {
  return {type_ids::Clarity(), type_ids::Sharpen(), type_ids::Halation(), type_ids::FilmGrain()};
}

auto ColorGradeCompileOrder() -> std::array<OperatorTypeId, 13> {
  return {type_ids::Cat02WhiteBalance(),
          type_ids::Exposure(),
          type_ids::Contrast(),
          type_ids::White(),
          type_ids::Black(),
          type_ids::Shadows(),
          type_ids::Highlights(),
          type_ids::Curve(),
          type_ids::Hls(),
          type_ids::Saturation(),
          type_ids::Vibrance(),
          type_ids::ColorWheel(),
          type_ids::Lmt()};
}

auto ColorGradeCompileRank(const OperatorTypeId& type) -> std::uint32_t {
  const auto order = ColorGradeCompileOrder();
  for (std::uint32_t index = 0; index < order.size(); ++index) {
    if (type == order[index]) {
      return index;
    }
  }
  return static_cast<std::uint32_t>(order.size());
}

auto ColorGradeCompileGroupOf(const OperatorTypeId& type) -> ColorGradeCompileGroup {
  const auto rank = ColorGradeCompileRank(type);
  if (rank < ColorGradeCompileRank(type_ids::Shadows())) {
    return ColorGradeCompileGroup::BasicTone;
  }
  if (rank < ColorGradeCompileRank(type_ids::Curve())) {
    return ColorGradeCompileGroup::LocalTone;
  }
  return ColorGradeCompileGroup::Color;
}

auto ColorGradeCompileIndexOrder(std::span<const OperatorTypeId> types)
    -> std::vector<std::size_t> {
  std::vector<std::size_t> order;
  order.reserve(types.size());
  for (std::size_t index = 0; index < types.size(); ++index) {
    if (!IsColorGradeDetailAdjustment(types[index])) {
      order.push_back(index);
    }
  }
  std::stable_sort(order.begin(), order.end(), [&types](std::size_t lhs, std::size_t rhs) {
    return ColorGradeCompileRank(types[lhs]) < ColorGradeCompileRank(types[rhs]);
  });
  return order;
}

auto ColorGradeDetailType(std::string_view field) -> const OperatorTypeId* {
  if (field == "texture") return &type_ids::Texture();
  if (field == "clarity") return &type_ids::Clarity();
  if (field == "dehaze") return &type_ids::Dehaze();
  if (field == "sharpen") return &type_ids::Sharpen();
  return nullptr;
}

auto IsColorGradeDetailAdjustment(const OperatorTypeId& type) -> bool {
  return type == type_ids::Texture() || type == type_ids::Clarity() || type == type_ids::Dehaze() ||
         type == type_ids::Sharpen();
}

auto CanOwnAdjustment(const OperatorTypeId& type, AdjustmentParameterOwner owner) -> bool {
  return (owner != AdjustmentParameterOwner::Unsupported && OwnerOfAdjustment(type) == owner) ||
         (owner == AdjustmentParameterOwner::ColorGrade && IsColorGradeDetailAdjustment(type));
}

void ValidateColorGradeDetailNumber(std::string_view property, double value) {
  double min = -100.0;
  double max = 100.0;
  if (property == "amount") {
    min = 0.0;
  } else if (property == "radius") {
    min = 0.1;
    max = 64.0;
  } else if (property == "threshold") {
    min = 0.0;
    max = 1.0;
  }
  if (!std::isfinite(value) || value < min || value > max) {
    throw std::invalid_argument("Color Grade Detail value out of range: " + std::string{property});
  }
}

void ValidateColorGradeDetailParams(const OperatorTypeId& type, const nlohmann::json& params) {
  const auto validate = [&params](std::initializer_list<std::string_view> properties) {
    if (!params.is_object() || params.size() != properties.size()) {
      throw std::invalid_argument("Color Grade Detail requires complete model parameters");
    }
    for (const auto property : properties) {
      const auto value = params.find(property);
      if (value == params.end() || !value->is_number()) {
        throw std::invalid_argument("Color Grade Detail requires numeric " + std::string{property});
      }
      ValidateColorGradeDetailNumber(property, value->get<double>());
    }
  };
  if (type == type_ids::Sharpen()) {
    validate({"amount", "radius", "threshold"});
  } else if (type == type_ids::Dehaze()) {
    validate({DehazeTraits::kJsonKey});
  } else if (type == type_ids::Clarity()) {
    validate({ClarityTraits::kJsonKey});
  } else if (type == type_ids::Texture()) {
    validate({TextureTraits::kJsonKey});
  } else {
    throw std::invalid_argument("Unsupported Color Grade Detail adjustment");
  }
}

auto OwnerOfAdjustment(const OperatorTypeId& type) -> AdjustmentParameterOwner {
  for (const auto& owned : ColorGradeAdjustmentTypes()) {
    if (type == owned) {
      return AdjustmentParameterOwner::ColorGrade;
    }
  }
  if (type == type_ids::Dehaze()) {
    return AdjustmentParameterOwner::ColorGrade;
  }
  if (type == type_ids::Texture()) {
    return AdjustmentParameterOwner::DrtPost;
  }
  for (const auto& owned : DrtPostAdjustmentTypes()) {
    if (type == owned) {
      return AdjustmentParameterOwner::DrtPost;
    }
  }
  return AdjustmentParameterOwner::Unsupported;
}

auto AdjustmentInstanceSuffix(const OperatorTypeId& type) -> std::string {
  if (type == type_ids::Cat02WhiteBalance()) {
    return "cat02_wb";
  }
  if (type == type_ids::Hls()) {
    return "hls";
  }
  const std::string text{type.Text()};
  const auto        pos = text.rfind('.');
  if (pos == std::string::npos || pos + 1 >= text.size()) {
    return text;
  }
  return text.substr(pos + 1);
}

auto MakeAdjustmentInstanceId(const NodeId& node_id, const OperatorTypeId& type)
    -> AdjustmentInstanceId {
  return AdjustmentInstanceId{std::string{node_id.Value()} + "." + AdjustmentInstanceSuffix(type)};
}

void RequireAdjustmentOwner(const OperatorTypeId& type, AdjustmentParameterOwner expected,
                            std::string_view context) {
  const auto actual = OwnerOfAdjustment(type);
  if (CanOwnAdjustment(type, expected)) {
    return;
  }
  throw std::runtime_error(std::string{context} + ": " + std::string{type.Text()} +
                           " belongs to " + OwnerName(actual) + ", not " + OwnerName(expected));
}

void RequireCompleteDrtPostTypes(std::span<const OperatorTypeId> present,
                                 std::string_view                context) {
  const auto required = DrtPostAdjustmentTypes();
  std::array<bool, 4> seen{};
  bool                has_texture = false;
  for (const auto& type : present) {
    RequireAdjustmentOwner(type, AdjustmentParameterOwner::DrtPost, context);
    if (type == type_ids::Texture()) {
      if (has_texture) {
        throw std::runtime_error(std::string{context} + ": duplicate DRT/Post Texture");
      }
      has_texture = true;
      continue;
    }
    bool matched = false;
    for (std::size_t index = 0; index < required.size(); ++index) {
      if (type != required[index]) {
        continue;
      }
      if (seen[index]) {
        throw std::runtime_error(std::string{context} + ": duplicate DRT/Post adjustment " +
                                 std::string{type.Text()});
      }
      seen[index] = true;
      matched     = true;
      break;
    }
    if (!matched) {
      throw std::runtime_error(std::string{context} + ": unexpected DRT/Post adjustment " +
                               std::string{type.Text()});
    }
  }
  for (std::size_t index = 0; index < required.size(); ++index) {
    if (!seen[index]) {
      throw std::runtime_error(std::string{context} + ": missing DRT/Post adjustment " +
                               std::string{required[index].Text()});
    }
  }
}

}  // namespace alcedo

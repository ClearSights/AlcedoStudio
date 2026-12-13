//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QString>
#include <span>
#include <stdexcept>

#include "app/project_recovery_store.hpp"
#include "json.hpp"
#include "type/source_file_record.hpp"

namespace alcedo {

/// Use versioned CBOR for compact arrays and binary fields in project data operations.
inline auto EncodeProjectData(ProjectRecoveryOperation kind, nlohmann::json data)
    -> ProjectRecoveryRecord {
  data["version"]  = 1;
  const auto bytes = nlohmann::json::to_cbor(data);
  return {kind, QByteArray(reinterpret_cast<const char*>(bytes.data()), bytes.size())};
}

inline auto DecodeProjectData(const QByteArray& bytes) -> nlohmann::json {
  auto data = nlohmann::json::from_cbor(bytes.cbegin(), bytes.cend());
  if (data.at("version").get<int>() != 1) {
    throw std::runtime_error("Unsupported project data recovery record version");
  }
  return data;
}

inline auto EncodeSourceRecords(std::span<const SourceFileRecord> records) -> nlohmann::json {
  auto rows = nlohmann::json::array();
  for (const auto& r : records) {
    rows.push_back({r.element_id, r.byte_size, r.modified_ns, r.fingerprint.ToString(),
                    r.fingerprint_version, r.state,
                    r.missing_since ? nlohmann::json(*r.missing_since) : nlohmann::json(nullptr)});
  }
  return rows;
}

inline auto ReadSourceRecords(const nlohmann::json& rows) -> std::vector<SourceFileRecord> {
  std::vector<SourceFileRecord> result;
  result.reserve(rows.size());
  for (const auto& r : rows) {
    result.push_back(
        {r.at(0), r.at(1), r.at(2), Hash128::FromString(r.at(3).get<std::string>()), r.at(4),
         r.at(5), r.at(6).is_null() ? std::nullopt : std::optional{r.at(6).get<std::time_t>()}});
  }
  return result;
}

inline auto EncodeProjectPath(const std::filesystem::path& path) -> std::string {
  const auto text = path.u8string();
  return {reinterpret_cast<const char*>(text.data()), text.size()};
}

inline auto ReadProjectPath(const nlohmann::json& value) -> std::filesystem::path {
  const auto& text = value.get_ref<const std::string&>();
  return std::filesystem::path(
      std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

}  // namespace alcedo

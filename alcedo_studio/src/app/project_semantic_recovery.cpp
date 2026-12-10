//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_semantic_recovery.hpp"

#include <stdexcept>

#include "app/project_data_recovery.hpp"

namespace alcedo {
namespace {

using json = nlohmann::json;

auto EncodeModel(const SemanticModelRecord& m) -> json {
  return {m.model_key_,
          m.model_id_,
          m.revision_,
          m.embedding_dim_,
          m.image_size_,
          m.engine_id_,
          m.profile_id_,
          m.supported_text_languages_json_,
          m.prompt_config_hash_,
          m.asset_manifest_json_,
          m.active_};
}

auto ReadModel(const json& m) -> SemanticModelRecord {
  return {m.at(0), m.at(1), m.at(2), m.at(3), m.at(4), m.at(5),
          m.at(6), m.at(7), m.at(8), m.at(9), m.at(10)};
}

auto EncodeLabel(const SemanticImageLabelRecord& r) -> json {
  return {r.file_id_, r.model_key_,    r.label_,
          r.score_,   r.second_label_, r.second_score_ ? json(*r.second_score_) : json(nullptr),
          r.margin_,  r.confident_,    r.top_scores_json_};
}

auto ReadLabel(const json& r) -> SemanticImageLabelRecord {
  return {r.at(0), r.at(1), r.at(2),
          r.at(3), r.at(4), r.at(5).is_null() ? std::nullopt : std::optional{r.at(5).get<double>()},
          r.at(6), r.at(7), r.at(8)};
}

auto EncodeEmbedding(const SemanticImageEmbeddingRecord& r) -> json {
  return {r.file_id_, r.image_id_, r.model_key_, r.embedding_, r.thumbnail_resolution_};
}

auto ReadEmbedding(const json& r) -> SemanticImageEmbeddingRecord {
  return {r.at(0), r.at(1), r.at(2), r.at(3), r.at(4)};
}

template <typename Write>
auto CommitSemantic(ProjectRecoveryStore* recovery, json data, const Write& write,
                    std::string* error) -> bool {
  try {
    if (!recovery) {
      return write();
    }
    bool written = false;
    recovery->CommitGenerated([&]() -> std::optional<ProjectRecoveryRecord> {
      written = write();
      return written ? std::optional{EncodeProjectData(ProjectRecoveryOperation::kSemantic,
                                                       std::move(data))}
                     : std::nullopt;
    });
    return written;
  } catch (const std::exception& ex) {
    if (error) {
      *error = ex.what();
    }
    return false;
  }
}

}  // namespace

auto CommitSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                         const SemanticModelRecord& model, std::string* error) -> bool {
  return CommitSemantic(
      recovery, {{"op", "model"}, {"row", EncodeModel(model)}},
      [&] { return registry.UpsertModel(model, error); }, error);
}

auto ActivateSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                           const std::string& key, std::string* error) -> bool {
  return CommitSemantic(
      recovery, {{"op", "activate"}, {"key", key}},
      [&] { return registry.SetActiveModelKey(key, error); }, error);
}

auto ClearSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                        std::string* error) -> bool {
  return CommitSemantic(recovery, {{"op", "clear_active"}},
                        [&] { return registry.ClearActiveModel(error); }, error);
}

auto PurgeSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                        const std::string& key, std::string* error) -> bool {
  return CommitSemantic(
      recovery, {{"op", "purge"}, {"key", key}}, [&] { return registry.PurgeModel(key, error); },
      error);
}

auto CommitSemanticPrototypes(ProjectRecoveryStore* recovery, SemanticLabelStore& store,
                              std::span<const SemanticLabelPrototypeRecord> rows,
                              std::string*                                  error) -> bool {
  auto encoded = json::array();
  if (recovery) {
    for (const auto& r : rows) {
      encoded.push_back({r.model_key_, r.label_, r.prompt_config_hash_, r.embedding_});
    }
  }
  return CommitSemantic(
      recovery, {{"op", "prototypes"}, {"rows", std::move(encoded)}},
      [&] { return store.UpsertLabelPrototypes(rows, error); }, error);
}

auto CommitSemanticEmbeddings(ProjectRecoveryStore* recovery, SemanticEmbeddingStore& store,
                              std::span<const SemanticImageEmbeddingRecord> rows,
                              const SemanticLabelAssignmentOptions&         options,
                              std::vector<SemanticImageLabelRecord>* labels, std::string* error)
    -> bool {
  if (!recovery) {
    return store.UpsertImageEmbeddingsAndAssignLabels(rows, options, labels, error);
  }
  auto embedded = json::array();
  for (const auto& row : rows) {
    embedded.push_back(EncodeEmbedding(row));
  }
  json                                  data{{"op", "embeddings"}, {"rows", std::move(embedded)}};
  std::vector<SemanticImageLabelRecord> assigned;
  const auto                            write = [&] {
    if (!store.UpsertImageEmbeddingsAndAssignLabels(rows, options, &assigned, error)) {
      return false;
    }
    auto encoded = json::array();
    for (const auto& label : assigned) {
      encoded.push_back(EncodeLabel(label));
    }
    data["labels"] = std::move(encoded);
    return true;
  };
  try {
    bool written = false;
    recovery->CommitGenerated([&]() -> std::optional<ProjectRecoveryRecord> {
      written = write();
      if (!written) {
        return {};
      }
      return EncodeProjectData(ProjectRecoveryOperation::kSemantic, std::move(data));
    });
    if (written && labels) {
      *labels = std::move(assigned);
    }
    return written;
  } catch (const std::exception& ex) {
    if (error) {
      *error = ex.what();
    }
    return false;
  }
}

void ReplaySemanticRecord(Storage& storage, const QByteArray& payload) {
  const auto  data     = DecodeProjectData(payload);
  const auto  op       = data.at("op").get<std::string>();
  auto&       registry = storage.GetSemanticModelRegistry();
  std::string error;
  bool        success = false;
  if (op == "model") {
    success = registry.UpsertModel(ReadModel(data.at("row")), &error);
  } else if (op == "activate") {
    success = registry.SetActiveModelKey(data.at("key").get<std::string>(), &error);
  } else if (op == "clear_active") {
    success = registry.ClearActiveModel(&error);
  } else if (op == "purge") {
    success = registry.PurgeModel(data.at("key").get<std::string>(), &error);
  } else if (op == "prototypes") {
    std::vector<SemanticLabelPrototypeRecord> rows;
    for (const auto& r : data.at("rows")) {
      rows.push_back({r.at(0), r.at(1), r.at(2), r.at(3)});
    }
    success = storage.GetSemanticLabelStore().UpsertLabelPrototypes(rows, &error);
  } else if (op == "embeddings") {
    std::vector<SemanticImageEmbeddingRecord> rows;
    std::vector<SemanticImageLabelRecord>     labels;
    for (const auto& item : data.at("rows")) {
      rows.push_back(ReadEmbedding(item));
    }
    for (const auto& item : data.at("labels")) {
      labels.push_back(ReadLabel(item));
    }
    success = storage.GetSemanticEmbeddingStore().RestoreImageEmbeddings(rows, labels, &error);
  } else {
    throw std::runtime_error("Unknown semantic recovery operation");
  }
  if (!success) {
    throw std::runtime_error("Semantic project recovery failed: " + error);
  }
}

}  // namespace alcedo

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "app/project_recovery_store.hpp"
#include "sleeve/storage.hpp"

namespace alcedo {

/// Run model and result persistence before acknowledging the corresponding recovery record.
auto CommitSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                         const SemanticModelRecord& model, std::string* error) -> bool;
auto ActivateSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                           const std::string& key, std::string* error) -> bool;
auto ClearSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                        std::string* error) -> bool;
auto PurgeSemanticModel(ProjectRecoveryStore* recovery, SemanticModelRegistry& registry,
                        const std::string& key, std::string* error) -> bool;
auto CommitSemanticPrototypes(ProjectRecoveryStore* recovery, SemanticLabelStore& store,
                              std::span<const SemanticLabelPrototypeRecord> rows,
                              std::string*                                  error) -> bool;
auto CommitSemanticEmbeddings(ProjectRecoveryStore* recovery, SemanticEmbeddingStore& store,
                              std::span<const SemanticImageEmbeddingRecord> rows,
                              const SemanticLabelAssignmentOptions&         options,
                              std::vector<SemanticImageLabelRecord>* labels, std::string* error)
    -> bool;

/// Restore the exact stored embeddings and labels. This path calls only database owners.
void ReplaySemanticRecord(Storage& storage, const QByteArray& payload);

}  // namespace alcedo

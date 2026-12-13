//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <span>

#include "app/project_recovery_store.hpp"
#include "edit/mask/mask_asset.hpp"
#include "sleeve/storage.hpp"
#include "storage/store/edit_history/commit_graph_store.hpp"

namespace alcedo {

/// Encode the checkpoint labels, Version refs and commits absent from the stored roots.
/// Call while capture and writes are excluded, before committing the given materializations.
auto EncodeEditorCheckpoints(CommitGraphStore&                                  stored,
                             std::span<const CommitGraphMaterialization* const> materializations)
    -> std::optional<ProjectRecoveryRecord>;

/// Persist a content-addressed mask. The first insertion is durable before an edit refers to it.
void CommitEditorMaskAsset(Storage& storage, ProjectRecoveryStore* recovery,
                           const MaskAsset& asset);

/// Apply a verified project checkpoint or mask record through its storage owner.
void ReplayEditorCheckpoint(Storage& storage, const QByteArray& payload);
void ReplayEditorMaskAsset(Storage& storage, const QByteArray& payload);

/// Align editor files after project replay. A remaining suffix is committed before discarding
/// any bytes. Recovering into a copy leaves the source journal and its files intact.
void RecoverEditorJournals(Storage& storage, ProjectRecoveryStore& recovery, bool consume_source);

}  // namespace alcedo

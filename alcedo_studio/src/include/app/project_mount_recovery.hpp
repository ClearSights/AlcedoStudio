//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "app/image_pool_service.hpp"
#include "app/project_data_recovery.hpp"
#include "app/sleeve_service.hpp"
#include "type/mount_records.hpp"

namespace alcedo {

using MountRecoveryRecorder = std::function<void(const ProjectRecoveryStore::CommittedRecord&)>;

/// Serializes each completed mount operation with package capture.
void RecordMountMutation(const MountRecoveryRecorder&           recorder,
                         const std::function<nlohmann::json()>& mutation,
                         bool                                   schedule_publication = true);

/// Store the exact effect of a mount tree batch, including allocated folders and source state.
auto EncodeAppliedMountTree(SleeveServiceImpl& sleeve, const MountTreeChanges& tree,
                            const std::filesystem::path&                         root,
                            std::span<const std::pair<image_id_t, std::wstring>> locations,
                            std::span<const SourceFileRecord> sources) -> nlohmann::json;
auto EncodeMountLocations(std::span<const std::pair<image_id_t, std::wstring>> locations)
    -> nlohmann::json;

/// Apply one recorded mount operation without listing a directory or reading a source file.
void ReplayMountMutation(Storage& storage, SleeveServiceImpl& sleeve, ImagePoolService& images,
                         const nlohmann::json& data);

}  // namespace alcedo

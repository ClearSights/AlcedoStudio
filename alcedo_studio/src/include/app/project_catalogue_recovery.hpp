//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "app/project_data_recovery.hpp"
#include "app/project_service.hpp"
#include "utils/import/import_log.hpp"

namespace alcedo {

/// Record only the files, bindings, roots and source measurements accepted by this import.
auto EncodeImportedFiles(Storage& storage, const ImportLogSnapshot& log)
    -> std::optional<ProjectRecoveryRecord>;

/// Replay the catalogue operation through the live storage owners without reading a source file.
void ReplayCatalogueRecord(ProjectService& project, const QByteArray& payload);

}  // namespace alcedo

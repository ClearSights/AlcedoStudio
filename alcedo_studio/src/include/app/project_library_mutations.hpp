//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "app/project_service.hpp"

namespace alcedo {

enum class LibraryFolderChange { kCreate, kRename, kMove, kDelete };
enum class LibraryTextField { kCaption, kRatingReason };

/// Apply Library changes through their existing owners. The project journal serializes
/// capture with the operation and records the committed ids before success is returned.
auto CommitLibraryFolder(ProjectService& project, LibraryFolderChange change,
                         const std::filesystem::path& path,
                         const std::filesystem::path& argument = {}) -> AlbumFolderEditResult;
auto CommitLibraryLinks(ProjectService& project, sl_element_id_t folder,
                        const std::vector<sl_element_id_t>& ids) -> AlbumDeleteResult;
auto CommitLibraryRemoval(ProjectService& project, sl_element_id_t folder,
                          const std::vector<sl_element_id_t>& ids) -> AlbumDeleteResult;
void CommitLibraryMark(ProjectService& project, sl_element_id_t element, image_id_t image,
                       std::optional<ColorLabel> color, bool on);
void CommitLibraryHdrFlag(ProjectService& project, sl_element_id_t element, image_id_t image,
                          bool is_hdr);
void CommitLibraryText(ProjectService& project, sl_element_id_t file, LibraryTextField field,
                       const std::string& value);

/// Restore a Library record into the fresh project before attaching the active journal.
void ReplayLibraryRecord(ProjectService& project, const QByteArray& payload);

}  // namespace alcedo

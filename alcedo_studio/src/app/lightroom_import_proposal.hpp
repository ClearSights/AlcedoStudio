// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#pragma once

#include <compare>

#include "app/lightroom_catalog_import_service.hpp"
#include "storage/mapper/duckorm/duckdb_types.hpp"

namespace alcedo {

/// Existing Folder ID or position of a folder to create during this import.
struct LightroomFolderTarget {
  sl_element_id_t            existing = kLibraryRootFolderId;
  std::optional<std::size_t> creation;
  auto                       operator<=>(const LightroomFolderTarget&) const = default;
};

enum class LightroomIdentityKind {
  kCatalogGroup,
  kCollectionSet,
  kCollection,
  kFolderStack,
  kCollectionStack,
  kRating,
  kFlag
};

auto LightroomIdentityName(LightroomIdentityKind kind) -> const char*;

struct LightroomFolderWrite {
  LightroomIdentityKind        kind;
  LightroomId                  source_id;
  LightroomFolderTarget        parent;
  file_name_t                  name;
  std::vector<sl_element_id_t> files;
  bool                         operator==(const LightroomFolderWrite&) const = default;
};

struct LightroomMarkEvaluation {
  std::string     source_uuid;
  sl_element_id_t file;
  PhotoMarkWrite  write;
  bool            record_rating;
  bool            record_flag;
  bool            operator==(const LightroomMarkEvaluation&) const = default;
};

struct LightroomStackWrite {
  std::string                          source_uuid;
  std::optional<LightroomFolderTarget> collection;
  sl_element_id_t                      cover;
  std::vector<sl_element_id_t>         members;
  std::optional<std::string>           existing;
  bool                                 operator==(const LightroomStackWrite&) const = default;
};

struct LightroomImportProposal {
  LightroomImportCounts                counts;
  std::vector<LightroomImportOmission> omissions;
  std::optional<LightroomFolderTarget> catalog_group;
  std::vector<LightroomFolderWrite>    folders;
  std::vector<LightroomMarkEvaluation> marks;
  std::vector<LightroomStackWrite>     stacks;

  [[nodiscard]] bool                   HasChanges() const {
    return !folders.empty() || !marks.empty() || !stacks.empty();
  }
  bool operator==(const LightroomImportProposal&) const = default;
};

/// Compare the same immutable source against the live owners on the caller's transaction.
auto ProposeLightroomImport(duckdb_connection& connection, FileSystem& filesystem,
                            const ImagePoolService::PhotoMarks& marks,
                            const LightroomCatalog& catalog, const std::wstring& catalog_name)
    -> LightroomImportProposal;

}  // namespace alcedo

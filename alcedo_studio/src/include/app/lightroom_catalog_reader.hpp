// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "image/photo_flag.hpp"

namespace alcedo {

using LightroomId = std::int64_t;

enum class LightroomRecordKind { kPhoto, kCollection, kFolderStack, kCollectionStack };
enum class LightroomRecordProblem { kInvalidData, kVirtualCopy, kUnsupportedCollection };

/// A source record to omit and the catalog IDs available for reporting it.
struct LightroomCatalogIssue {
  LightroomRecordKind        kind;
  LightroomRecordProblem     problem;
  std::optional<LightroomId> record_id;
  std::optional<LightroomId> member_id;
  std::string                reason;
  /// A malformed original can still claim a valid path. Use the claim to detect ambiguity.
  std::filesystem::path      original_path{};
};

struct LightroomPhoto {
  LightroomId           id;
  std::string           uuid;
  std::filesystem::path original_path;
  std::optional<int>    rating;  ///< One to five stars when the source supplies an action.
  PhotoFlag             flag;
};

struct LightroomCollection {
  LightroomId                id;
  std::optional<LightroomId> parent_id;
  std::string                name;
  enum class Kind { kRegular, kSet } kind;
  std::vector<LightroomId> photos;
};

struct LightroomStack {
  LightroomId                id;
  std::string                uuid;
  std::optional<LightroomId> collection_id;  ///< Empty for a folder stack.
  LightroomId                cover;
  std::vector<LightroomId>   photos;  ///< Saved Lightroom order, independent of the cover field.
};

/// Source facts captured in one SQLite read transaction. Holds no live database or project state.
struct LightroomCatalog {
  std::string                        id;
  std::int64_t                       database_version;
  std::vector<LightroomPhoto>        photos;
  std::vector<LightroomCollection>   collections;
  std::vector<LightroomStack>        stacks;
  std::vector<LightroomCatalogIssue> issues;
};

/// Read the selected catalog on the calling thread. Never opens original photos. Throws
/// std::runtime_error for open, SQLite read, or schema failures. Reports invalid rows in issues.
[[nodiscard]] auto ReadLightroomCatalog(const std::filesystem::path& path) -> LightroomCatalog;

}  // namespace alcedo

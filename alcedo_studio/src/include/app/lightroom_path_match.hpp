// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#pragma once

#include <optional>
#include <span>
#include <unordered_map>

#include "app/lightroom_catalog_reader.hpp"
#include "storage/store/sleeve/element_store.hpp"
#include "type/type.hpp"

namespace alcedo {

enum class LightroomPathMatchStatus {
  kMatched,
  kUnmatched,
  kAmbiguousCatalogPath,
  kAmbiguousProjectPath,
  kInvalidCatalogPhoto,
  kVirtualCopy,
  kMissingCatalogPhoto,
};

struct LightroomPathMatch {
  LightroomPathMatchStatus       status;
  std::optional<sl_element_id_t> file_id;
};

struct LightroomPathMatches {
  std::unordered_map<LightroomId, LightroomPathMatch> photos;

  /// Interpret a Collection or stack member ID using the same result as the photo match.
  [[nodiscard]] auto ForPhoto(LightroomId id) const -> LightroomPathMatch;
};

/// Match unique native absolute paths to live project Files using one ElementStore read.
/// This operation compares stored paths. It does not access originals or update either database.
[[nodiscard]] auto MatchLightroomCatalogPaths(const LightroomCatalog& catalog,
                                              const ElementStore& elements) -> LightroomPathMatches;
/// Compare against the path rows already read on a shared transaction.
[[nodiscard]] auto MatchLightroomCatalogPaths(const LightroomCatalog&           catalog,
                                              std::span<const FileOriginalPath> project_files)
    -> LightroomPathMatches;

}  // namespace alcedo

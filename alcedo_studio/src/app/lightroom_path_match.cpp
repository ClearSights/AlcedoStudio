// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "app/lightroom_path_match.hpp"

#include <filesystem>
#include <unordered_set>

#include "utils/file/source_file.hpp"

namespace alcedo {

auto LightroomPathMatches::ForPhoto(LightroomId id) const -> LightroomPathMatch {
  const auto found = photos.find(id);
  if (found != photos.end()) return found->second;
  return {LightroomPathMatchStatus::kMissingCatalogPhoto, std::nullopt};
}

auto MatchLightroomCatalogPaths(const LightroomCatalog& catalog, const ElementStore& elements)
    -> LightroomPathMatches {
  return MatchLightroomCatalogPaths(catalog, elements.ReadOriginalFilePaths());
}

auto MatchLightroomCatalogPaths(const LightroomCatalog&           catalog,
                                std::span<const FileOriginalPath> project_files)
    -> LightroomPathMatches {
  using enum LightroomPathMatchStatus;
  using PathKey = std::filesystem::path::string_type;

  std::unordered_map<PathKey, std::optional<sl_element_id_t>> project_paths;
  for (const auto& entry : project_files) {
    if (!entry.path.is_absolute()) continue;
    auto [position, inserted] = project_paths.try_emplace(SourcePathKey(entry.path), entry.file_id);
    if (!inserted) position->second.reset();
  }

  struct CatalogPath {
    LightroomId first;
    bool        ambiguous = false;
  };
  std::unordered_map<PathKey, CatalogPath> catalog_paths;
  catalog_paths.reserve(catalog.photos.size());

  LightroomPathMatches matches;
  matches.photos.reserve(catalog.photos.size());
  for (const auto& photo : catalog.photos) {
    if (!photo.original_path.is_absolute()) {
      matches.photos.emplace(photo.id, LightroomPathMatch{kInvalidCatalogPhoto, std::nullopt});
      continue;
    }
    auto [position, inserted] =
        catalog_paths.try_emplace(SourcePathKey(photo.original_path), CatalogPath{photo.id});
    if (!inserted) {
      position->second.ambiguous = true;
      matches.photos.emplace(photo.id, LightroomPathMatch{kAmbiguousCatalogPath, std::nullopt});
    }
  }
  std::unordered_set<PathKey> invalid_original_paths;
  for (const auto& issue : catalog.issues) {
    if (issue.kind != LightroomRecordKind::kPhoto) continue;
    const auto status =
        issue.problem == LightroomRecordProblem::kVirtualCopy ? kVirtualCopy : kInvalidCatalogPhoto;
    if (issue.record_id) {
      matches.photos.emplace(*issue.record_id, LightroomPathMatch{status, std::nullopt});
    }
    if (status == kInvalidCatalogPhoto && issue.original_path.is_absolute()) {
      invalid_original_paths.insert(SourcePathKey(issue.original_path));
    }
  }
  for (const auto& [path, source] : catalog_paths) {
    LightroomPathMatch match{kUnmatched, std::nullopt};
    const auto         destination = project_paths.find(path);
    if (source.ambiguous || invalid_original_paths.contains(path)) {
      match.status = kAmbiguousCatalogPath;
    } else if (destination != project_paths.end()) {
      match = destination->second ? LightroomPathMatch{kMatched, destination->second}
                                  : LightroomPathMatch{kAmbiguousProjectPath, std::nullopt};
    }
    matches.photos.emplace(source.first, match);
  }
  return matches;
}

}  // namespace alcedo

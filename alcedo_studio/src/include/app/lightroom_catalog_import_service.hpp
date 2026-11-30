// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/image_pool_service.hpp"
#include "app/lightroom_catalog_reader.hpp"
#include "app/sleeve_service.hpp"
#include "type/type.hpp"

namespace alcedo {

struct LightroomImportCounts {
  std::size_t matched_photos                                 = 0;
  std::size_t unmatched_photos                               = 0;
  std::size_t ambiguous_paths                                = 0;
  std::size_t ratings                                        = 0;
  std::size_t picks                                          = 0;
  std::size_t delete_marks                                   = 0;
  std::size_t retained_ratings                               = 0;
  std::size_t retained_flags                                 = 0;
  std::size_t collections                                    = 0;
  std::size_t collection_sets                                = 0;
  std::size_t collection_links                               = 0;
  std::size_t folder_stacks                                  = 0;
  std::size_t collection_stacks                              = 0;
  std::size_t partial_folder_stacks                          = 0;
  std::size_t skipped_stacks                                 = 0;
  std::size_t existing_stacks                                = 0;
  bool        operator==(const LightroomImportCounts&) const = default;
};

struct LightroomImportOmission {
  LightroomRecordKind        kind;
  std::optional<LightroomId> record;
  std::optional<LightroomId> member;
  std::string                reason;
  bool                       operator==(const LightroomImportOmission&) const = default;
};

struct LightroomImportProposal;

/// Owns the source facts and confirmed operations across the review UI lifetime. The proposal
/// records only intended writes and diagnostics. Apply replaces it if the live proposal differs.
class LightroomCatalogImportReview {
 public:
  [[nodiscard]] auto Counts() const -> const LightroomImportCounts&;
  [[nodiscard]] auto Omissions() const -> const std::vector<LightroomImportOmission>&;
  [[nodiscard]] auto CatalogName() const -> const std::wstring& { return catalog_name_; }
  [[nodiscard]] bool HasChanges() const;

 private:
  friend class LightroomCatalogImportService;
  LightroomCatalogImportReview() = default;
  std::weak_ptr<Storage>                         project_;
  LightroomCatalog                               catalog_;
  std::wstring                                   catalog_name_;
  std::shared_ptr<const LightroomImportProposal> proposal_;
};

struct LightroomImportResult {
  enum class Status { kApplied, kReviewChanged, kNoChanges };
  Status                         status = Status::kNoChanges;
  LightroomImportCounts          counts;
  std::optional<sl_element_id_t> catalog_group;
  std::vector<sl_element_id_t>   changed_files;
  std::vector<sl_element_id_t>   created_folders;
  std::vector<std::string>       created_stacks;
};

/// Project-owned synchronous import operations. Run on a caller-owned worker. Inspection
/// retains no locks or connections. Apply rechecks the proposal and either returns a revised
/// review or commits one project write. Errors propagate after rollback.
class LightroomCatalogImportService {
 public:
  LightroomCatalogImportService(std::shared_ptr<Storage>           storage,
                                std::shared_ptr<SleeveServiceImpl> sleeve,
                                std::shared_ptr<ImagePoolService>  images);
  [[nodiscard]] auto Inspect(const std::filesystem::path& catalog) -> LightroomCatalogImportReview;
  [[nodiscard]] auto Apply(LightroomCatalogImportReview& confirmed) -> LightroomImportResult;

 private:
  std::shared_ptr<Storage>           storage_;
  std::shared_ptr<SleeveServiceImpl> sleeve_;
  std::shared_ptr<ImagePoolService>  images_;
};

}  // namespace alcedo

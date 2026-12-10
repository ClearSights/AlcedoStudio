//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QByteArray>
#include <QString>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "app/project_package_backend.hpp"

namespace alcedo {

/// A stable image id and its committed rating. Subsequent owners add their own record formats.
struct ProjectRatingRecoveryRecord {
  uint64_t image_id;
  uint8_t rating;
};

/// Operations with their own versioned payloads. The first journal format also has ratings.
enum class ProjectRecoveryOperation : uint8_t {
  kRating = 1,
  kLibrary = 2,
  kEditorCheckpoint = 3,
  kMaskAsset = 4,
  kCatalogue = 5,
  kSemantic = 6,
};

struct ProjectRecoveryRecord {
  ProjectRecoveryOperation operation;
  QByteArray payload;
  /// Scan timestamps remain recoverable without starting an otherwise unnecessary publication.
  bool                     schedule_publication = true;
};

/// A package identity and the journal byte offset through which its database was captured.
struct ProjectRecoveryPublication {
  uint64_t checksum;
  uint64_t offset;
  bool operator==(const ProjectRecoveryPublication&) const = default;
};

/// Permanent local record of one project runtime. The package checksums refer to verified bytes.
struct ProjectRecoveryEntry {
  std::filesystem::path directory;
  std::filesystem::path package_path;
  std::string project_uuid;
  std::optional<uint64_t> base_checksum;
  std::optional<ProjectRecoveryPublication> published;
  std::optional<ProjectRecoveryPublication> prepared;
};

struct ProjectRecoveryInput {
  /// Empty when the base is a new project's empty database.
  std::filesystem::path package;
  uint64_t offset = 0;
  bool conflicts = false;
};

/// One runtime's durable replay journal and the immutable package it was opened from.
/// Registry operations serialize base retention. Mutation, append, and capture share a lock.
class ProjectRecoveryStore {
 public:
  using Mutation = std::function<void()>;
  using DurableChangeObserver = std::function<void()>;
  using ReplayRating = std::function<void(ProjectRatingRecoveryRecord)>;
  using ReplayRecord = std::function<void(const ProjectRecoveryRecord&)>;
  using CommittedRecord = std::function<std::optional<ProjectRecoveryRecord>()>;

  [[nodiscard]] static auto DefaultRoot() -> std::filesystem::path;
  /// A fresh local entry takes ownership of a verified private package already on the root volume.
  /// New projects supply no base package and retain the provided UUID for empty initialization.
  [[nodiscard]] static auto Create(const std::filesystem::path& root,
                                  const std::filesystem::path& package, std::string uuid,
                                  std::filesystem::path staged_base = {},
                                  std::optional<uint64_t> base_checksum = {})
      -> std::shared_ptr<ProjectRecoveryStore>;

  /// Find unlocked entries with pending records for a package. A damaged entry is retained.
  [[nodiscard]] static auto Discover(const std::filesystem::path& root,
                                    const std::filesystem::path& package)
      -> std::vector<ProjectRecoveryEntry>;
  /// Acquire an abandoned entry again. Validates the journal and trims a partial final frame.
  [[nodiscard]] static auto Open(const std::filesystem::path& root,
                                const ProjectRecoveryEntry& candidate)
      -> std::shared_ptr<ProjectRecoveryStore>;

  /// Select the exact on-disk publication or the saved base. A caller must ask before recovering
  /// from the base when the disk package differs from every recorded publication.
  [[nodiscard]] auto SelectInput(std::optional<uint64_t> disk_checksum) const
      -> ProjectRecoveryInput;
  /// Confirm a verified package when its replacement finished before the record was updated.
  void AdoptVerifiedPublication(std::optional<uint64_t> checksum);
  [[nodiscard]] auto project_uuid() const -> const std::string& { return entry_.project_uuid; }
  [[nodiscard]] auto journal_path() const -> std::filesystem::path;
  [[nodiscard]] auto editor_journal_directory() const -> std::filesystem::path;
  [[nodiscard]] bool HasEditorJournalRecords() const;

  /// Run the storage owner operation, then append and flush its validated recovery record.
  /// Every later mutation and capture fails until a failed append is retried successfully.
  void CommitRating(ProjectRatingRecoveryRecord record, const Mutation& mutation);
  /// Append a known record after the owner succeeds, under the same lock as capture.
  void Commit(const ProjectRecoveryRecord& record, const Mutation& mutation);
  /// Let the owner return the committed values (such as allocated ids) under the capture lock.
  /// A refused operation returns no record. Prepare any variable-size input before mutating.
  void CommitGenerated(const CommittedRecord& mutation);
  /// Flush the same record again without running its database mutation a second time.
  void RetryAppend();
  /// Install the writer's scheduler. Calls it under the commit lock, including for a recovered
  /// unpublished suffix. The observer schedules work without waiting for the writer.
  void               ObserveDurableChanges(DurableChangeObserver observer);
  /// Imports write their history roots before publishing the associated files. Wait for all
  /// such jobs to finish before copying the database and bind the exact durable journal offset.
  void               BeginImport();
  void               EndImport();
  void               WakeCaptureWaiters();
  [[nodiscard]] auto Capture(const Mutation& capture, const std::atomic<bool>* stop = nullptr)
      -> uint64_t;
  /// Persist the prepared pair before replacement and the published pair after it succeeds.
  void RecordPrepared(ProjectRecoveryPublication publication);
  void RecordPublished(ProjectRecoveryPublication publication);
  /// Replay complete records after a verified offset through the original storage owners.
  void Replay(uint64_t offset, const ReplayRating& apply) const;
  void ReplayRecords(uint64_t offset, const ReplayRecord& apply) const;
  static auto DecodeRating(const QByteArray& payload) -> ProjectRatingRecoveryRecord;
  /// Retire when fully published, or after an explicitly recovered copy has opened.
  void Retire(bool recovered_copy = false);

 private:
  ProjectRecoveryStore(std::filesystem::path root, ProjectRecoveryEntry entry,
                       project_pack::ProjectWorkspaceLock lock);
  void AppendPending();
  void RequireReady() const;
  void WriteEntry(const ProjectRecoveryEntry& entry) const;

  const std::filesystem::path root_;
  ProjectRecoveryEntry entry_;
  project_pack::ProjectWorkspaceLock owner_;
  mutable std::mutex mutex_;
  std::condition_variable            imports_finished_;
  std::size_t                        imports_in_progress_ = 0;
  uint64_t durable_offset_ = 0;
  QByteArray pending_;
  bool                               pending_schedules_publication_ = false;
  DurableChangeObserver              durable_change_observer_;
};

}  // namespace alcedo

// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "app/lightroom_catalog_import_service.hpp"

#include <QUuid>
#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

#include "lightroom_import_proposal.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/mapper/duckorm/duckdb_statement.hpp"
#include "storage/store/sleeve/photo_stack_store.hpp"
#include "storage/store/storage_session.hpp"

namespace alcedo {
namespace {
using Kind = LightroomIdentityKind;

/// Keep only the inverse of each new folder edge. Existing dirty nodes stay with FileSystem.
class CollectionCreations {
 public:
  CollectionCreations(FileSystem& filesystem, std::size_t count) : filesystem_(filesystem) {
    folders_.reserve(count);
    parents_.reserve(count);
    prior_states_.reserve(count);
  }

  auto Resolve(LightroomFolderTarget target) const -> sl_element_id_t {
    return target.creation ? folders_.at(*target.creation)->element_id_ : target.existing;
  }

  auto Add(const LightroomFolderWrite& write) -> sl_element_id_t {
    const auto parent = Resolve(write.parent);
    const auto prior  = filesystem_.Get(parent)->SyncState();
    auto       folder = filesystem_.CreateFolderIn(parent, write.name);
    folders_.push_back(folder);
    parents_.push_back(parent);
    prior_states_.push_back(prior);
    if (filesystem_.LinkFilesToFolder(write.files, folder->element_id_).size() !=
        write.files.size())
      throw std::runtime_error("A Lightroom Collection member is no longer a live File");
    return folder->element_id_;
  }

  void Stage(duckdb_connection& connection) const {
    ElementStore::StageNewFolders(connection, folders_, parents_);
  }

  void Undo() {
    for (std::size_t i = folders_.size(); i > 0; --i) {
      filesystem_.UndoFolderCreation(parents_[i - 1], static_cast<SleeveFolder&>(*folders_[i - 1]),
                                     prior_states_[i - 1]);
    }
  }

 private:
  FileSystem&                                 filesystem_;
  std::vector<std::shared_ptr<SleeveElement>> folders_;
  std::vector<sl_element_id_t>                parents_;
  std::vector<SyncFlag>                       prior_states_;
};

/// Bind all identities to the same locked transaction that writes their destination rows.
class ImportIdentities {
 public:
  ImportIdentities(duckdb_connection& connection, const std::string& catalog)
      : catalog_(catalog),
        statement_(connection, "INSERT INTO LightroomImportIdentity VALUES (?, ?, ?, ?)") {}

  void Insert(Kind kind, std::string_view source, std::string_view destination) {
    statement_.Bind(1, catalog_);
    statement_.Bind(2, LightroomIdentityName(kind));
    statement_.Bind(3, source);
    statement_.Bind(4, destination);
    statement_.Execute();
  }

 private:
  const std::string& catalog_;
  duckorm::Statement statement_;
};

/// Write the confirmed actions. Stage folder links and marks before stack writes so a stack
/// failure exercises the same rollback as a failure at any earlier owner.
void StageImport(duckdb_connection& connection, CollectionCreations& folders,
                 const LightroomImportProposal& proposal, const std::string& catalog,
                 std::vector<PhotoMarkWrite>& marks, LightroomImportResult& result) {
  ImportIdentities identities(connection, catalog);
  for (const auto& write : proposal.folders) {
    const auto folder = folders.Add(write);
    result.created_folders.push_back(folder);
    result.changed_files.insert(result.changed_files.end(), write.files.begin(), write.files.end());
    identities.Insert(write.kind, std::to_string(write.source_id), std::to_string(folder));
  }
  folders.Stage(connection);
  if (proposal.catalog_group) result.catalog_group = folders.Resolve(*proposal.catalog_group);

  for (const auto& evaluation : proposal.marks) {
    if (evaluation.write.rating || evaluation.write.flag) {
      marks.push_back(evaluation.write);
      result.changed_files.push_back(evaluation.file);
    }
    if (evaluation.record_rating) {
      identities.Insert(Kind::kRating, evaluation.source_uuid, std::to_string(evaluation.file));
    }
    if (evaluation.record_flag) {
      identities.Insert(Kind::kFlag, evaluation.source_uuid, std::to_string(evaluation.file));
    }
  }
  ImageStore::StagePhotoMarks(connection, marks);

  for (const auto& write : proposal.stacks) {
    auto stack = write.existing;
    if (!stack) {
      stack = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
      const PhotoStackScope scope =
          write.collection ? PhotoStackScope{folders.Resolve(*write.collection)} : std::nullopt;
      PhotoStackStore::InsertImportedStack(connection, *stack, write.members, write.cover, scope);
      result.created_stacks.push_back(*stack);
      result.changed_files.insert(result.changed_files.end(), write.members.begin(),
                                  write.members.end());
    }
    identities.Insert(write.collection ? Kind::kCollectionStack : Kind::kFolderStack,
                      write.source_uuid, *stack);
  }
  std::ranges::sort(result.changed_files);
  const auto duplicates = std::ranges::unique(result.changed_files);
  result.changed_files.erase(duplicates.begin(), duplicates.end());
}

}  // namespace

auto LightroomCatalogImportReview::Counts() const -> const LightroomImportCounts& {
  return proposal_->counts;
}

auto LightroomCatalogImportReview::Omissions() const
    -> const std::vector<LightroomImportOmission>& {
  return proposal_->omissions;
}

bool LightroomCatalogImportReview::HasChanges() const { return proposal_->HasChanges(); }

LightroomCatalogImportService::LightroomCatalogImportService(
    std::shared_ptr<Storage> storage, std::shared_ptr<SleeveServiceImpl> sleeve,
    std::shared_ptr<ImagePoolService> images)
    : storage_(std::move(storage)), sleeve_(std::move(sleeve)), images_(std::move(images)) {
  if (!storage_ || !sleeve_ || !images_)
    throw std::invalid_argument("Lightroom import requires a live project");
}

auto LightroomCatalogImportService::Inspect(const std::filesystem::path& catalog)
    -> LightroomCatalogImportReview {
  LightroomCatalogImportReview review;
  review.project_      = storage_;
  review.catalog_      = ReadLightroomCatalog(catalog);
  review.catalog_name_ = catalog.stem().wstring();
  sleeve_->Write_NoSync<void>([&](FileSystem& fs) {
    images_->WithPhotoMarks([&](const ImagePoolService::PhotoMarks& marks) {
      auto                 session    = storage_->OpenSession();
      auto&                connection = session.Connection();
      duckorm::Transaction transaction(connection);
      ElementStore::StageSync(connection, fs.DirtyElements());
      review.proposal_ = std::make_shared<LightroomImportProposal>(
          ProposeLightroomImport(connection, fs, marks, review.catalog_, review.catalog_name_));
      // The transaction rolls back the staged view of pending Sleeve changes.
    });
  });
  return review;
}

auto LightroomCatalogImportService::Apply(LightroomCatalogImportReview& confirmed)
    -> LightroomImportResult {
  if (confirmed.project_.lock() != storage_)
    throw std::invalid_argument("Lightroom review belongs to a different project");
  LightroomImportResult result;
  // Each existing writer holds at most one owner lock before joining storage. Take Sleeve,
  // then image pool, then the shared database lock. Keep both owners locked through publication.
  sleeve_->Write_NoSync<void>([&](FileSystem& fs) {
    images_->WithPhotoMarks([&](ImagePoolService::PhotoMarks& marks) {
      auto                                        session    = storage_->OpenSession();
      auto&                                       connection = session.Connection();
      std::optional<CollectionCreations>          folders;
      std::vector<PhotoMarkWrite>                 image_changes;
      std::vector<std::shared_ptr<SleeveElement>> written;
      try {
        duckorm::Transaction transaction(connection);
        ElementStore::StageSync(connection, fs.DirtyElements());
        auto live     = ProposeLightroomImport(connection, fs, marks, confirmed.catalog_,
                                               confirmed.catalog_name_);
        result.counts = live.counts;
        if (live != *confirmed.proposal_) {
          confirmed.proposal_ = std::make_shared<LightroomImportProposal>(std::move(live));
          result.status       = LightroomImportResult::Status::kReviewChanged;
          return;
        }
        if (!live.HasChanges()) return;
        folders.emplace(fs, live.folders.size());
        StageImport(connection, *folders, live, confirmed.catalog_.id, image_changes, result);
        written = fs.DirtyElements();
        transaction.commit();
      } catch (...) {
        if (folders) folders->Undo();
        throw;
      }
      fs.MarkWritten(written);
      marks.Publish(image_changes);
      result.status = LightroomImportResult::Status::kApplied;
    });
  });
  return result;
}

}  // namespace alcedo

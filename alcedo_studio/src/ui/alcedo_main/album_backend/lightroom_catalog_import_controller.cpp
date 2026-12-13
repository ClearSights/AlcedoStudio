// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "ui/alcedo_main/album_backend/lightroom_catalog_import_controller.hpp"

#include <QCoreApplication>
#include <QEvent>
#include <QFileInfo>
#include <QMetaObject>
#include <exception>
#include <utility>

#include "ui/alcedo_main/album_backend/path_utils.hpp"

namespace alcedo::ui {
namespace {

auto Count(std::size_t value) -> QVariant { return QVariant::fromValue(qulonglong(value)); }

}  // namespace

LightroomCatalogImportController::LightroomCatalogImportController(
    ProjectModule& project, LibraryModule& library, FolderController& folders,
    BackgroundTaskController& tasks, InteractionPolicyController& policy,
    ApplicationCloseCoordinator& close, QObject* parent)
    : QObject(parent),
      project_(project),
      library_(library),
      folders_(folders),
      tasks_(tasks),
      policy_(policy),
      close_(close) {
  connect(&project_, &ProjectModule::ProjectChanged, this,
          &LightroomCatalogImportController::Dismiss);
  connect(&project_, &ProjectModule::ProjectEnteredChanged, this,
          &LightroomCatalogImportController::StateChanged);
  connect(&project_, &ProjectModule::ProjectLoadStateChanged, this,
          &LightroomCatalogImportController::StateChanged);
  connect(&project_, &ProjectModule::ServiceStateChanged, this,
          &LightroomCatalogImportController::StateChanged);
  connect(&policy_, &InteractionPolicyController::PolicyChanged, this,
          &LightroomCatalogImportController::StateChanged);
  connect(&close_, &ApplicationCloseCoordinator::WaitingChanged, this,
          &LightroomCatalogImportController::StateChanged);
  connect(&folders_, &FolderController::FoldersChanged, this,
          &LightroomCatalogImportController::StateChanged);
}

LightroomCatalogImportController::~LightroomCatalogImportController() { Shutdown(); }

bool LightroomCatalogImportController::CanStart() const {
  return !stopping_ && !Busy() && !close_.waiting() && project_.ProjectEntered() &&
         project_.ServiceReady() && project_.ProjectCloseBlockReason().isEmpty() &&
         policy_.CanChangeStateAsUser() && policy_.CanEditPhotoStacks();
}

bool LightroomCatalogImportController::CanPick() const {
  return (phase_ == Phase::Idle || phase_ == Phase::ReadError) && CanStart();
}

bool LightroomCatalogImportController::CanApply() const {
  return phase_ == Phase::Review && HasChanges() && CanStart();
}

bool LightroomCatalogImportController::HasNewCollections() const {
  return result_ && result_->catalog_group && !result_->created_folders.empty();
}

bool LightroomCatalogImportController::CanShowCollections() const {
  return HasNewCollections() &&
         folders_.FolderUiIdForElementId(*result_->catalog_group).has_value();
}

auto LightroomCatalogImportController::Counts() const -> QVariantMap {
  if (!review_) return {};
  const auto& counts = result_ ? result_->counts : review_->Counts();
  return {{QStringLiteral("matched"), Count(counts.matched_photos)},
          {QStringLiteral("unmatched"), Count(counts.unmatched_photos)},
          {QStringLiteral("ambiguous"), Count(counts.ambiguous_paths)},
          {QStringLiteral("ratings"), Count(counts.ratings)},
          {QStringLiteral("picks"), Count(counts.picks)},
          {QStringLiteral("deleteMarks"), Count(counts.delete_marks)},
          {QStringLiteral("retainedRatings"), Count(counts.retained_ratings)},
          {QStringLiteral("retainedFlags"), Count(counts.retained_flags)},
          {QStringLiteral("collections"), Count(counts.collections)},
          {QStringLiteral("collectionSets"), Count(counts.collection_sets)},
          {QStringLiteral("links"), Count(counts.collection_links)},
          {QStringLiteral("folderStacks"), Count(counts.folder_stacks)},
          {QStringLiteral("collectionStacks"), Count(counts.collection_stacks)},
          {QStringLiteral("partialStacks"), Count(counts.partial_folder_stacks)},
          {QStringLiteral("skippedStacks"), Count(counts.skipped_stacks)},
          {QStringLiteral("existingStacks"), Count(counts.existing_stacks)}};
}

auto LightroomCatalogImportController::Omissions() const -> QVariantList {
  QVariantList rows;
  if (!review_) return rows;
  rows.reserve(review_->Omissions().size());
  for (const auto& omission : review_->Omissions()) {
    QString kind;
    switch (omission.kind) {
      case LightroomRecordKind::kPhoto:
        kind = tr("Photo");
        break;
      case LightroomRecordKind::kCollection:
        kind = tr("Collection");
        break;
      case LightroomRecordKind::kFolderStack:
        kind = tr("Folder stack");
        break;
      case LightroomRecordKind::kCollectionStack:
        kind = tr("Collection stack");
        break;
    }
    rows.push_back(QVariantMap{
        {QStringLiteral("kind"), kind},
        {QStringLiteral("record"), omission.record ? QString::number(*omission.record) : QString{}},
        {QStringLiteral("member"), omission.member ? QString::number(*omission.member) : QString{}},
        {QStringLiteral("reason"),
         QCoreApplication::translate("LightroomCatalogImportOmissions", omission.reason.c_str())}});
  }
  return rows;
}

bool LightroomCatalogImportController::Inspect(const QUrl& catalog) {
  if (!CanPick() || !catalog.isLocalFile()) return false;
  const auto path     = catalog.toLocalFile();
  catalog_path_       = album_util::QStringToFsPath(path);
  catalog_name_       = QFileInfo(path).fileName();
  const auto& handler = project_.handler();
  const auto& destination =
      handler.package_path().empty() ? handler.meta_path() : handler.package_path();
  project_name_ = album_util::PathToQString(destination.stem());
  StartRead();
  return true;
}

bool LightroomCatalogImportController::RetryReview() {
  if (phase_ != Phase::WriteError || !CanStart()) return false;
  StartRead();
  return true;
}

void LightroomCatalogImportController::StartRead() {
  review_changed_ = false;
  auto service    = project_.handler().project()->GetLightroomCatalogImportService();
  Run(Phase::Reading, [service = std::move(service), path = catalog_path_] {
    return Completion{.review = service->Inspect(path)};
  });
}

bool LightroomCatalogImportController::Apply() {
  if (!CanApply()) return false;
  auto apply = project_.handler().MakeLightroomImportJob();
  project_.handler().SetLightroomImportAwaitingSave(true);
  Run(Phase::Writing, [apply = std::move(apply), review = std::move(*review_)]() mutable {
    auto result = apply(review);
    return Completion{.review = std::move(review), .result = std::move(result)};
  });
  return true;
}

void LightroomCatalogImportController::Run(Phase phase, std::function<Completion()> operation) {
  review_.reset();
  result_.reset();
  error_.clear();
  phase_                         = phase;
  const bool             writing = phase == Phase::Writing;
  BackgroundTaskSnapshot task;
  task.kind_   = BackgroundTaskKind::Import;
  task.state_  = BackgroundTaskState::Running;
  task.title_  = writing ? tr("Importing Lightroom catalog…") : tr("Reading Lightroom catalog…");
  task.detail_ = catalog_name_;
  task.progress_percent_ = -1;
  task.shutdown_policy_  = BackgroundTaskShutdownPolicy::WaitForFinish;
  if (writing) {
    task.locks_ = {{InteractionCapability::CloseProject, 0, task.title_},
                   {InteractionCapability::UserStateChange, 0, task.title_},
                   {InteractionCapability::EditPhotoStacks, 0, task.title_},
                   {InteractionCapability::EditImageRating, 0, task.title_},
                   {InteractionCapability::EditImageMarks, 0, task.title_},
                   {InteractionCapability::DeleteImages, 0, task.title_}};
  }
  task_id_ = tasks_.RegisterTask(task);
  try {
    worker_ = std::thread([this, operation = std::move(operation)] {
      Completion completion;
      try {
        completion = operation();
      } catch (const std::exception& error) {
        completion.error = QString::fromUtf8(error.what());
      } catch (...) {
        completion.error = tr("Unknown Lightroom import error.");
      }
      QMetaObject::invokeMethod(
          this,
          [this, completion = std::move(completion)]() mutable { Complete(std::move(completion)); },
          Qt::QueuedConnection);
    });
  } catch (const std::exception& error) {
    Complete(Completion{.error = QString::fromUtf8(error.what())});
    return;
  }
  emit StateChanged();
}

void LightroomCatalogImportController::Complete(Completion completion) {
  if (worker_.joinable()) worker_.join();
  const bool writing = phase_ == Phase::Writing;
  error_             = std::move(completion.error);
  review_            = std::move(completion.review);
  if (!review_) {
    phase_ = writing ? Phase::WriteError : Phase::ReadError;
  } else if (!writing ||
             completion.result->status == LightroomImportResult::Status::kReviewChanged) {
    phase_          = Phase::Review;
    review_changed_ = writing;
  } else {
    result_ = std::move(completion.result);
    phase_  = Phase::Result;
    if (result_->status == LightroomImportResult::Status::kApplied) {
      if (!result_->created_folders.empty()) library_.ReloadFolderTree();
      if (!result_->changed_files.empty()) library_.RequestLibraryContentRefresh();
    }
  }
  if (writing) {
    project_.FinishLightroomImportWrite(result_ &&
                                        result_->status == LightroomImportResult::Status::kApplied);
  }
  tasks_.FinishTask(std::exchange(task_id_, {}),
                    review_ ? BackgroundTaskState::Succeeded : BackgroundTaskState::Failed, error_);
  emit StateChanged();
}

void LightroomCatalogImportController::Dismiss() {
  if (Busy() || phase_ == Phase::Idle) return;
  phase_          = Phase::Idle;
  review_changed_ = false;
  catalog_path_.clear();
  catalog_name_.clear();
  project_name_.clear();
  error_.clear();
  review_.reset();
  result_.reset();
  emit StateChanged();
}

bool LightroomCatalogImportController::ShowCollections() {
  if (!HasNewCollections()) return false;
  const auto id = folders_.FolderUiIdForElementId(*result_->catalog_group);
  if (!id) return false;
  folders_.SelectFolder(*id);
  return true;
}

void LightroomCatalogImportController::Shutdown() {
  stopping_ = true;
  if (worker_.joinable()) worker_.join();
  QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
  Dismiss();
}

}  // namespace alcedo::ui

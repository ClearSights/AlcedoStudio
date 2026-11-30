// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#pragma once

#include <QObject>
#include <QString>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <filesystem>
#include <functional>
#include <optional>
#include <thread>

#include "app/lightroom_catalog_import_service.hpp"
#include "ui/alcedo_main/album_backend/application_close_coordinator.hpp"
#include "ui/alcedo_main/album_backend/background_task_controller.hpp"
#include "ui/alcedo_main/album_backend/folder_controller.hpp"
#include "ui/alcedo_main/album_backend/interaction_policy_controller.hpp"
#include "ui/alcedo_main/album_backend/library_module.hpp"
#include "ui/alcedo_main/album_backend/project_module.hpp"

namespace alcedo::ui {

/// Owns one catalog selection, its review, and its background operation. All calls and
/// notifications are on the GUI thread. The worker owns the review while applying it.
class LightroomCatalogImportController final : public QObject {
  Q_OBJECT
  Q_PROPERTY(Phase phase READ CurrentPhase NOTIFY StateChanged)
  Q_PROPERTY(bool busy READ Busy NOTIFY StateChanged)
  Q_PROPERTY(bool canPick READ CanPick NOTIFY StateChanged)
  Q_PROPERTY(bool canApply READ CanApply NOTIFY StateChanged)
  Q_PROPERTY(bool hasChanges READ HasChanges NOTIFY StateChanged)
  Q_PROPERTY(bool hasCommitted READ HasCommitted NOTIFY StateChanged)
  Q_PROPERTY(bool hasNewCollections READ HasNewCollections NOTIFY StateChanged)
  Q_PROPERTY(bool canShowCollections READ CanShowCollections NOTIFY StateChanged)
  Q_PROPERTY(QString catalogName READ CatalogName NOTIFY StateChanged)
  Q_PROPERTY(QString projectName READ ProjectName NOTIFY StateChanged)
  Q_PROPERTY(QString error READ Error NOTIFY StateChanged)
  Q_PROPERTY(bool reviewChanged READ ReviewChanged NOTIFY StateChanged)
  Q_PROPERTY(QVariantMap counts READ Counts NOTIFY StateChanged)
  Q_PROPERTY(QVariantList omissions READ Omissions NOTIFY StateChanged)

 public:
  enum class Phase { Idle, Reading, Review, Writing, Result, ReadError, WriteError };
  Q_ENUM(Phase)

  LightroomCatalogImportController(ProjectModule& project, LibraryModule& library,
                                   FolderController& folders, BackgroundTaskController& tasks,
                                   InteractionPolicyController& policy,
                                   ApplicationCloseCoordinator& close, QObject* parent = nullptr);
  ~LightroomCatalogImportController() override;

  [[nodiscard]] auto CurrentPhase() const -> Phase { return phase_; }
  [[nodiscard]] bool Busy() const { return phase_ == Phase::Reading || phase_ == Phase::Writing; }
  [[nodiscard]] bool CanPick() const;
  [[nodiscard]] bool CanApply() const;
  [[nodiscard]] bool HasChanges() const { return review_ && review_->HasChanges(); }
  [[nodiscard]] bool HasCommitted() const {
    return result_ && result_->status == LightroomImportResult::Status::kApplied;
  }
  [[nodiscard]] bool HasNewCollections() const;
  [[nodiscard]] bool CanShowCollections() const;
  [[nodiscard]] auto CatalogName() const -> QString { return catalog_name_; }
  [[nodiscard]] auto ProjectName() const -> QString { return project_name_; }
  [[nodiscard]] auto Error() const -> QString { return error_; }
  [[nodiscard]] bool ReviewChanged() const { return review_changed_; }
  [[nodiscard]] auto Counts() const -> QVariantMap;
  [[nodiscard]] auto Omissions() const -> QVariantList;

  /// Select one local catalog and start a read. Returns false when the project cannot accept it.
  Q_INVOKABLE bool   Inspect(const QUrl& catalog);
  /// Request a fresh inspection of the same source after a failed write.
  Q_INVOKABLE bool   RetryReview();
  /// Start applying the reviewed operations. The project is held open until completion.
  Q_INVOKABLE bool   Apply();
  /// Discard the source and result. Active tasks finish before the dialog can be dismissed.
  Q_INVOKABLE void   Dismiss();
  /// Select the imported catalog group after the refreshed Collection tree contains it.
  Q_INVOKABLE bool   ShowCollections();
  /// Join the active operation and deliver its GUI completion before final project persistence.
  void               Shutdown();

 signals:
  void StateChanged();

 private:
  struct Completion {
    std::optional<LightroomCatalogImportReview> review;
    std::optional<LightroomImportResult>        result;
    QString                                     error;
  };

  [[nodiscard]] bool           CanStart() const;
  void                         StartRead();
  void                         Run(Phase phase, std::function<Completion()> operation);
  void                         Complete(Completion completion);

  ProjectModule&               project_;
  LibraryModule&               library_;
  FolderController&            folders_;
  BackgroundTaskController&    tasks_;
  InteractionPolicyController& policy_;
  ApplicationCloseCoordinator& close_;
  Phase                        phase_          = Phase::Idle;
  bool                         stopping_       = false;
  bool                         review_changed_ = false;
  std::filesystem::path        catalog_path_;
  QString                      catalog_name_;
  QString                      project_name_;
  QString                      error_;
  QString                      task_id_;
  std::optional<LightroomCatalogImportReview> review_;
  std::optional<LightroomImportResult>        result_;
  std::thread                                 worker_;
};

}  // namespace alcedo::ui

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QSignalSpy>
#include <QTimer>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/pipeline_service.hpp"
#include "app/project_package_backend.hpp"
#include "app/project_service.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "image/image.hpp"
#include "sleeve/sleeve_element/sleeve_file.hpp"
#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/background_task_controller.hpp"
#include "ui/saved_project_invariants.hpp"

namespace alcedo::ui::test {
namespace {

class RatingTests : public ApplicationModuleHostTestFixture {
 protected:
  /// Checks the storage invariants of each project package that the test saved (#805).
  void TearDown() override {
    ExpectSavedProjectInvariants(temp_dir_);
    ApplicationModuleHostTestFixture::TearDown();
  }
};

struct PopulatedProject {
  std::filesystem::path packed_path_{};
  sl_element_id_t       element_id_ = 0;
  image_id_t            image_id_   = 0;
};

struct PopulatedImages {
  std::filesystem::path      packed_path_{};
  std::vector<PopulatedProject> images_{};
};

// Creates one packed project that holds one image per entry of `ratings`.
auto CreatePopulatedPackedProjectWithImages(const std::filesystem::path& tempDir,
                                         const std::vector<int>&      ratings)
    -> std::optional<PopulatedImages> {
  const auto db_path     = tempDir / "rating_fixture.db";
  const auto meta_path   = tempDir / "rating_fixture.json";
  const auto packed_path = tempDir / "rating_fixture.alcd";

  auto project = std::make_shared<ProjectService>(db_path, meta_path, ProjectOpenMode::kCreateNew);
  PopulatedImages populated;
  populated.packed_path_ = packed_path;
  for (size_t i = 0; i < ratings.size(); ++i) {
    auto image_handle = project->GetImagePoolService()->CreateAndReturnPinnedEmpty();
    if (!image_handle) {
      return std::nullopt;
    }

    const std::wstring name =
        i == 0 ? std::wstring(L"rated.dng") : L"rated_" + std::to_wstring(i) + L".dng";
    auto image         = image_handle.Get();
    image->image_path_ = tempDir / name;
    image->image_name_ = name;
    image->image_type_ = ImageType::DNG;

    ExifDisplayMetaData metadata;
    metadata.model_         = "Rating Test Camera";
    metadata.date_time_str_ = "2026-05-24 10:00:00";
    metadata.rating_        = ratings[i];
    image->SetExifDisplayMetaData(std::move(metadata));

    auto element = project->GetSleeveService()->Write_NoSync<std::shared_ptr<SleeveElement>>(
        [image](FileSystem& fs) {
          return fs.Create(std::filesystem::path(L"/"), image->image_name_, ElementType::FILE);
        });
    auto file = std::dynamic_pointer_cast<SleeveFile>(element);
    if (!file) {
      return std::nullopt;
    }
    file->SetImage(image);
    populated.images_.push_back(PopulatedProject{packed_path, file->element_id_, image->image_id_});
  }

  if (!project->GetSleeveService()->Sync().success_) {
    return std::nullopt;
  }
  const auto image_sync = project->GetImagePoolService()->SyncWithStorage();
  if (!image_sync.failed_images_.empty()) {
    return std::nullopt;
  }
  project->SaveProject(meta_path);
  // Import gives every image its history root; these images skip import, so create the roots
  // the same way (default document, working-space profile for the synthetic sources).
  PipelineMgmtService pipelines(project->GetStorage());
  for (const auto& image : populated.images_) {
    pipelines.InitializeImageRoot(image.element_id_, CreateDefaultPipelineDocument(), nullptr);
  }

  std::filesystem::path snapshot_path;
  if (!project_pack::BuildTempDbSnapshotPath(&snapshot_path, nullptr)) {
    return std::nullopt;
  }
  if (!project_pack::CreateLiveDbSnapshot(project, snapshot_path, nullptr)) {
    return std::nullopt;
  }
  const bool packed =
      project_pack::WritePackedProject(packed_path, meta_path, snapshot_path, nullptr);
  std::error_code ec;
  std::filesystem::remove(snapshot_path, ec);
  if (!packed) {
    return std::nullopt;
  }

  return populated;
}

auto CreatePopulatedPackedProject(const std::filesystem::path& tempDir, int rating)
    -> std::optional<PopulatedProject> {
  auto populated = CreatePopulatedPackedProjectWithImages(tempDir, {rating});
  if (!populated.has_value() || populated->images_.size() != 1) {
    return std::nullopt;
  }
  return populated->images_.front();
}

auto LoadPackedProject(ApplicationModuleHost& backend, const std::filesystem::path& packedPath) -> bool {
  QSignalSpy project_spy(backend.project(), &ProjectModule::ProjectChanged);
  if (!backend.project()->LoadProject(PathToQString(packedPath))) {
    return false;
  }
  WaitForSignal(project_spy, 15000);
  ProcessEvents(500);
  return backend.project()->ServiceReady();
}

auto ReadPackedImageRating(const std::filesystem::path& packedPath, image_id_t imageId,
                           const std::filesystem::path& tempDir) -> std::optional<int> {
  const auto workspace = tempDir / "rating_unpack";
  std::filesystem::create_directories(workspace);

  std::filesystem::path unpacked_db;
  std::filesystem::path unpacked_meta;
  if (!project_pack::UnpackProjectToWorkspace(packedPath, workspace, "rating_unpack", &unpacked_db,
                                              &unpacked_meta, nullptr)) {
    return std::nullopt;
  }

  ProjectService project(unpacked_db, unpacked_meta, ProjectOpenMode::kLoadExisting);
  const int      rating = project.GetImagePoolService()->Read<int>(
      imageId,
      [](const std::shared_ptr<Image>& image) { return image ? image->exif_display_.rating_ : 0; });

  std::error_code ec;
  std::filesystem::remove_all(workspace, ec);
  return rating;
}

auto RatingTargets(const std::vector<PopulatedProject>& images) -> QVariantList {
  QVariantList targets;
  for (const auto& image : images) {
    targets.push_back(QVariantMap{{"elementId", static_cast<uint>(image.element_id_)},
                                  {"imageId", static_cast<uint>(image.image_id_)}});
  }
  return targets;
}

auto ThumbnailRatingByElement(ApplicationModuleHost& backend, sl_element_id_t elementId) -> int {
  for (const QVariant& row : backend.library()->Thumbnails()) {
    const QVariantMap map = row.toMap();
    if (map.value("elementId").toUInt() == static_cast<uint>(elementId)) {
      return map.value("rating").toInt();
    }
  }
  return -1;
}

auto WaitForPackageReplacement(const std::filesystem::path&    package,
                               std::filesystem::file_time_type before) -> bool {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < end) {
    if (std::filesystem::last_write_time(package) != before) {
      return true;
    }
    ProcessEvents(20);
  }
  return false;
}

TEST_F(RatingTests, SetImageRating_SyncsRatingToPackedDatabase) {
  const auto populated = CreatePopulatedPackedProject(temp_dir_, 0);
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));
  const auto before = std::filesystem::last_write_time(populated->packed_path_);

  const QVariantMap result = backend.images()->SetImageRating(populated->element_id_, populated->image_id_, 4);
  ASSERT_TRUE(result.value("success").toBool()) << result.value("message").toString().toStdString();
  EXPECT_EQ(result.value("rating").toInt(), 4);

  ASSERT_TRUE(WaitForPackageReplacement(populated->packed_path_, before));
  const auto persisted_rating =
      ReadPackedImageRating(populated->packed_path_, populated->image_id_, temp_dir_);
  ASSERT_TRUE(persisted_rating.has_value());
  EXPECT_EQ(*persisted_rating, 4);
}

TEST_F(RatingTests, LoadProject_RestoresPersistedImageRating) {
  const auto populated = CreatePopulatedPackedProject(temp_dir_, 0);
  ASSERT_TRUE(populated.has_value());

  {
    ApplicationModuleHost backend;
    ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));
    const QVariantMap result = backend.images()->SetImageRating(populated->element_id_, populated->image_id_, 5);
    ASSERT_TRUE(result.value("success").toBool());
  }

  ApplicationModuleHost reloaded;
  ASSERT_TRUE(LoadPackedProject(reloaded, populated->packed_path_));
  const QVariantList thumbs = reloaded.library()->Thumbnails();
  ASSERT_EQ(thumbs.size(), 1);
  EXPECT_EQ(thumbs.front().toMap().value("rating").toInt(), 5);
}

TEST_F(RatingTests, GetImageRating_ReflectsCurrentRatingForContextMenuState) {
  const auto populated = CreatePopulatedPackedProject(temp_dir_, 2);
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));

  QVariantMap rating_state = backend.images()->GetImageRating(populated->element_id_, populated->image_id_);
  ASSERT_TRUE(rating_state.value("success").toBool());
  EXPECT_EQ(rating_state.value("rating").toInt(), 2);

  const QVariantMap set_result = backend.images()->SetImageRating(populated->element_id_, populated->image_id_, 3);
  ASSERT_TRUE(set_result.value("success").toBool());

  rating_state = backend.images()->GetImageRating(populated->element_id_, populated->image_id_);
  ASSERT_TRUE(rating_state.value("success").toBool());
  EXPECT_EQ(rating_state.value("rating").toInt(), 3);

  const QVariantList thumbs = backend.library()->Thumbnails();
  ASSERT_EQ(thumbs.size(), 1);
  EXPECT_EQ(thumbs.front().toMap().value("rating").toInt(), 3);
}

TEST_F(RatingTests, SetImageRating_UpdatesLoadedThumbnailWithoutModelReset) {
  const auto populated = CreatePopulatedPackedProject(temp_dir_, 0);
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));

  auto* model = qobject_cast<AlbumThumbnailModel*>(backend.library()->ThumbnailModel());
  ASSERT_NE(model, nullptr);
  QSignalSpy model_reset_spy(model, SIGNAL(modelReset()));
  QSignalSpy data_changed_spy(model, &QAbstractItemModel::dataChanged);

  const QVariantMap result = backend.images()->SetImageRating(populated->element_id_, populated->image_id_, 4);
  ASSERT_TRUE(result.value("success").toBool()) << result.value("message").toString().toStdString();

  EXPECT_EQ(model_reset_spy.count(), 0);
  ASSERT_EQ(data_changed_spy.count(), 1);
  const QList<QVariant> changed_args = data_changed_spy.takeFirst();
  const QModelIndex     top_left = changed_args.at(0).value<QModelIndex>();
  const QModelIndex     bottom_right = changed_args.at(1).value<QModelIndex>();
  const auto            roles = qvariant_cast<QList<int>>(changed_args.at(2));
  EXPECT_EQ(top_left.row(), 0);
  EXPECT_EQ(bottom_right.row(), 0);
  EXPECT_TRUE(roles.contains(AlbumThumbnailModel::Rating));
  ASSERT_EQ(model->count(), 1);
  EXPECT_EQ(model->getItemAt(0).value("rating").toInt(), 4);
}

TEST_F(RatingTests, SetImageRatings_RatesEveryTargetAndSyncsToPackedDatabase) {
  const auto populated = CreatePopulatedPackedProjectWithImages(temp_dir_, {0, 1, 2});
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));
  const auto        before = std::filesystem::last_write_time(populated->packed_path_);

  const QVariantMap result = backend.images()->SetImageRatings(RatingTargets(populated->images_), 4);
  ASSERT_TRUE(result.value("success").toBool()) << result.value("message").toString().toStdString();
  EXPECT_EQ(result.value("rating").toInt(), 4);
  EXPECT_EQ(result.value("ratedCount").toInt(), 3);
  EXPECT_EQ(result.value("failedCount").toInt(), 0);
  EXPECT_EQ(result.value("ratedElementIds").toList().size(), 3);

  ASSERT_TRUE(WaitForPackageReplacement(populated->packed_path_, before));
  for (const auto& image : populated->images_) {
    EXPECT_EQ(ThumbnailRatingByElement(backend, image.element_id_), 4);
    const QVariantMap state = backend.images()->GetImageRating(image.element_id_, image.image_id_);
    EXPECT_EQ(state.value("rating").toInt(), 4);
    const auto persisted = ReadPackedImageRating(populated->packed_path_, image.image_id_, temp_dir_);
    ASSERT_TRUE(persisted.has_value());
    EXPECT_EQ(*persisted, 4);
  }
}

TEST_F(RatingTests, SetImageRatings_LeavesUnselectedImagesUnchanged) {
  const auto populated = CreatePopulatedPackedProjectWithImages(temp_dir_, {1, 1, 3});
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));

  QVariantList targets = RatingTargets({populated->images_[0], populated->images_[1]});
  targets.push_back(targets.front());  // A duplicate entry is rated once.
  const QVariantMap result = backend.images()->SetImageRatings(targets, 0);
  ASSERT_TRUE(result.value("success").toBool()) << result.value("message").toString().toStdString();
  EXPECT_EQ(result.value("ratedCount").toInt(), 2);

  EXPECT_EQ(ThumbnailRatingByElement(backend, populated->images_[0].element_id_), 0);
  EXPECT_EQ(ThumbnailRatingByElement(backend, populated->images_[1].element_id_), 0);
  EXPECT_EQ(ThumbnailRatingByElement(backend, populated->images_[2].element_id_), 3);
  const auto untouched =
      ReadPackedImageRating(populated->packed_path_, populated->images_[2].image_id_, temp_dir_);
  ASSERT_TRUE(untouched.has_value());
  EXPECT_EQ(*untouched, 3);
}

TEST_F(RatingTests, SetImageRatings_RejectsOutOfRangeRatingAndEmptyTargets) {
  const auto populated = CreatePopulatedPackedProjectWithImages(temp_dir_, {2, 2});
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));

  EXPECT_FALSE(backend.images()
                   ->SetImageRatings(RatingTargets(populated->images_), 6)
                   .value("success")
                   .toBool());
  EXPECT_FALSE(backend.images()->SetImageRatings(QVariantList{}, 3).value("success").toBool());
  for (const auto& image : populated->images_) {
    EXPECT_EQ(ThumbnailRatingByElement(backend, image.element_id_), 2);
  }
}

TEST_F(RatingTests, SetImageRatings_BlockedWhenAnyTargetHasRatingLock) {
  const auto populated = CreatePopulatedPackedProjectWithImages(temp_dir_, {1, 1});
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));
  auto* registry = qobject_cast<BackgroundTaskController*>(backend.background_tasks());
  ASSERT_NE(registry, nullptr);

  BackgroundTaskSnapshot snapshot;
  snapshot.kind_            = BackgroundTaskKind::AdjustmentPaste;
  snapshot.state_           = BackgroundTaskState::Running;
  snapshot.title_           = QStringLiteral("paste");
  snapshot.cancelable_      = false;
  snapshot.shutdown_policy_ = BackgroundTaskShutdownPolicy::CancelAndWait;
  snapshot.locks_.push_back(InteractionLock{InteractionCapability::EditImageRating,
                                            populated->images_[1].element_id_,
                                            QStringLiteral("This image is being analyzed.")});
  registry->RegisterTask(snapshot);

  const QVariantMap result = backend.images()->SetImageRatings(RatingTargets(populated->images_), 5);
  EXPECT_FALSE(result.value("success").toBool());
  EXPECT_TRUE(result.value("message").toString().contains(QStringLiteral("analyzed")));
  for (const auto& image : populated->images_) {
    EXPECT_EQ(ThumbnailRatingByElement(backend, image.element_id_), 1);
  }
}

auto FindTaskOfKind(ApplicationModuleHost& backend, const QString& kind) -> QVariantMap {
  auto* registry = qobject_cast<BackgroundTaskController*>(backend.background_tasks());
  if (registry == nullptr) {
    return {};
  }
  for (const QVariant& task : registry->Tasks()) {
    const QVariantMap map = task.toMap();
    if (map.value("kind").toString() == kind) {
      return map;
    }
  }
  return {};
}

TEST_F(RatingTests, StartSetImageRatings_SavesOnWorkerAsBackgroundTask) {
  const auto populated = CreatePopulatedPackedProjectWithImages(temp_dir_, {0, 1, 2});
  ASSERT_TRUE(populated.has_value());

  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, populated->packed_path_));
  const auto        before = std::filesystem::last_write_time(populated->packed_path_);

  QSignalSpy        finished_spy(backend.images(), &ImageController::ImageRatingsFinished);
  const QVariantMap started =
      backend.images()->StartSetImageRatings(RatingTargets(populated->images_), 5);
  ASSERT_TRUE(started.value("started").toBool()) << started.value("message").toString().toStdString();

  // The call returns before the save finishes; the library already shows the new stars.
  EXPECT_EQ(finished_spy.count(), 0);
  for (const auto& image : populated->images_) {
    EXPECT_EQ(ThumbnailRatingByElement(backend, image.element_id_), 5);
  }
  const QVariantMap running_task = FindTaskOfKind(backend, QStringLiteral("ratingUpdate"));
  ASSERT_FALSE(running_task.isEmpty());
  EXPECT_EQ(running_task.value("state").toString(), QStringLiteral("running"));

  // A second batch is refused while the first one is still saving.
  EXPECT_FALSE(backend.images()
                   ->StartSetImageRatings(RatingTargets(populated->images_), 1)
                   .value("started")
                   .toBool());

  ASSERT_TRUE(WaitForSignal(finished_spy, 15000));
  const QVariantMap result = finished_spy.takeFirst().at(0).toMap();
  ASSERT_TRUE(result.value("success").toBool()) << result.value("message").toString().toStdString();
  EXPECT_EQ(result.value("ratedCount").toInt(), 3);
  EXPECT_EQ(FindTaskOfKind(backend, QStringLiteral("ratingUpdate")).value("state").toString(),
            QStringLiteral("succeeded"));

  ASSERT_TRUE(WaitForPackageReplacement(populated->packed_path_, before));
  for (const auto& image : populated->images_) {
    EXPECT_EQ(ThumbnailRatingByElement(backend, image.element_id_), 5);
    const auto persisted = ReadPackedImageRating(populated->packed_path_, image.image_id_, temp_dir_);
    ASSERT_TRUE(persisted.has_value());
    EXPECT_EQ(*persisted, 5);
  }
}

TEST_F(RatingTests, FailedOlderRatingKeepsLaterPendingValue) {
  const auto fixture = CreatePopulatedPackedProjectWithImages(temp_dir_, {1, 2});
  ASSERT_TRUE(fixture);
  const auto& first = fixture->images_[0];
  const auto& other = fixture->images_[1];
  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, fixture->packed_path_));
  const auto before      = std::filesystem::last_write_time(fixture->packed_path_);
  int completions = 0;
  QObject::connect(backend.images(), &ImageController::ImageRatingsFinished, backend.images(),
                   [&](const QVariantMap& result) {
    if (++completions == 1) {
      EXPECT_FALSE(result.value("success").toBool());
      EXPECT_EQ(ThumbnailRatingByElement(backend, first.element_id_), 5);
      EXPECT_EQ(backend.images()->GetImageRating(first.element_id_, first.image_id_)
                    .value("rating").toInt(), 5);
    }
  });
  QSignalSpy finished(backend.images(), &ImageController::ImageRatingsFinished);
  const QVariantMap stale{{"elementId", other.element_id_}, {"imageId", first.image_id_}};
  ASSERT_TRUE(backend.images()->StartSetImageRatings({stale}, 3).value("started").toBool());
  ASSERT_TRUE(backend.images()->StartSetImageRatings(RatingTargets({first}), 5)
                  .value("started").toBool());
  while (finished.size() < 2) {
    ASSERT_TRUE(finished.wait(15000));
  }
  EXPECT_TRUE(finished.at(1).at(0).toMap().value("success").toBool());
  EXPECT_EQ(ThumbnailRatingByElement(backend, first.element_id_), 5);
  EXPECT_EQ(ThumbnailRatingByElement(backend, other.element_id_), 2);
  ASSERT_TRUE(WaitForPackageReplacement(fixture->packed_path_, before));
  EXPECT_EQ(ReadPackedImageRating(fixture->packed_path_, first.image_id_, temp_dir_), 5);
}

TEST_F(RatingTests, FailedAutosaveKeepsTheOldPackageUntilRetry) {
  const auto fixture = CreatePopulatedPackedProject(temp_dir_, 1);
  ASSERT_TRUE(fixture);
  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, fixture->packed_path_));

  QString error;
  auto    package_lock = project_pack::LockPackedProjectWrite(fixture->packed_path_, &error);
  ASSERT_TRUE(package_lock) << error.toStdString();
  QSignalSpy rating_finished(backend.images(), &ImageController::ImageRatingsFinished);
  QSignalSpy autosave_error(backend.project(), &ProjectModule::AutosaveErrorChanged);
  ASSERT_TRUE(backend.images()
                  ->StartSetImageRatings(RatingTargets({*fixture}), 5)
                  .value("started")
                  .toBool());
  EXPECT_EQ(ThumbnailRatingByElement(backend, fixture->element_id_), 5);
  ASSERT_TRUE(WaitForSignal(rating_finished, 15000));
  ASSERT_TRUE(rating_finished.first().first().toMap().value("success").toBool());
  ASSERT_TRUE(WaitForSignal(autosave_error, 15000));
  EXPECT_FALSE(backend.project()->AutosaveError().isEmpty());
  EXPECT_EQ(ReadPackedImageRating(fixture->packed_path_, fixture->image_id_, temp_dir_), 1);
  package_lock.reset();
  ASSERT_TRUE(SaveProjectAndWait(*backend.project()));
  EXPECT_TRUE(backend.project()->AutosaveError().isEmpty());
  EXPECT_EQ(ReadPackedImageRating(fixture->packed_path_, fixture->image_id_, temp_dir_), 5);
}

TEST_F(RatingTests, LargeProjectRatingBurstBecomesVisibleBeforePublication) {
  const auto fixture = qEnvironmentVariable("ALCEDO_RATING_PERFORMANCE_PACKAGE");
  if (fixture.isEmpty()) {
    GTEST_SKIP() << "Set ALCEDO_RATING_PERFORMANCE_PACKAGE to a large compatible .alcd fixture";
  }
  const auto package = temp_dir_ / "rating-performance.alcd";
  std::filesystem::copy_file(std::filesystem::path(fixture.toStdWString()), package);
  const auto            bytes = std::filesystem::file_size(package);
  ApplicationModuleHost backend;
  ASSERT_TRUE(LoadPackedProject(backend, package));
  backend.library()->ReloadCurrentFolder();
  const auto mode = qEnvironmentVariable("ALCEDO_RATING_PERFORMANCE_MODE");
  if (mode == QStringLiteral("sorted")) {
    backend.library()->ToggleInspectorSort(QStringLiteral("rating"), true);
    const auto sort_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (backend.library()->SortFieldName() != QStringLiteral("rating") &&
           std::chrono::steady_clock::now() < sort_deadline) {
      ProcessEvents(20);
    }
    ASSERT_EQ(backend.library()->SortFieldName(), QStringLiteral("rating"));
  }
  const auto photos =
      backend.project()->handler().project()->GetStorage()->GetElementStore().CountFilesInFolder(0);
  ASSERT_GE(photos, 30u);
  const auto page_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (backend.library()->ShownCount() < 30 && backend.library()->QueryError().isEmpty() &&
         std::chrono::steady_clock::now() < page_deadline) {
    backend.library()->LoadThumbnailsThroughIndex(29);
    ProcessEvents(40);
  }
  const auto rows = backend.library()->Thumbnails();
  ASSERT_GE(rows.size(), 30) << backend.library()->QueryError().toStdString();
  const auto journal = backend.project()->handler().project()->GetRecoveryStore()->journal_path();
  const auto initial_journal_bytes = std::filesystem::file_size(journal);
  using Clock = std::chrono::steady_clock;
  std::vector<Clock::time_point> submitted;
  std::vector<double>            visible_ms, committed_ms;
  QSignalSpy                     finished(backend.images(), &ImageController::ImageRatingsFinished);
  QObject::connect(
      backend.images(), &ImageController::ImageRatingsFinished, backend.images(),
      [&](const QVariantMap& result) {
        EXPECT_TRUE(result.value("success").toBool())
            << result.value("message").toString().toStdString();
        const auto elapsed = Clock::now() - submitted.at(committed_ms.size());
        committed_ms.push_back(std::chrono::duration<double, std::milli>(elapsed).count());
      });
  int    packages      = 0;
  auto   last_modified = std::filesystem::last_write_time(package);
  QTimer publication_watch;
  QObject::connect(&publication_watch, &QTimer::timeout, &publication_watch, [&] {
    std::error_code error;
    const auto      modified = std::filesystem::last_write_time(package, error);
    if (!error && modified != last_modified) {
      last_modified = modified;
      ++packages;
    }
  });
  publication_watch.start(10);

  QSignalSpy explicit_save(backend.project(), &ProjectModule::projectSaveFinished);
  if (mode == QStringLiteral("publishing")) {
    ASSERT_TRUE(backend.project()->SaveProject());
    ProcessEvents(50);
    ASSERT_TRUE(explicit_save.isEmpty());
  }

  for (int i = 0; i < 30; ++i) {
    const auto row     = rows[i].toMap();
    const auto element = row.value("elementId").toUInt();
    const auto stars   = row.value("rating").toInt() == 5 ? 2 : 5;
    submitted.push_back(Clock::now());
    ASSERT_TRUE(backend.images()->StartSetImageRatings({row}, stars).value("started").toBool());
    visible_ms.push_back(
        std::chrono::duration<double, std::milli>(Clock::now() - submitted.back()).count());
    EXPECT_EQ(ThumbnailRatingByElement(backend, element), stars);
  }
  while (finished.size() < 30) {
    ASSERT_TRUE(finished.wait(15000));
  }
  const int  expected_packages = mode == QStringLiteral("publishing") ? 2 : 1;
  const auto deadline          = Clock::now() + std::chrono::seconds(20);
  while (packages < expected_packages && Clock::now() < deadline) {
    ProcessEvents(20);
  }
  ASSERT_GE(packages, expected_packages);
  const auto completion_ms =
      std::chrono::duration<double, std::milli>(Clock::now() - submitted.front()).count();
  ProcessEvents(600);
  const auto p95 = [](std::vector<double>& times) {
    std::sort(times.begin(), times.end());
    return times.at((times.size() * 95 + 99) / 100 - 1);
  };
  std::cout << "mode=" << mode.toStdString() << " package_bytes=" << bytes << " photos=" << photos
            << " input_to_star_p95_ms=" << p95(visible_ms)
            << " input_to_commit_p95_ms=" << p95(committed_ms)
            << " publication_ms=" << completion_ms << " replacements=" << packages
            << " journal_bytes=" << std::filesystem::file_size(journal) - initial_journal_bytes
            << '\n';
}

TEST_F(RatingTests, ImageMetadata_NormalizesRatingToFiveStarStandard) {
  ExifDisplayMetaData metadata;
  metadata.FromJson({{"Rating", 99}});
  EXPECT_EQ(metadata.rating_, ExifDisplayMetaData::kMaxRating);

  metadata.FromJson({{"Rating", -1}});
  EXPECT_EQ(metadata.rating_, ExifDisplayMetaData::kMinRating);
}

}  // namespace
}  // namespace alcedo::ui::test

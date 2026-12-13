// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "ui/alcedo_main/album_backend/lightroom_catalog_import_controller.hpp"

#include <sqlite3.h>

#include <QFile>
#include <QSignalSpy>
#include <QUrl>
#include <memory>
#include <stdexcept>

#include "storage/mapper/duckorm/duckdb_statement.hpp"
#include "support/storage_test_access.hpp"
#include "ui/album_backend_populated_project_fixture.hpp"

namespace alcedo::ui::test {
namespace {

using Phase = LightroomCatalogImportController::Phase;

class LightroomCatalogImportControllerTest : public ApplicationModuleHostTestFixture {
 protected:
  void SetUp() override {
    ApplicationModuleHostTestFixture::SetUp();
    auto fixture = CreatePopulatedPackedProject(temp_dir_);
    ASSERT_TRUE(fixture);
    project_ = std::move(*fixture);
    host_    = std::make_unique<ApplicationModuleHost>();
    ASSERT_TRUE(LoadPackedProject(*host_, project_.packed_path_));
    WriteCatalog();
  }

  void TearDown() override {
    host_.reset();
    ApplicationModuleHostTestFixture::TearDown();
  }

  auto Importer() -> LightroomCatalogImportController& { return *host_->lightroom_import(); }
  auto Catalog() const -> QUrl {
    return QUrl::fromLocalFile(PathToQString(temp_dir_ / "Field.lrcat"));
  }

  bool WaitForOperation() {
    QSignalSpy state(&Importer(), &LightroomCatalogImportController::StateChanged);
    while (Importer().Busy())
      if (!state.wait(10000)) return false;
    return true;
  }

  void Inspect() {
    ASSERT_TRUE(Importer().Inspect(Catalog()));
    EXPECT_EQ(Importer().CurrentPhase(), Phase::Reading);
    EXPECT_EQ(host_->background_tasks()->RunningCount(), 1);
    ASSERT_TRUE(WaitForOperation());
    ASSERT_EQ(Importer().CurrentPhase(), Phase::Review) << Importer().Error().toStdString();
    EXPECT_EQ(host_->background_tasks()->RunningCount(), 0);
  }

  auto Project() -> std::shared_ptr<ProjectService> {
    return host_->project()->handler().project();
  }

  auto StoredRows() -> std::vector<SearchResultRow> {
    return Project()->GetAlbumBrowseService()->ReadAlbumFileRows(std::span(&project_.file_id_, 1));
  }

  void RejectRatingIdentity() {
    auto guard = StorageTestAccess::GetDatabase(*Project()->GetStorage()).GetConnectionGuard();
    auto lock  = guard.Lock();
    duckorm::Statement(guard.conn_, "DROP TABLE LightroomImportIdentity").Execute();
    duckorm::Statement(guard.conn_,
                       "CREATE TABLE LightroomImportIdentity (catalog_id VARCHAR, "
                       "object_kind VARCHAR CHECK(object_kind != 'rating'), source_id VARCHAR, "
                       "alcedo_object_id VARCHAR)")
        .Execute();
  }

  std::unique_ptr<ApplicationModuleHost> host_;
  PopulatedProject                       project_;

 private:
  void WriteCatalog() {
    sqlite3*   raw      = nullptr;
    const auto filename = Catalog().toLocalFile().toUtf8();
    const auto status   = sqlite3_open(filename.constData(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    if (status != SQLITE_OK) throw std::runtime_error(sqlite3_errstr(status));
    const auto                                           root = PathToQString(temp_dir_).toUtf8();
    const std::unique_ptr<char, decltype(&sqlite3_free)> sql(sqlite3_mprintf(R"sql(
      CREATE TABLE Adobe_variablesTable(name,value);
      INSERT INTO Adobe_variablesTable VALUES
        ('Adobe_DBVersion','1504001'), ('Adobe_storeProviderID','catalog');
      CREATE TABLE Adobe_images(id_local INTEGER PRIMARY KEY,id_global TEXT,masterImage,rating,pick,rootFile);
      CREATE TABLE AgLibraryRootFolder(id_local INTEGER PRIMARY KEY,absolutePath);
      CREATE TABLE AgLibraryFolder(id_local INTEGER PRIMARY KEY,pathFromRoot,rootFolder);
      CREATE TABLE AgLibraryFile(id_local INTEGER PRIMARY KEY,idx_filename,folder);
      INSERT INTO AgLibraryRootFolder VALUES (1,%Q);
      INSERT INTO AgLibraryFolder VALUES (2,'',1);
      INSERT INTO AgLibraryFile VALUES (3,'album-delete-0.dng',2);
      INSERT INTO Adobe_images VALUES (4,'photo',NULL,5,1,3);
      CREATE TABLE AgLibraryCollection(id_local INTEGER PRIMARY KEY,parent,name,creationId,systemOnly);
      CREATE TABLE AgLibraryCollectionImage(collection,image);
      INSERT INTO AgLibraryCollection VALUES (5,NULL,'Favorites','com.adobe.ag.library.collection',0);
      INSERT INTO AgLibraryCollectionImage VALUES (5,4);
    )sql",
                                                                             root.constData()),
                                                             sqlite3_free);
    if (!sql) throw std::bad_alloc();
    if (sqlite3_exec(db.get(), sql.get(), nullptr, nullptr, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db.get()));
  }
};

TEST_F(LightroomCatalogImportControllerTest, CancelBeforeApplyLeavesProjectUntouched) {
  ASSERT_NO_FATAL_FAILURE(Inspect());
  EXPECT_TRUE(Importer().CanApply());
  EXPECT_EQ(Importer().Counts().value("ratings").toInt(), 1);
  EXPECT_EQ(Importer().CatalogName(), QStringLiteral("Field.lrcat"));
  EXPECT_EQ(Importer().ProjectName(), QStringLiteral("album_delete_project"));
  Importer().Dismiss();
  EXPECT_EQ(Importer().CurrentPhase(), Phase::Idle);
  EXPECT_TRUE(Importer().CanPick());
  EXPECT_FALSE(Importer().Apply());
  EXPECT_FALSE(host_->project()->HasUnsavedProjectChanges());
  EXPECT_EQ(StoredRows().at(0).rating_, 0);
  EXPECT_EQ(StoredRows().at(0).photo_flag_, PhotoFlag::kUnflagged);
  EXPECT_EQ(Project()->GetAlbumBrowseService()->ListFolderTree().size(), 0u);
}

TEST_F(LightroomCatalogImportControllerTest, ReportsActualCountsAfterCommit) {
  ASSERT_NO_FATAL_FAILURE(Inspect());
  host_->library()->selection()->SetImageSelected(
      static_cast<uint>(project_.file_id_), static_cast<uint>(project_.image_id_),
      QStringLiteral("album-delete-0.dng"), false, true);
  const auto selection = host_->library()->selection()->SelectedElementIds();
  ASSERT_EQ(selection, std::vector{project_.file_id_});
  const auto before_save = std::filesystem::last_write_time(project_.packed_path_);
  ASSERT_TRUE(Importer().Apply());
  EXPECT_EQ(Importer().CurrentPhase(), Phase::Writing);
  EXPECT_EQ(host_->background_tasks()->RunningCount(), 1);
  EXPECT_FALSE(host_->application_close()->BeginProjectClose(false).isEmpty());
  EXPECT_FALSE(host_->project()->SaveProject());
  EXPECT_FALSE(Importer().Apply());
  ASSERT_TRUE(WaitForOperation());
  ASSERT_EQ(Importer().CurrentPhase(), Phase::Result) << Importer().Error().toStdString();
  EXPECT_EQ(host_->background_tasks()->RunningCount(), 0);
  EXPECT_TRUE(Importer().HasCommitted());
  EXPECT_EQ(Importer().Counts().value("matched").toInt(), 1);
  EXPECT_EQ(Importer().Counts().value("ratings").toInt(), 1);
  EXPECT_EQ(Importer().Counts().value("picks").toInt(), 1);
  EXPECT_EQ(Importer().Counts().value("collections").toInt(), 1);
  EXPECT_EQ(Importer().Counts().value("links").toInt(), 1);
  EXPECT_EQ(StoredRows().at(0).rating_, 5);
  EXPECT_EQ(StoredRows().at(0).photo_flag_, PhotoFlag::kPicked);
  EXPECT_TRUE(host_->project()->HasUnsavedProjectChanges());
  EXPECT_TRUE(host_->application_close()->CloseNeedsConfirmation());
  EXPECT_EQ(std::filesystem::last_write_time(project_.packed_path_), before_save);
  ASSERT_TRUE(WaitForFolderTree(*host_->folders()));
  ASSERT_TRUE(WaitForLibraryQuery(*host_));
  EXPECT_EQ(host_->library()->selection()->SelectedElementIds(), selection);
  EXPECT_EQ(host_->folders()->CurrentFolderElementId(), kLibraryRootFolderId);
  ASSERT_TRUE(Importer().CanShowCollections());
  ASSERT_TRUE(Importer().ShowCollections());
  EXPECT_EQ(host_->folders()->CurrentFolderFsPath().filename(), L"Field");
  ASSERT_TRUE(SaveProjectAndWait(*host_->project()));
  EXPECT_FALSE(host_->project()->HasUnsavedProjectChanges());
  Importer().Dismiss();
  ASSERT_NO_FATAL_FAILURE(Inspect());
  EXPECT_FALSE(Importer().HasChanges());
  EXPECT_FALSE(Importer().CanApply());
}

TEST_F(LightroomCatalogImportControllerTest, WriteFailureReturnsErrorAndClearsActiveTask) {
  RejectRatingIdentity();
  ASSERT_NO_FATAL_FAILURE(Inspect());
  ASSERT_TRUE(Importer().Apply());
  ASSERT_TRUE(WaitForOperation());
  ASSERT_EQ(Importer().CurrentPhase(), Phase::WriteError);
  EXPECT_TRUE(Importer().Error().contains(QStringLiteral("CHECK constraint failed")));
  EXPECT_EQ(host_->background_tasks()->RunningCount(), 0);
  EXPECT_TRUE(host_->project()->ProjectCloseBlockReason().isEmpty());
  EXPECT_FALSE(host_->project()->HasUnsavedProjectChanges());
  EXPECT_EQ(StoredRows().at(0).rating_, 0);
  EXPECT_EQ(Project()->GetAlbumBrowseService()->ListFolderTree().size(), 0u);
  ASSERT_TRUE(Importer().RetryReview());
  ASSERT_TRUE(WaitForOperation());
  EXPECT_EQ(Importer().CurrentPhase(), Phase::Review);
  EXPECT_TRUE(Importer().CanApply());
}

TEST_F(LightroomCatalogImportControllerTest, DestinationChangeRequiresAnotherConfirmation) {
  ASSERT_NO_FATAL_FAILURE(Inspect());
  Project()->GetImagePoolService()->SetPhotoFlag(project_.image_id_, PhotoFlag::kMarkedForDeletion);
  ASSERT_TRUE(Importer().Apply());
  ASSERT_TRUE(WaitForOperation());
  ASSERT_EQ(Importer().CurrentPhase(), Phase::Review);
  EXPECT_TRUE(Importer().ReviewChanged());
  EXPECT_EQ(Importer().Counts().value("retainedFlags").toInt(), 1);
  EXPECT_EQ(Importer().Counts().value("picks").toInt(), 0);
  EXPECT_EQ(StoredRows().at(0).rating_, 0);
  EXPECT_FALSE(host_->project()->HasUnsavedProjectChanges());
  ASSERT_TRUE(Importer().Apply());
  ASSERT_TRUE(WaitForOperation());
  EXPECT_EQ(Importer().CurrentPhase(), Phase::Result);
  EXPECT_EQ(Importer().Counts().value("retainedFlags").toInt(), 1);
  EXPECT_EQ(StoredRows().at(0).rating_, 5);
  EXPECT_EQ(StoredRows().at(0).photo_flag_, PhotoFlag::kMarkedForDeletion);
}

TEST_F(LightroomCatalogImportControllerTest, InvalidCatalogReportsReadErrorAndAllowsAnotherFile) {
  QFile invalid(PathToQString(temp_dir_ / "Invalid.lrcat"));
  ASSERT_TRUE(invalid.open(QIODevice::WriteOnly));
  ASSERT_GT(invalid.write("This file is not a Lightroom catalog"), 0);
  invalid.close();
  ASSERT_TRUE(Importer().Inspect(QUrl::fromLocalFile(invalid.fileName())));
  ASSERT_TRUE(WaitForOperation());
  EXPECT_EQ(Importer().CurrentPhase(), Phase::ReadError);
  EXPECT_EQ(Importer().CatalogName(), QStringLiteral("Invalid.lrcat"));
  EXPECT_FALSE(Importer().Error().isEmpty());
  EXPECT_EQ(host_->background_tasks()->RunningCount(), 0);
  EXPECT_TRUE(Importer().CanPick());
  ASSERT_NO_FATAL_FAILURE(Inspect());
}

}  // namespace
}  // namespace alcedo::ui::test

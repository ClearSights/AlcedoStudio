// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "app/project_package_backend.hpp"
#include "support/photo_stack_test_library.hpp"

namespace alcedo {
namespace {
using Status = LightroomImportResult::Status;

/// Catalog files are created with SQLite itself. Their original paths resolve only to stored
/// project records, so the fixture requires no photo bytes or Lightroom installation.
class ImportCatalogFile {
 public:
  ImportCatalogFile(const std::filesystem::path& path, const std::filesystem::path& root) {
    sqlite3*   db       = nullptr;
    const auto filename = path.u8string();
    const auto status   = sqlite3_open(reinterpret_cast<const char*>(filename.c_str()), &db);
    database_.reset(db);
    if (status != SQLITE_OK) throw std::runtime_error(sqlite3_errstr(status));
    Execute(R"sql(
      CREATE TABLE Adobe_variablesTable(name,value);
      INSERT INTO Adobe_variablesTable VALUES
        ('Adobe_DBVersion','1504001'), ('Adobe_storeProviderID','import-catalog-id');
      CREATE TABLE Adobe_images(id_local INTEGER PRIMARY KEY,id_global TEXT UNIQUE,
        masterImage,rating,pick,rootFile);
      CREATE TABLE AgLibraryRootFolder(id_local INTEGER PRIMARY KEY,absolutePath);
      CREATE TABLE AgLibraryFolder(id_local INTEGER PRIMARY KEY,pathFromRoot,rootFolder);
      CREATE TABLE AgLibraryFile(id_local INTEGER PRIMARY KEY,idx_filename,folder);
      INSERT INTO AgLibraryFolder VALUES (7,'',6);
      INSERT INTO AgLibraryFile VALUES (11,'stack0.jpg',7),(12,'stack1.jpg',7),(13,'stack2.jpg',7),
        (14,'stack3.jpg',7),(15,'missing.jpg',7);
      INSERT INTO Adobe_images VALUES (21,'photo-a',NULL,5,1,11),(22,'photo-b',NULL,4,-1,12),
        (23,'photo-c',NULL,3,1,13),(24,'photo-d',NULL,0,-1,14),(25,'photo-e',NULL,0,0,15);
      CREATE TABLE AgLibraryCollection(id_local INTEGER PRIMARY KEY,parent,name,creationId,systemOnly);
      CREATE TABLE AgLibraryCollectionImage(collection,image);
      INSERT INTO AgLibraryCollection VALUES
        (100,NULL,'Trips','com.adobe.ag.library.group',0),
        (101,100,'Summit','com.adobe.ag.library.collection',0),
        (102,100,'Empty','com.adobe.ag.library.collection',0),
        (103,100,'Incomplete','com.adobe.ag.library.collection',0),
        (104,100,'Smart','com.adobe.ag.library.smart_collection',0);
      INSERT INTO AgLibraryCollectionImage VALUES
        (101,21),(101,22),(101,23),(103,24),(103,25),(104,22);
      CREATE TABLE AgLibraryFolderStack(id_local INTEGER PRIMARY KEY,id_global TEXT UNIQUE);
      CREATE TABLE AgLibraryFolderStackData(stack,stackParent,stackCount);
      CREATE TABLE AgLibraryFolderStackImage(stack,image,position);
      INSERT INTO AgLibraryFolderStack VALUES (200,'folder-stack');
      INSERT INTO AgLibraryFolderStackData VALUES (200,25,4);
      INSERT INTO AgLibraryFolderStackImage VALUES (200,22,1),(200,25,2),(200,21,3),(200,23,4);
      CREATE TABLE AgLibraryCollectionStack(id_local INTEGER PRIMARY KEY,id_global TEXT UNIQUE,collection);
      CREATE TABLE AgLibraryCollectionStackData(stack,collection,stackParent,stackCount);
      CREATE TABLE AgLibraryCollectionStackImage(stack,collection,image,position);
      INSERT INTO AgLibraryCollectionStack VALUES (201,'collection-stack',101),(202,'incomplete-stack',103);
      INSERT INTO AgLibraryCollectionStackData VALUES (201,101,23,3),(202,103,24,2);
      INSERT INTO AgLibraryCollectionStackImage VALUES
        (201,101,21,1),(201,101,22,2),(201,101,23,3),(202,103,24,1),(202,103,25,2);
    )sql");
    const auto                                           original = root.generic_u8string();
    const std::unique_ptr<char, decltype(&sqlite3_free)> insert(
        sqlite3_mprintf("INSERT INTO AgLibraryRootFolder VALUES (6,%Q)",
                        reinterpret_cast<const char*>(original.c_str())),
        sqlite3_free);
    if (!insert) throw std::bad_alloc();
    Execute(insert.get());
  }
  void Execute(const char* sql) {
    if (sqlite3_exec(database_.get(), sql, nullptr, nullptr, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(database_.get()));
  }

 private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database_{nullptr, sqlite3_close};
};

class LightroomCatalogImportTest : public test::PhotoStackProjectTest {
 protected:
  const std::filesystem::path        catalog_path  = temp / "Outdoor.lrcat";
  const std::filesystem::path        original_root = temp / "offline";
  std::unique_ptr<ImportCatalogFile> catalog;
  std::vector<image_id_t>            images;

  void                               SetUp() override {
    PhotoStackProjectTest::SetUp();
    const auto rows = project->GetAlbumBrowseService()->ReadAlbumFileRows(files);
    ASSERT_EQ(rows.size(), files.size());
    auto pool = project->GetImagePoolService();
    for (std::size_t i = 0; i < rows.size(); ++i) {
      images.push_back(rows[i].image_id_);
      pool->Write_NoSync<void>(images.back(), [&](const auto& image) {
        image->image_path_ = original_root / std::format(L"stack{}.jpg", i);
      });
    }
    ASSERT_TRUE(pool->SyncWithStorage().failed_images_.empty());
    catalog = std::make_unique<ImportCatalogFile>(catalog_path, original_root);
  }

  auto Import() -> LightroomCatalogImportService& {
    return *project->GetLightroomCatalogImportService();
  }
  auto Folder(const wchar_t* path) -> sl_element_id_t {
    return project->GetSleeveService()->ResolveFolder(path)->element_id_;
  }
  auto Rows() -> std::vector<SearchResultRow> {
    return project->GetAlbumBrowseService()->ReadAlbumFileRows(files);
  }
  auto Marks() -> std::vector<std::string> {
    return TextRows(
        "SELECT to_json({id:id, rating:rating, flag:photo_flag, metadata:metadata})::VARCHAR "
        "FROM Image ORDER BY id");
  }
  auto IdentityCount() -> int64_t {
    return Number({"SELECT COUNT(*) FROM LightroomImportIdentity", {}});
  }
  auto DirtyElements() -> std::vector<sl_element_id_t> {
    return project->GetSleeveService()->Read<std::vector<sl_element_id_t>>([](FileSystem& fs) {
      std::vector<sl_element_id_t> ids;
      for (const auto& row : fs.DirtyElements()) ids.push_back(row->element_id_);
      return ids;
    });
  }

  void PackAndReopen() {
    const auto db_copy = temp / "storage-copy.db";
    const auto package = temp / "imported.alcd";
    project->SaveProject(meta_path);
    QString error;
    ASSERT_TRUE(project_pack::CreateLiveDbSnapshot(project, db_copy, &error))
        << error.toStdString();
    ASSERT_TRUE(project_pack::WritePackedProject(package, meta_path, db_copy, &error))
        << error.toStdString();
    project.reset();
    ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(
        package, temp / "reopen", QStringLiteral("Import"), &db_path, &meta_path, &error))
        << error.toStdString();
    project = std::make_shared<ProjectService>(db_path, meta_path, ProjectOpenMode::kLoadExisting);
  }
};

TEST_F(LightroomCatalogImportTest, PreservesExistingRatingsPicksAndDeleteMarks) {
  auto pool = project->GetImagePoolService();
  pool->SetPhotoFlag(images[2], PhotoFlag::kMarkedForDeletion);
  pool->SetPhotoFlag(images[3], PhotoFlag::kPicked);
  auto review = Import().Inspect(catalog_path);
  EXPECT_EQ(review.Counts().ratings, 1u);
  EXPECT_EQ(review.Counts().retained_ratings, 2u);
  EXPECT_EQ(review.Counts().retained_flags, 2u);
  EXPECT_EQ(review.Counts().picks, 1u);
  EXPECT_EQ(review.Counts().delete_marks, 1u);
  EXPECT_EQ(IdentityCount(), 0);
  ASSERT_EQ(Import().Apply(review).status, Status::kApplied);
  const auto rows = Rows();
  ASSERT_EQ(rows.size(), files.size());
  EXPECT_EQ(rows[0].rating_, 5);
  EXPECT_EQ(rows[1].rating_, 1);
  EXPECT_EQ(rows[2].rating_, 2);
  EXPECT_EQ(rows[0].photo_flag_, PhotoFlag::kPicked);
  EXPECT_EQ(rows[1].photo_flag_, PhotoFlag::kMarkedForDeletion);
  EXPECT_EQ(rows[2].photo_flag_, PhotoFlag::kMarkedForDeletion);
  EXPECT_EQ(rows[3].photo_flag_, PhotoFlag::kPicked);
  pool->Read<void>(images[0], [](const auto& image) {
    EXPECT_EQ(image->exif_display_.rating_, 5);
    EXPECT_EQ(image->photo_flag_, PhotoFlag::kPicked);
    EXPECT_EQ(image->GetSyncState(), ImageSyncState::SYNCED);
  });
  EXPECT_EQ(
      Number({"SELECT CAST(json_extract(metadata, '$.Rating') AS INTEGER) FROM Image WHERE id = ?",
              {static_cast<int64_t>(images[0])}}),
      5);
}

TEST_F(LightroomCatalogImportTest, ImportsMatchedLinksWithoutCreatingPhotos) {
  ASSERT_TRUE(project->GetSleeveService()->CreateFolder(L"/", L"Outdoor").second.success_);
  const auto photo_count     = Number({"SELECT COUNT(*) FROM FileImage", {}});
  const auto image_count     = Number({"SELECT COUNT(*) FROM Image", {}});
  const auto file_references = TextRows(
      "SELECT CAST(ref_count AS VARCHAR) FROM Element "
      "WHERE type = 0 ORDER BY id");
  auto review = Import().Inspect(catalog_path);
  EXPECT_EQ(review.Counts().collections, 3u);
  EXPECT_EQ(review.Counts().collection_sets, 1u);
  EXPECT_EQ(review.Counts().collection_links, 4u);
  EXPECT_EQ(review.Counts().collection_stacks, 1u);
  EXPECT_EQ(review.Counts().skipped_stacks, 1u);
  const auto result = Import().Apply(review);
  ASSERT_EQ(result.status, Status::kApplied);
  EXPECT_EQ(result.counts, review.Counts());
  auto expected_files = Files({0, 1, 2, 3});
  std::ranges::sort(expected_files);
  EXPECT_EQ(result.changed_files, expected_files);
  EXPECT_EQ(result.catalog_group, Folder(L"/Outdoor (2)"));
  const auto summit = Folder(L"/Outdoor (2)/Trips/Summit");
  auto       sleeve = project->GetSleeveService();
  EXPECT_EQ(sleeve->Read<std::vector<sl_element_id_t>>(
                [summit](FileSystem& fs) { return fs.ListFileIds(summit); }),
            Files({0, 1, 2}));
  const auto empty = Folder(L"/Outdoor (2)/Trips/Empty");
  const auto incomplete = Folder(L"/Outdoor (2)/Trips/Incomplete");
  EXPECT_EQ(result.created_folders.size(), 5u);
  EXPECT_NE(std::ranges::find(result.created_folders, summit), result.created_folders.end());
  EXPECT_EQ(sleeve->Read<std::vector<sl_element_id_t>>(
                [incomplete](FileSystem& fs) { return fs.ListFileIds(incomplete); }),
            Files({3}));
  EXPECT_EQ(
      Number({"SELECT COUNT(*) FROM FolderContent WHERE folder_id = ?", {std::int64_t(empty)}}), 0);
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM FileImage", {}}), photo_count);
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM Image", {}}), image_count);
  EXPECT_EQ(TextRows("SELECT CAST(ref_count AS VARCHAR) FROM Element WHERE type = 0 ORDER BY id"),
            file_references);
  ASSERT_EQ(result.created_stacks.size(), 2);
  EXPECT_EQ(Cover(result.created_stacks[1]), files[2]);
  EXPECT_EQ(Stacks().ReadMemberIds(result.created_stacks[1], AlbumScope{summit}), Files({2, 0, 1}));
  ASSERT_NO_FATAL_FAILURE(PackAndReopen());
  EXPECT_EQ(Folder(L"/Outdoor (2)/Trips/Summit"), summit);
  EXPECT_EQ(Stacks().ReadMemberIds(result.created_stacks[1], AlbumScope{summit}), Files({2, 0, 1}));
  EXPECT_EQ(Rows()[0].rating_, 5);
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM FileImage", {}}), photo_count);
  EXPECT_FALSE(Import().Inspect(catalog_path).HasChanges());
}

TEST_F(LightroomCatalogImportTest, KeepsPartialStackWithOriginalOrderAndReplacesMissingCover) {
  auto review = Import().Inspect(catalog_path);
  EXPECT_EQ(review.Counts().partial_folder_stacks, 1u);
  const auto result = Import().Apply(review);
  ASSERT_EQ(result.status, Status::kApplied);
  ASSERT_EQ(result.created_stacks.size(), 2u);
  const auto& folder     = result.created_stacks[0];
  const auto& collection = result.created_stacks[1];
  EXPECT_EQ(Cover(folder), files[1]);
  EXPECT_EQ(Stacks().ReadMemberIds(folder), Files({1, 0, 2}));
  EXPECT_EQ(Cover(collection), files[2]);
  EXPECT_EQ(
      TextRows(std::format("SELECT CAST(file_id AS VARCHAR) FROM PhotoStackMember "
                           "WHERE stack_id = '{}' ORDER BY member_order",
                           collection)),
      (std::vector{std::to_string(files[0]), std::to_string(files[1]), std::to_string(files[2])}));
}

TEST_F(LightroomCatalogImportTest, RepeatImportPreservesClearedRatingAndDeletedCollection) {
  auto review = Import().Inspect(catalog_path);
  ASSERT_EQ(Import().Apply(review).status, Status::kApplied);
  auto pool = project->GetImagePoolService();
  pool->Write_NoSync<void>(images[0], [](const auto& image) { image->SetRating(0); });
  pool->Write_NoSync<void>(images[1], [](const auto& image) { image->SetRating(0); });
  ASSERT_TRUE(pool->SyncWithStorage().failed_images_.empty());
  pool->SetPhotoFlag(images[0], PhotoFlag::kUnflagged);
  ASSERT_TRUE(project->GetSleeveService()->DeletePath(L"/Outdoor/Trips/Summit").success_);
  const auto identities = IdentityCount();
  auto       next       = Import().Inspect(catalog_path);
  EXPECT_FALSE(next.HasChanges());
  EXPECT_EQ(Import().Apply(next).status, Status::kNoChanges);
  EXPECT_EQ(Rows()[0].rating_, 0);
  EXPECT_EQ(Rows()[1].rating_, 0);
  EXPECT_EQ(Rows()[0].photo_flag_, PhotoFlag::kUnflagged);
  EXPECT_THROW(Folder(L"/Outdoor/Trips/Summit"), std::runtime_error);
  EXPECT_EQ(IdentityCount(), identities);
}

TEST_F(LightroomCatalogImportTest, ChangedLiveRatingReturnsRevisedReviewBeforeAnyWrites) {
  auto review = Import().Inspect(catalog_path);
  ASSERT_EQ(review.Counts().ratings, 1u);
  auto pool = project->GetImagePoolService();
  pool->Write_NoSync<void>(images[0], [](const auto& image) { image->SetRating(2); });
  const auto before = OrganizationRows();
  EXPECT_EQ(Import().Apply(review).status, Status::kReviewChanged);
  EXPECT_EQ(review.Counts().ratings, 0u);
  EXPECT_EQ(review.Counts().retained_ratings, 3u);
  EXPECT_EQ(OrganizationRows(), before);
  EXPECT_EQ(IdentityCount(), 0);
  ASSERT_EQ(Import().Apply(review).status, Status::kApplied);
  pool->Read<void>(images[0], [](const auto& image) {
    EXPECT_EQ(image->exif_display_.rating_, 2);
    EXPECT_EQ(image->photo_flag_, PhotoFlag::kPicked);
    EXPECT_EQ(image->GetSyncState(), ImageSyncState::MODIFIED);
  });
}

TEST_F(LightroomCatalogImportTest, ExistingExactStackReusedAndOtherOverlapPreserved) {
  const auto exact  = Create({1, 0, 2}, 1);
  auto       review = Import().Inspect(catalog_path);
  EXPECT_EQ(review.Counts().existing_stacks, 1u);
  EXPECT_EQ(review.Counts().folder_stacks, 0u);
  ASSERT_EQ(Import().Apply(review).status, Status::kApplied);
  EXPECT_EQ(Stacks().ReadMemberIds(exact), Files({1, 0, 2}));
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM PhotoStack WHERE collection_id IS NULL", {}}), 1);

  catalog->Execute(
      "UPDATE AgLibraryFolderStack SET id_global = 'overlapping-unseen';"
      "UPDATE AgLibraryFolderStackData SET stackParent = 21;");
  auto overlap = Import().Inspect(catalog_path);
  EXPECT_EQ(overlap.Counts().skipped_stacks, 2u);
  EXPECT_FALSE(overlap.HasChanges());
  EXPECT_EQ(Stacks().ReadMemberIds(exact), Files({1, 0, 2}));
}

TEST_F(LightroomCatalogImportTest, ChangedPathRecomputesCollectionAndStackMembersBeforeApply) {
  auto review = Import().Inspect(catalog_path);
  ASSERT_EQ(review.Counts().matched_photos, 4u);
  auto pool = project->GetImagePoolService();
  pool->Write_NoSync<void>(
      images[1], [&](const auto& image) { image->image_path_ = original_root / "moved.jpg"; });
  ASSERT_TRUE(pool->SyncWithStorage().failed_images_.empty());
  const auto before = OrganizationRows();
  EXPECT_EQ(Import().Apply(review).status, Status::kReviewChanged);
  EXPECT_EQ(review.Counts().matched_photos, 3u);
  EXPECT_EQ(review.Counts().collection_stacks, 0u);
  EXPECT_EQ(review.Counts().skipped_stacks, 2u);
  EXPECT_EQ(OrganizationRows(), before);
  EXPECT_EQ(IdentityCount(), 0);
  const auto result = Import().Apply(review);
  ASSERT_EQ(result.status, Status::kApplied);
  ASSERT_EQ(result.created_stacks.size(), 1u);
  EXPECT_EQ(Stacks().ReadMemberIds(result.created_stacks.front()), Files({0, 2}));
}

TEST_F(LightroomCatalogImportTest, StackWriteFailureRollsBackRatingFlagCollectionAndIdentity) {
  auto       sleeve  = project->GetSleeveService();
  const auto pending = sleeve->Write_NoSync<sl_element_id_t>([this](FileSystem& fs) {
    const auto folder = fs.CreateFolderIn(kLibraryRootFolderId, L"Pending")->element_id_;
    fs.LinkFileToFolder(files[4], folder);
    return folder;
  });
  auto       pool    = project->GetImagePoolService();
  pool->Write_NoSync<void>(images[2], [](const auto& image) { image->SetRating(4); });
  Execute("DROP INDEX idx_photo_stack_collection");
  Execute("DROP TABLE PhotoStack");
  Execute(
      "CREATE TABLE PhotoStack (stack_id VARCHAR PRIMARY KEY, cover_file_id BIGINT NOT NULL "
      "CHECK(cover_file_id = 0), collection_id BIGINT)");
  auto review = Import().Inspect(catalog_path);
  ASSERT_EQ(review.Counts().folder_stacks, 1u);
  const auto before = OrganizationRows();
  const auto marks  = Marks();
  const auto dirty  = DirtyElements();
  try {
    (void)Import().Apply(review);
    FAIL() << "The stack cover constraint must reject the import";
  } catch (const duckorm::StatementError& error) {
    EXPECT_NE(std::string_view(error.what()).find("CHECK constraint failed"), std::string_view::npos);
  }
  EXPECT_EQ(OrganizationRows(), before);
  EXPECT_EQ(Marks(), marks);
  EXPECT_EQ(IdentityCount(), 0);
  EXPECT_EQ(DirtyElements(), dirty);
  EXPECT_EQ(Folder(L"/Pending"), pending);
  EXPECT_EQ(sleeve->Read<std::vector<sl_element_id_t>>(
                [pending](FileSystem& fs) { return fs.ListFileIds(pending); }),
            Files({4}));
  EXPECT_THROW(Folder(L"/Outdoor"), std::runtime_error);
  pool->Read<void>(images[2], [](const auto& image) {
    EXPECT_EQ(image->exif_display_.rating_, 4);
    EXPECT_EQ(image->GetSyncState(), ImageSyncState::MODIFIED);
  });

  Execute("DROP TABLE PhotoStack");
  Execute(
      "CREATE TABLE PhotoStack (stack_id VARCHAR PRIMARY KEY, cover_file_id BIGINT NOT NULL, "
      "collection_id BIGINT)");
  ASSERT_EQ(Import().Apply(review).status, Status::kApplied);
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM Element WHERE id = ?", {int64_t(pending)}}), 1);
  EXPECT_TRUE(DirtyElements().empty());
}

}  // namespace
}  // namespace alcedo

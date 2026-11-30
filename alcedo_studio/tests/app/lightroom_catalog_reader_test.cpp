// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "app/lightroom_catalog_reader.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "support/test_temp_directory.hpp"

namespace alcedo {
namespace {

class CatalogFile {
 public:
  explicit CatalogFile(bool add_schema = true) {
    sqlite3*   handle = nullptr;
    const auto path   = path_.u8string();
    const auto result = sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()), &handle,
                                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    db_.reset(handle);
    if (result != SQLITE_OK) throw std::runtime_error(sqlite3_errstr(result));
    if (!add_schema) return;
    Exec(R"sql(
      PRAGMA journal_mode=WAL;
      PRAGMA wal_autocheckpoint=0;
      CREATE TABLE Adobe_variablesTable(name,value);
      INSERT INTO Adobe_variablesTable VALUES
        ('Adobe_DBVersion','1504001'), ('Adobe_storeProviderID','source-catalog-id');
      CREATE TABLE Adobe_images(id_local INTEGER PRIMARY KEY,id_global TEXT UNIQUE,
        masterImage,rating,pick,rootFile);
      CREATE TABLE AgLibraryRootFolder(id_local INTEGER PRIMARY KEY,absolutePath);
      CREATE TABLE AgLibraryFolder(id_local INTEGER PRIMARY KEY,pathFromRoot,rootFolder);
      CREATE TABLE AgLibraryFile(id_local INTEGER PRIMARY KEY,idx_filename,folder);
      INSERT INTO AgLibraryFolder VALUES (7,'session/',6);
      INSERT INTO AgLibraryFile VALUES (11,'offline-a.dng',7),(12,'offline-b.dng',7);
    )sql");
    const auto original = OriginalRoot().generic_u8string();
    const std::unique_ptr<char, decltype(&sqlite3_free)> insert(
        sqlite3_mprintf("INSERT INTO AgLibraryRootFolder VALUES (6,%Q)",
                        reinterpret_cast<const char*>(original.c_str())),
        sqlite3_free);
    if (!insert) throw std::bad_alloc();
    Exec(insert.get());
  }

  void Exec(const char* sql) {
    if (sqlite3_exec(db_.get(), sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
      throw std::runtime_error(sqlite3_errmsg(db_.get()));
    }
  }

  void AddCollections() {
    Exec(R"sql(
      CREATE TABLE AgLibraryCollection(id_local INTEGER PRIMARY KEY,parent,name,creationId,systemOnly);
      CREATE TABLE AgLibraryCollectionImage(collection,image);
      INSERT INTO AgLibraryCollection VALUES
        (101,NULL,'Trips','com.adobe.ag.library.group',0),
        (102,101,'Regular','com.adobe.ag.library.collection',0.0),
        (103,101,'Smart','com.adobe.ag.library.smart_collection',0),
        (104,NULL,'Quick','com.adobe.ag.library.collection',1),
        (105,101,'Empty','com.adobe.ag.library.collection',''),
        (106,NULL,'Smart Only','com.adobe.ag.library.group',0),
        (107,106,'Smart Child','com.adobe.ag.library.smart_collection',0);
      INSERT INTO AgLibraryCollectionImage VALUES (102,22),(102,21),(103,22),(104,21);
    )sql");
  }

  void AddStacks() {
    Exec(R"sql(
      CREATE TABLE AgLibraryFolderStack(id_local INTEGER PRIMARY KEY,id_global TEXT UNIQUE);
      CREATE TABLE AgLibraryFolderStackData(stack,stackParent,stackCount);
      CREATE TABLE AgLibraryFolderStackImage(stack,image,position);
      INSERT INTO AgLibraryFolderStack VALUES (901,'folder-stack-id');
      INSERT INTO AgLibraryFolderStackData VALUES (901,21,2);
      INSERT INTO AgLibraryFolderStackImage VALUES (901,22,2.5),(901,21,1.0);
      CREATE TABLE AgLibraryCollectionStack(id_local INTEGER PRIMARY KEY,id_global TEXT UNIQUE,collection);
      CREATE TABLE AgLibraryCollectionStackData(stack,collection,stackParent,stackCount);
      CREATE TABLE AgLibraryCollectionStackImage(stack,collection,image,position);
      INSERT INTO AgLibraryCollectionStack VALUES (902,'collection-stack-id',102);
      INSERT INTO AgLibraryCollectionStackData VALUES (902,102,22,2);
      INSERT INTO AgLibraryCollectionStackImage VALUES (902,102,21,2),(902,102,22,1);
    )sql");
  }

  auto Path() const -> const std::filesystem::path& { return path_; }
  auto OriginalRoot() const -> std::filesystem::path { return directory_ / "offline"; }

 private:
  test::TestTempDirectory                            directory_;
  std::filesystem::path                              path_ = directory_ / "Test catalog.lrcat";
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr, sqlite3_close};
};

auto ReadBytes(const std::filesystem::path& path) -> std::string {
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("Cannot read fixture bytes");
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

TEST(LightroomCatalogReaderTest, ReadsCommittedCatalogRowsFromWalWithoutChangingCatalog) {
  CatalogFile source;
  source.Exec(
      "INSERT INTO Adobe_images VALUES (21,'photo-a',NULL,5.0,1.0,11),"
      "(22,'photo-b',NULL,NULL,-1.0,12);");
  source.Exec("BEGIN IMMEDIATE; INSERT INTO Adobe_images VALUES (23,'pending',NULL,4,0,11);");
  const auto wal_path   = std::filesystem::path(source.Path()).concat("-wal");
  const auto before     = ReadBytes(source.Path());
  const auto wal_before = ReadBytes(wal_path);
  ASSERT_GT(wal_before.size(), 32);
  ASSERT_FALSE(std::filesystem::exists(source.OriginalRoot()));

  const auto catalog = ReadLightroomCatalog(source.Path());

  EXPECT_EQ(catalog.id, "source-catalog-id");
  EXPECT_EQ(catalog.database_version, 1504001);
  ASSERT_EQ(catalog.photos.size(), 2);
  EXPECT_EQ(catalog.photos[0].id, 21);
  EXPECT_EQ(catalog.photos[0].uuid, "photo-a");
  EXPECT_EQ(catalog.photos[0].original_path, source.OriginalRoot() / "session/offline-a.dng");
  EXPECT_EQ(catalog.photos[0].rating, 5);
  EXPECT_EQ(catalog.photos[0].flag, PhotoFlag::kPicked);
  EXPECT_EQ(catalog.photos[1].id, 22);
  EXPECT_FALSE(catalog.photos[1].rating);
  EXPECT_EQ(catalog.photos[1].flag, PhotoFlag::kMarkedForDeletion);
  EXPECT_TRUE(catalog.collections.empty());
  EXPECT_TRUE(catalog.stacks.empty());
  EXPECT_TRUE(catalog.issues.empty());
  EXPECT_EQ(ReadBytes(source.Path()), before);
  EXPECT_EQ(ReadBytes(wal_path), wal_before);
  source.Exec("ROLLBACK;");
}

TEST(LightroomCatalogReaderTest, DistinguishesRegularCollectionsFromSmartRules) {
  CatalogFile source;
  source.AddCollections();

  const auto catalog = ReadLightroomCatalog(source.Path());

  using enum LightroomCollection::Kind;
  ASSERT_EQ(catalog.collections.size(), 3);
  EXPECT_EQ(catalog.collections[0].id, 101);
  EXPECT_EQ(catalog.collections[0].name, "Trips");
  EXPECT_EQ(catalog.collections[0].kind, kSet);
  EXPECT_FALSE(catalog.collections[0].parent_id);
  EXPECT_EQ(catalog.collections[1].kind, kRegular);
  EXPECT_EQ(catalog.collections[1].parent_id, 101);
  EXPECT_EQ(catalog.collections[1].photos, (std::vector<LightroomId>{21, 22}));
  EXPECT_EQ(catalog.collections[2].id, 105);
  EXPECT_TRUE(catalog.collections[2].photos.empty());
  EXPECT_EQ(std::ranges::count(catalog.issues, LightroomRecordProblem::kUnsupportedCollection,
                               &LightroomCatalogIssue::problem),
            3);
}

TEST(LightroomCatalogReaderTest, ReadsBothStackScopesAndTheirCovers) {
  CatalogFile source;
  source.AddCollections();
  source.AddStacks();

  const auto catalog = ReadLightroomCatalog(source.Path());

  ASSERT_EQ(catalog.stacks.size(), 2);
  EXPECT_EQ(catalog.stacks[0].id, 901);
  EXPECT_EQ(catalog.stacks[0].uuid, "folder-stack-id");
  EXPECT_FALSE(catalog.stacks[0].collection_id);
  EXPECT_EQ(catalog.stacks[0].cover, 21);
  EXPECT_EQ(catalog.stacks[0].photos, (std::vector<LightroomId>{21, 22}));
  EXPECT_EQ(catalog.stacks[1].collection_id, 102);
  EXPECT_EQ(catalog.stacks[1].cover, 22);
  EXPECT_EQ(catalog.stacks[1].photos, (std::vector<LightroomId>{22, 21}));
}

TEST(LightroomCatalogReaderTest, OmitsInvalidPhotoRowsAndIdentifiesVirtualCopies) {
  CatalogFile source;
  source.Exec(
      "INSERT INTO Adobe_images VALUES (21,'photo-a',NULL,0,0,11),"
      "(22,'copy-a',21,5,1,11),(23,'invalid-rating',NULL,2.5,0,12),"
      "(24,'missing-file',NULL,3,0,999),(25,'invalid-flag',NULL,3,2,12);");
  source.Exec(
      "INSERT INTO AgLibraryFile VALUES (13,'../../escape.dng',7);"
      "INSERT INTO Adobe_images VALUES (26,'escaped-file',NULL,3,0,13);");

  const auto catalog = ReadLightroomCatalog(source.Path());

  ASSERT_EQ(catalog.photos.size(), 1);
  EXPECT_EQ(catalog.photos.front().id, 21);
  EXPECT_FALSE(catalog.photos.front().rating);
  EXPECT_EQ(catalog.photos.front().flag, PhotoFlag::kUnflagged);
  ASSERT_EQ(catalog.issues.size(), 5);
  EXPECT_EQ(catalog.issues[0].record_id, 22);
  EXPECT_EQ(catalog.issues[0].member_id, 21);
  EXPECT_EQ(catalog.issues[0].problem, LightroomRecordProblem::kVirtualCopy);
  EXPECT_EQ(catalog.issues[1].record_id, 23);
  EXPECT_EQ(catalog.issues[1].original_path, source.OriginalRoot() / "session/offline-b.dng");
  EXPECT_EQ(catalog.issues[2].record_id, 24);
  EXPECT_EQ(catalog.issues[3].record_id, 25);
  EXPECT_EQ(catalog.issues[4].record_id, 26);
}

TEST(LightroomCatalogReaderTest, RejectsStackWithRepeatedPositionOrMismatchedCollection) {
  CatalogFile source;
  source.AddCollections();
  source.AddStacks();
  source.Exec(
      "UPDATE AgLibraryFolderStackImage SET position=1;"
      "UPDATE AgLibraryCollectionStackImage SET collection=101 WHERE image=21;");

  const auto catalog = ReadLightroomCatalog(source.Path());

  EXPECT_TRUE(catalog.stacks.empty());
  EXPECT_TRUE(std::ranges::any_of(catalog.issues, [](const auto& issue) {
    return issue.kind == LightroomRecordKind::kFolderStack && issue.record_id == 901 &&
           issue.member_id == 22;
  }));
  EXPECT_TRUE(std::ranges::any_of(catalog.issues, [](const auto& issue) {
    return issue.kind == LightroomRecordKind::kCollectionStack && issue.record_id == 902 &&
           issue.member_id == 21;
  }));
}

TEST(LightroomCatalogReaderTest, ReportsMissingRequiredAndIncompleteOptionalSchema) {
  {
    const CatalogFile unknown(false);
    EXPECT_THROW((void)ReadLightroomCatalog(unknown.Path()), std::runtime_error);
  }
  CatalogFile partial;
  partial.Exec("CREATE TABLE AgLibraryFolderStack(id_local,id_global);");
  EXPECT_THROW((void)ReadLightroomCatalog(partial.Path()), std::runtime_error);
}

}  // namespace
}  // namespace alcedo

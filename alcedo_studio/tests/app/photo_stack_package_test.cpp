//  Copyright 2026 Alcedo Studio contributors
//  SPDX-License-Identifier: GPL-3.0-only
//  Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include <duckdb.h>
#include <gtest/gtest.h>

#include <QString>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "app/import_service.hpp"
#include "app/mount_tree.hpp"
#include "app/project_package_backend.hpp"
#include "app/sleeve_service.hpp"
#include "image/color_label.hpp"
#include "image/image.hpp"
#include "json.hpp"
#include "sleeve/sleeve_element/sleeve_folder.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/store/mount/mount_store.hpp"
#include "storage/store/store_types.hpp"
#include "support/non_raw_import_files.hpp"
#include "support/photo_stack_test_library.hpp"
#include "support/storage_invariants.hpp"
#include "type/mount_records.hpp"
#include "type/source_file_record.hpp"
#include "type/type.hpp"
#include "utils/string/convert.hpp"

namespace alcedo {
namespace {
class PhotoStackPackageTest : public test::PhotoStackProjectTest {
 protected:
  void WriteLegacyMetadata(std::string_view version) {
    auto metadata = nlohmann::json::parse(std::ifstream(meta_path, std::ios::binary));
    metadata["project_file_version"] = std::string(version);
    metadata["project_file_max_supported_version"] = std::string(version);
    metadata.erase("data_summary");
    std::ofstream out(meta_path, std::ios::binary | std::ios::trunc);
    out << metadata.dump(2);
  }

  void RemoveStackTables() {
    Execute("DROP TABLE PhotoStackMember");
    Execute("DROP TABLE PhotoStack");
    Execute("DROP TABLE LightroomImportIdentity");
  }

  void ReopenWithPreStackSchema(std::string_view version) {
    project->SaveProject(meta_path);
    RemoveStackTables();
    WriteLegacyMetadata(version);
    project.reset();
    project = std::make_shared<ProjectService>(db_path, meta_path, ProjectOpenMode::kLoadExisting);
  }

  /// Recreate the old key and columns so the production loader must migrate the fixture.
  void UseLegacyStackSchema() {
    Execute("DROP TABLE LightroomImportIdentity");
    Execute("DROP INDEX idx_photo_stack_collection");
    Execute("ALTER TABLE PhotoStack DROP COLUMN collection_id");
    Execute("DROP INDEX idx_photo_stack_member_stack");
    Execute("DROP INDEX idx_photo_stack_member_file");
    Execute("ALTER TABLE PhotoStackMember RENAME TO ScopedMembers");
    Execute(
        "CREATE TABLE PhotoStackMember(file_id BIGINT PRIMARY KEY, stack_id VARCHAR NOT NULL, "
        "member_order BIGINT NOT NULL CHECK (member_order >= 0), UNIQUE(stack_id, member_order))");
    Execute(
        "INSERT INTO PhotoStackMember SELECT file_id, stack_id, member_order FROM ScopedMembers");
    Execute("DROP TABLE ScopedMembers");
    Execute("CREATE INDEX idx_photo_stack_member_stack ON PhotoStackMember(stack_id)");
  }

  void ReopenPackedProject() {
    const auto snapshot = temp / "packed-copy.db";
    const auto packed   = temp / "project.alcd";
    QString    error;
    ASSERT_TRUE(project_pack::CreateLiveDbSnapshot(project, snapshot, &error))
        << error.toStdString();
    ASSERT_TRUE(project_pack::WritePackedProject(packed, meta_path, snapshot, &error))
        << error.toStdString();
    project.reset();
    ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(
        packed, temp / "unpacked", QStringLiteral("Stacks"), &db_path, &meta_path, &error))
        << error.toStdString();
    project = std::make_shared<ProjectService>(db_path, meta_path, ProjectOpenMode::kLoadExisting);
  }
};

TEST_F(PhotoStackPackageTest, LegacyLibraryStackKeepsMemberOrderAndCover) {
  const auto stack = Create({2, 0, 1}, 2);
  Execute(std::format("UPDATE PhotoStack SET cover_file_id = {}", files[1]));
  Execute("UPDATE PhotoStackMember SET member_order = member_order + 10");
  Execute(
      std::format("UPDATE Image SET photo_flag = 1 WHERE id = "
                  "(SELECT image_id FROM FileImage WHERE file_id = {})",
                  files[1]));
  const auto before = StackRows();
  project->SaveProject(meta_path);
  UseLegacyStackSchema();
  WriteLegacyMetadata("0.16.1");

  ASSERT_NO_FATAL_FAILURE(ReopenPackedProject());

  EXPECT_EQ(StackRows(), before);
  EXPECT_EQ(Stacks().ReadMemberIds(stack), Files({1, 2, 0}));
  EXPECT_EQ(Cover(stack), files[1]);
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM PhotoStack WHERE collection_id IS NULL", {}}), 1);
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM LightroomImportIdentity", {}}), 0);
  const auto rows = project->GetAlbumBrowseService()->ReadAlbumFileRows(Files({1}));
  ASSERT_EQ(rows.size(), 1);
  EXPECT_EQ(rows.front().rating_, 1);
  EXPECT_EQ(rows.front().photo_flag_, PhotoFlag::kPicked);
  Reopen();
  EXPECT_EQ(StackRows(), before);
}

TEST_F(PhotoStackPackageTest, PackedStackVersion016KeepsLibraryStacksAndMigratesDeleteMarks) {
  const auto stack  = Create({0, 1}, 0);
  const auto before = StackRows();
  project->SaveProject(meta_path);
  UseLegacyStackSchema();
  Execute("ALTER TABLE Image ALTER COLUMN photo_flag DROP DEFAULT");
  Execute("ALTER TABLE Image ALTER COLUMN photo_flag SET DATA TYPE BOOLEAN USING false");
  Execute("ALTER TABLE Image RENAME COLUMN photo_flag TO delete_mark");
  Execute("ALTER TABLE Image ALTER COLUMN delete_mark SET DEFAULT FALSE");
  Execute(
      std::format("UPDATE Image SET delete_mark = TRUE WHERE id = "
                  "(SELECT image_id FROM FileImage WHERE file_id = {})",
                  files[1]));
  WriteLegacyMetadata("0.16.0");

  ASSERT_NO_FATAL_FAILURE(ReopenPackedProject());

  EXPECT_EQ(StackRows(), before);
  EXPECT_EQ(Stacks().ReadMemberIds(stack), Files({0, 1}));
  const auto rows = project->GetAlbumBrowseService()->ReadAlbumFileRows(Files({1}));
  ASSERT_EQ(rows.size(), 1);
  EXPECT_EQ(rows.front().rating_, 1);
  EXPECT_EQ(rows.front().photo_flag_, PhotoFlag::kMarkedForDeletion);
}

TEST_F(PhotoStackPackageTest, PackedPickVersion016GainsEmptyStackTablesAndKeepsPicks) {
  Execute(
      std::format("UPDATE Image SET photo_flag = 1 WHERE id = "
                  "(SELECT image_id FROM FileImage WHERE file_id = {})",
                  files[1]));
  project->SaveProject(meta_path);
  RemoveStackTables();
  WriteLegacyMetadata("0.16.0");

  ASSERT_NO_FATAL_FAILURE(ReopenPackedProject());

  EXPECT_TRUE(StackRows().empty());
  EXPECT_EQ(Number({"SELECT COUNT(*) FROM LightroomImportIdentity", {}}), 0);
  const auto rows = project->GetAlbumBrowseService()->ReadAlbumFileRows(Files({1}));
  ASSERT_EQ(rows.size(), 1);
  EXPECT_EQ(rows.front().rating_, 1);
  EXPECT_EQ(rows.front().photo_flag_, PhotoFlag::kPicked);
}

TEST_F(PhotoStackPackageTest, InvalidLegacyCoverRollsBackStackAndIdentitySchemaMigration) {
  Create({0, 1}, 0);
  Execute(std::format("UPDATE PhotoStack SET cover_file_id = {}", files[5]));
  const auto before = StackRows();
  project->SaveProject(meta_path);
  UseLegacyStackSchema();
  WriteLegacyMetadata("0.16.1");
  project.reset();

  try {
    ProjectService rejected(db_path, meta_path, ProjectOpenMode::kLoadExisting);
    FAIL() << "Expected the saved cover check to reject the migration";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("Invalid persisted photo stack relation"),
              std::string::npos)
        << error.what();
  }

  // Read the rejected database directly so inspection cannot start another migration.
  struct DatabaseFile {
    duckdb_database handle{};
    ~DatabaseFile() { duckdb_close(&handle); }
  } saved;
  ASSERT_EQ(duckdb_open(conv::ToBytes(db_path.wstring()).c_str(), &saved.handle), DuckDBSuccess);
  ConnectionGuard connection(nullptr);
  ASSERT_EQ(duckdb_connect(saved.handle, &connection.conn_), DuckDBSuccess);
  const auto count = [&](const char* sql) {
    return duckorm::select_int64(connection.conn_, {sql, {}}).value();
  };
  EXPECT_EQ(StackRows(connection.conn_), before);
  EXPECT_EQ(count("SELECT COUNT(*) FROM duckdb_columns() WHERE table_name = 'PhotoStack' "
                  "AND column_name = 'collection_id'"),
            0);
  EXPECT_EQ(count("SELECT COUNT(*) FROM duckdb_constraints() WHERE table_name = 'PhotoStackMember' "
                  "AND constraint_type = 'PRIMARY KEY' AND constraint_column_names = ['file_id']"),
            1);
  EXPECT_EQ(count("SELECT COUNT(*) FROM duckdb_tables() WHERE table_name IN "
                  "('LegacyPhotoStackMember', 'LightroomImportIdentity')"),
            0);
}

TEST_F(PhotoStackPackageTest, ScopedStacksAndImportIdentitiesSurvivePackedProjectReopen) {
  const auto        library    = Create({0, 1, 2}, 0);
  const auto        collection = Album();
  const std::string scoped     = "00000000-0000-4000-8000-000000000101";
  ASSERT_TRUE(project->GetStorage()
                  ->GetPhotoStackStore()
                  .CreateStack(scoped, Files({0, 3}), files[3], collection)
                  .Changed());
  Execute(
      std::format("INSERT INTO LightroomImportIdentity VALUES "
                  "('catalog','collection','12','{}'), ('catalog','collection_stack','uuid','{}'), "
                  "('catalog','rating','photo-uuid',NULL), ('catalog','flag','photo-uuid',NULL)",
                  collection, scoped));
  const auto identities = TextRows(
      "SELECT to_json(i)::VARCHAR FROM LightroomImportIdentity i "
      "ORDER BY object_kind, source_id");
  project->SaveProject(meta_path);

  ASSERT_NO_FATAL_FAILURE(ReopenPackedProject());

  EXPECT_EQ(Stacks().ReadMemberIds(library), Files({0, 1, 2}));
  EXPECT_EQ(Stacks().ReadMemberIds(scoped), Files({3, 0}));
  EXPECT_EQ(Number({"SELECT collection_id FROM PhotoStack WHERE stack_id = ?", {scoped}}),
            collection);
  EXPECT_EQ(TextRows("SELECT to_json(i)::VARCHAR FROM LightroomImportIdentity i "
                     "ORDER BY object_kind, source_id"),
            identities);
}

TEST_F(PhotoStackPackageTest, Version011ProjectGainsEmptyStackTablesAndKeepsRootIds) {
  const auto roots = TextRows("SELECT root_id FROM PipelineRoot ORDER BY element_id");
  const auto image_id =
      project->GetAlbumBrowseService()->ReadAlbumFileRows(Files({0})).at(0).image_id_;
  project->GetImagePoolService()->Write_NoSync<void>(image_id, [](std::shared_ptr<Image> image) {
    image->SetColorLabel(ColorLabel::kGreen, true);
    image->SetPhotoFlag(PhotoFlag::kMarkedForDeletion);
  });
  ASSERT_TRUE(project->GetImagePoolService()->SyncWithStorage().failed_images_.empty());
  ReopenWithPreStackSchema("0.11.0");
  EXPECT_TRUE(StackRows().empty());
  EXPECT_EQ(TextRows("SELECT root_id FROM PipelineRoot ORDER BY element_id"), roots);
  const auto rows = project->GetAlbumBrowseService()->ReadAlbumFileRows(files);
  ASSERT_EQ(rows.size(), files.size());
  EXPECT_EQ(rows[0].color_labels_, ColorLabelBit(ColorLabel::kGreen));
  EXPECT_EQ(rows[0].photo_flag_, PhotoFlag::kMarkedForDeletion);
  project->SaveProject(meta_path);
  EXPECT_EQ(
      nlohmann::json::parse(std::ifstream(meta_path, std::ios::binary))
          .at("project_file_version")
          .get<std::string>(),
      project_pack::kProjectFileVersion);
  Reopen();
  EXPECT_TRUE(StackRows().empty());
  test::ExpectStorageInvariants(*project->GetStorage());
}

TEST_F(PhotoStackPackageTest, Version012ProjectGainsEmptyStackTablesAndKeepsMountedFiles) {
  constexpr mount_id_t mount_id = 1;
  const auto [root, root_sync] =
      project->GetSleeveService()->CreateMountRootFolder(L"Mounted", mount_id);
  ASSERT_TRUE(root_sync.success_) << root_sync.message_;
  MountTreeChanges changes;
  changes.mount_id = mount_id;
  changes.root_folder_id = root->element_id_;
  changes.placements.push_back({files[0], L"", L"stack0.jpg"});
  const auto sync = project->GetSleeveService()->ApplyMountTreeChanges(changes);
  ASSERT_TRUE(sync.success_) << sync.message_;
  const MountRootRecord mount{.id = mount_id, .root_folder_id = changes.root_folder_id,
                              .root_path = temp / "Mounted"};
  const SourceFileRecord source{.element_id = files[0], .byte_size = 42,
                                 .fingerprint_version = 1};
  project->GetStorage()->GetMountStore().InsertMountRoot(mount);
  project->GetStorage()->GetMountStore().UpsertSourceFiles(std::span(&source, 1));

  ReopenWithPreStackSchema("0.12.0");

  EXPECT_TRUE(StackRows().empty());
  EXPECT_EQ(project->GetStorage()->GetMountStore().ReadMountRoots(),
            std::vector<MountRootRecord>{mount});
  EXPECT_EQ(project->GetStorage()->GetMountStore().ReadSourceFile(files[0]), source);
  project->GetSleeveService()->Read<void>([&](FileSystem& fs) {
    EXPECT_EQ(fs.Get(files[0])->mount_id_, mount_id);
    EXPECT_EQ(fs.ListFileIds(root->element_id_), Files({0}));
  });
  test::ExpectStorageInvariants(*project->GetStorage());
}

TEST_F(PhotoStackPackageTest, Version013ProjectKeepsStackMembershipOnSave) {
  Create({2, 0, 1}, 0);
  const auto before = StackRows();
  project->SaveProject(meta_path);
  auto metadata = nlohmann::json::parse(std::ifstream(meta_path, std::ios::binary));
  metadata["project_file_version"] = "0.13.0";
  metadata["project_file_max_supported_version"] = "0.13.0";
  {
    std::ofstream out(meta_path, std::ios::binary | std::ios::trunc);
    out << metadata.dump(2);
  }
  Reopen();
  EXPECT_EQ(StackRows(), before);
  project->SaveProject(meta_path);
  EXPECT_EQ(
      nlohmann::json::parse(std::ifstream(meta_path, std::ios::binary))
          .at("project_file_version")
          .get<std::string>(),
      project_pack::kProjectFileVersion);
}

TEST_F(PhotoStackPackageTest, Version015ProjectKeepsDuplicateFileNamesAndGainsStackTables) {
  const auto [same_name, result] = project->GetSleeveService()->CreateFileInLibrary(L"stack0.jpg");
  ASSERT_TRUE(result.success_) << result.message_;
  const auto same_name_id = same_name->element_id_;
  ReopenWithPreStackSchema("0.15.0");
  EXPECT_TRUE(StackRows().empty());
  project->GetSleeveService()->Read<void>([&](FileSystem& fs) {
    EXPECT_EQ(fs.Get(files[0])->element_name_, L"stack0.jpg");
    EXPECT_EQ(fs.Get(same_name_id)->element_name_, L"stack0.jpg");
    const auto ids = fs.ListFileIds(kLibraryRootFolderId);
    EXPECT_NE(std::find(ids.begin(), ids.end(), files[0]), ids.end());
    EXPECT_NE(std::find(ids.begin(), ids.end(), same_name_id), ids.end());
  });
}

TEST_F(PhotoStackPackageTest, PackagedProjectReopensWithExactStackMembershipAndCover) {
  const auto first  = Create({2, 0, 1, 3}, 0);
  const auto second = Create({4, 5}, 5);
  ASSERT_TRUE(Stacks().RemoveMembers(Files({1})).Changed());
  ASSERT_TRUE(Stacks().MoveMember(files[3], PhotoStackMove::kEarlier).Changed());
  ASSERT_TRUE(Stacks().SetCover(first, files[3]).Changed());
  const auto before = StackRows();
  const auto roots  = TextRows("SELECT root_id FROM PipelineRoot ORDER BY element_id");
  project->SaveProject(meta_path);
  const auto snapshot = temp / "package-copy.db";
  const auto packed   = temp / "stacked.alcd";
  QString    error;
  ASSERT_TRUE(project_pack::CreateLiveDbSnapshot(project, snapshot, &error)) << error.toStdString();
  ASSERT_TRUE(project_pack::WritePackedProject(packed, meta_path, snapshot, &error))
      << error.toStdString();
  std::filesystem::path reopened_db;
  std::filesystem::path reopened_meta;
  ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(
      packed, temp / "unpacked", QStringLiteral("Stacks"), &reopened_db, &reopened_meta, &error))
      << error.toStdString();
  project =
      std::make_shared<ProjectService>(reopened_db, reopened_meta, ProjectOpenMode::kLoadExisting);
  EXPECT_EQ(StackRows(), before);
  EXPECT_EQ(Stacks().ReadMemberIds(first), Files({3, 0, 2}));
  EXPECT_EQ(Cover(first), files[3]);
  EXPECT_EQ(Stacks().ReadMemberIds(second), Files({5, 4}));
  EXPECT_EQ(Cover(second), files[5]);
  EXPECT_EQ(TextRows("SELECT root_id FROM PipelineRoot ORDER BY element_id"), roots);
  test::ExpectStorageInvariants(*project->GetStorage());
}

TEST_F(PhotoStackPackageTest, PackageDatabaseCopyPreservesStackRowsAndFailureKeepsSource) {
  const auto stack       = Create({2, 0, 1}, 0);
  const auto before      = StackRows();
  auto&      maintenance = project->GetStorage()->Maintenance();
  const auto copied      = temp / "copy.db";
  maintenance.WriteSnapshot(copied);
  {
    auto              storage = std::make_shared<Storage>(copied);
    PhotoStackService stacks(storage);
    EXPECT_EQ(stacks.ReadMemberIds(stack), Files({0, 2, 1}));
    EXPECT_FALSE(stacks.SetCover(stack, files[0]).Changed());
  }
  const auto failed_path = temp / "failed-copy.db";
  auto       failed_wal  = failed_path;
  failed_wal += ".wal";
  std::filesystem::create_directories(failed_wal);
  std::ofstream(failed_wal / "keep", std::ios::binary) << "prevent WAL creation";
  EXPECT_THROW(maintenance.WriteSnapshot(failed_path), std::runtime_error);
  EXPECT_EQ(StackRows(), before);
  EXPECT_EQ(Number(duckorm::expr::raw(
                "SELECT COUNT(*) FROM duckdb_databases() WHERE database_name = 'pack_snapshot'")),
            0);
  const auto recovered_path = temp / "recovered-copy.db";
  EXPECT_NO_THROW(maintenance.WriteSnapshot(recovered_path));
  EXPECT_TRUE(std::filesystem::is_regular_file(recovered_path));
  EXPECT_EQ(StackRows(), before);
}

TEST_F(PhotoStackPackageTest, PackageWriteFailureReportsErrorAndKeepsWorkingStackRows) {
  Create({0, 1, 2}, 0);
  const auto before = StackRows();
  project->SaveProject(meta_path);
  const auto snapshot    = temp / "write-source.db";
  const auto destination = temp / "blocked.alcd";
  std::filesystem::create_directory(destination);
  std::ofstream(destination / "keep", std::ios::binary) << "prevent replacing the destination";
  QString error;
  ASSERT_TRUE(project_pack::CreateLiveDbSnapshot(project, snapshot, &error)) << error.toStdString();
  EXPECT_FALSE(project_pack::WritePackedProject(destination, meta_path, snapshot, &error));
  EXPECT_FALSE(error.isEmpty());
  EXPECT_TRUE(std::filesystem::is_regular_file(destination / "keep"));
  EXPECT_EQ(StackRows(), before);
  Reopen();
  EXPECT_EQ(StackRows(), before);
}

TEST_F(PhotoStackPackageTest, InvalidSavedCoverStopsProjectOpenWithoutChangingStackRows) {
  const auto stack = Create({0, 1, 2}, 0);
  Execute(std::format("UPDATE PhotoStack SET cover_file_id = {}", files[5]));
  project->SaveProject(meta_path);
  const auto before = StackRows();
  EXPECT_THROW(ProjectService(db_path, meta_path, ProjectOpenMode::kLoadExisting),
               std::runtime_error);
  EXPECT_EQ(StackRows(), before);
  Execute(std::format("UPDATE PhotoStack SET cover_file_id = {}", files[0]));
  Reopen();
  EXPECT_EQ(Stacks().ReadMemberIds(stack), Files({0, 1, 2}));
}

TEST_F(PhotoStackPackageTest, OrphanMembershipStopsProjectOpenWithoutDiscardingTheRows) {
  const auto stack = Create({0, 1, 2}, 0);
  Execute("DELETE FROM PhotoStack");
  project->SaveProject(meta_path);
  const auto before = StackRows();
  EXPECT_THROW(ProjectService(db_path, meta_path, ProjectOpenMode::kLoadExisting),
               std::runtime_error);
  EXPECT_EQ(StackRows(), before);
  Execute(std::format("INSERT INTO PhotoStack (stack_id, cover_file_id) VALUES ('{}', {})", stack,
                      files[0]));
}

TEST_F(PhotoStackPackageTest, ImportAndMetadataWritesPreserveExistingStackMembership) {
  Create({0, 1, 2}, 0);
  const auto before = StackRows();
  const auto image =
      project->GetAlbumBrowseService()->ReadAlbumFileRows(Files({0})).at(0).image_id_;
  project->GetImagePoolService()->Write_NoSync<void>(image, [](std::shared_ptr<Image> value) {
    value->SetColorLabel(ColorLabel::kBlue, true);
    value->SetPhotoFlag(PhotoFlag::kMarkedForDeletion);
  });
  ASSERT_TRUE(project->GetImagePoolService()->SyncWithStorage().failed_images_.empty());
  const auto input = temp / "new-photo.jpg";
  test_support::WriteRgbRaster(input, ".jpg");
  {
    ImportServiceImpl importer(project->GetSleeveService(), project->GetImagePoolService(),
                               std::make_shared<PipelineMgmtService>(project->GetStorage()));
    auto              job = std::make_shared<ImportJob>();
    std::promise<ImportResult> finished;
    auto                       result = finished.get_future();
    job->on_finished_ = [&](const ImportResult& value) { finished.set_value(value); };
    importer.ImportToFolder({input.wstring()}, L"", {}, job);
    ASSERT_EQ(result.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    const auto imported = result.get();
    EXPECT_EQ(imported.imported_, 1);
    EXPECT_EQ(imported.failed_, 0);
    ASSERT_NE(job->import_log_, nullptr);
    importer.SyncImports(job->import_log_->Snapshot(), L"");
  }
  EXPECT_EQ(StackRows(), before);
  Reopen();
  EXPECT_EQ(StackRows(), before);
  test::ExpectStorageInvariants(*project->GetStorage());
}

TEST_F(PhotoStackPackageTest, EmptySavedStackStopsProjectOpenWithoutImplicitDissolution) {
  const auto stack = Create({0, 1}, 0);
  Execute("DELETE FROM PhotoStackMember");
  project->SaveProject(meta_path);
  const auto before = StackRows();
  EXPECT_THROW(ProjectService(db_path, meta_path, ProjectOpenMode::kLoadExisting),
               std::runtime_error);
  EXPECT_EQ(StackRows(), before);
  Execute(std::format("INSERT INTO PhotoStackMember VALUES ({}, '{}', 0), ({}, '{}', 1)", files[0],
                      stack, files[1], stack));
}

TEST_F(PhotoStackPackageTest, MalformedSavedStackIdStopsProjectOpenWithoutChangingMemberships) {
  const auto stack = Create({0, 1}, 0);
  Execute("UPDATE PhotoStack SET stack_id = 'invalid'");
  Execute("UPDATE PhotoStackMember SET stack_id = 'invalid'");
  project->SaveProject(meta_path);
  const auto before = StackRows();
  EXPECT_THROW(ProjectService(db_path, meta_path, ProjectOpenMode::kLoadExisting),
               std::runtime_error);
  EXPECT_EQ(StackRows(), before);
  Execute(std::format("UPDATE PhotoStack SET stack_id = '{}'", stack));
  Execute(std::format("UPDATE PhotoStackMember SET stack_id = '{}'", stack));
}

}  // namespace
}  // namespace alcedo

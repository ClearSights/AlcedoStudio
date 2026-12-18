//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_recovery_store.hpp"

#include <gtest/gtest.h>
#include <QProcess>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "app/project_package_writer.hpp"
#include "app/project_recovery_open.hpp"
#include "app/sleeve_service.hpp"
#include "support/test_temp_directory.hpp"

namespace altraw {
namespace {

class ProjectRecoveryStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto  project = std::make_shared<ProjectService>(root_ / "live.db", root_ / "live.json",
                                                     ProjectOpenMode::kCreateNew);
    auto& images  = project->GetStorage()->GetImageStore();
    images.AddImage(std::make_shared<Image>(1, root_ / "one.jpg", L"one.jpg", ImageType::JPEG));
    images.AddImage(std::make_shared<Image>(2, root_ / "two.jpg", L"two.jpg", ImageType::JPEG));
    const auto [ids, files] =
        project->GetSleeveService()->Write<std::array<sl_element_id_t, 2>>([](FileSystem& library) {
          const auto first  = library.CreateFileInLibrary(L"one.jpg");
          const auto second = library.CreateFileInLibrary(L"two.jpg");
          first->image_id_  = 1;
          second->image_id_ = 2;
          return std::array{first->element_id_, second->element_id_};
        });
    ASSERT_TRUE(files.success_);
    file_ids_ = ids;
    ProjectPackageWriter writer(project, project->GetMetaPath(), package_);
    ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  }

  void CrashWithChanges(const QString& mode) {
    QProcess process;
    process.start(QStringLiteral(ALCEDO_PROJECT_RECOVERY_PROCESS_PATH),
                  {QString::fromStdWString(root_.wstring()),
                   QString::fromStdWString(package_.wstring()), mode});
    ASSERT_TRUE(process.waitForStarted(15000)) << process.errorString().toStdString();
    ASSERT_TRUE(process.waitForFinished(30000)) << process.errorString().toStdString();
    ASSERT_EQ(process.exitCode(), 42) << process.readAllStandardError().toStdString();
  }

  auto Open(project_pack::ProjectWorkspaceLock& owner,
            const ProjectRecoveryOpenRequest&   request = {}) -> ProjectRecoveryOpenResult {
    std::filesystem::path workspace;
    QString               error;
    const auto&           destination =
        request.mode == ProjectRecoveryOpenMode::kRecoverAsCopy ? request.copy_path : package_;
    if (!ProjectRecoveryStore::CreateWorkspace(root_, destination, QStringLiteral("open"),
                                               &workspace, &owner, &error)) {
      throw std::runtime_error(error.toStdString());
    }
    return OpenProjectWithRecovery(root_, package_, workspace, QStringLiteral("open"), request);
  }

  void CheckRecovered(int second_rating) {
    project_pack::ProjectWorkspaceLock provisional;
    auto                               recovered = Open(provisional);
    ASSERT_TRUE(recovered.project) << recovered.recovery_error.toStdString();
    EXPECT_TRUE(recovered.recovered_owner.held());
    auto&      images = recovered.project->GetStorage()->GetImageStore();
    const auto first  = images.GetImageById(1);
    const auto second = images.GetImageById(2);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_EQ(first->exif_display_.rating_, 3);
    EXPECT_EQ(second->exif_display_.rating_, second_rating);
  }

  std::array<sl_element_id_t, 2> file_ids_{};
  test::TestTempDirectory     temp_;
  const std::filesystem::path root_    = temp_.Path();
  const std::filesystem::path package_ = root_ / "project.alcd";
};

TEST_F(ProjectRecoveryStoreTest, AbruptExitRecoversCommittedWalAndRollsBackUncommittedWrite) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("uncommitted")));
  const auto entries = ProjectRecoveryStore::Discover(root_, package_);
  ASSERT_EQ(entries.size(), 1u);
  auto wal_path = entries.front().db_path;
  wal_path += ".wal";
  ASSERT_GT(std::filesystem::file_size(wal_path), 0u);
  EXPECT_FALSE(std::filesystem::exists(root_ / "bases"));
  CheckRecovered(0);
}

TEST_F(ProjectRecoveryStoreTest, AbruptExitAfterCheckpointRecoversWithoutWal) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("checkpoint")));
  const auto entries = ProjectRecoveryStore::Discover(root_, package_);
  ASSERT_EQ(entries.size(), 1u);
  auto wal_path = entries.front().db_path;
  wal_path += ".wal";
  EXPECT_FALSE(std::filesystem::exists(wal_path));
  CheckRecovered(0);
}

TEST_F(ProjectRecoveryStoreTest, AbruptExitBeforeReplacementAcceptsPreviouslyPublishedPackage) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("prepare")));
  CheckRecovered(5);
}

TEST_F(ProjectRecoveryStoreTest, AbruptExitAfterReplacementAcceptsPreparedPackage) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("replace")));
  CheckRecovered(5);
}

TEST_F(ProjectRecoveryStoreTest, ProvisionalAndOwnedWorkspacesAreNotOffered) {
  project_pack::ProjectWorkspaceLock owner;
  auto                               opened = Open(owner);
  ASSERT_TRUE(opened.project);
  const auto directory = opened.project->GetDBPath().parent_path();
  EXPECT_FALSE(opened.project->GetRecoveryStore());
  EXPECT_TRUE(ProjectRecoveryStore::Discover(root_, package_).empty());
  RegisterProjectRecovery(*opened.project, package_);
  EXPECT_TRUE(ProjectRecoveryStore::Discover(root_, package_).empty());
  opened.project.reset();
  ProjectRecoveryStore::RetireWorkspace(directory, std::move(owner));
  EXPECT_FALSE(std::filesystem::exists(directory));
}

TEST_F(ProjectRecoveryStoreTest, DamagedWorkspaceKeepsSavedPackageAvailable) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("checkpoint")));
  const auto entries = ProjectRecoveryStore::Discover(root_, package_);
  ASSERT_EQ(entries.size(), 1u);
  ASSERT_TRUE(std::filesystem::remove(entries.front().db_path));
  project_pack::ProjectWorkspaceLock detect_owner;
  auto                               choice = Open(detect_owner);
  ASSERT_FALSE(choice.project);
  EXPECT_FALSE(choice.recovery_error.isEmpty());
  ASSERT_EQ(choice.choices.size(), 1u);
  project_pack::ProjectWorkspaceLock saved_owner;
  auto saved = Open(saved_owner, {ProjectRecoveryOpenMode::kOpenSaved});
  ASSERT_TRUE(saved.project);
  EXPECT_TRUE(std::filesystem::exists(entries.front().directory));
}

TEST_F(ProjectRecoveryStoreTest, RecoverAsCopyKeepsCrashedWalAndExternallyPublishedRating) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("uncommitted")));
  const auto entries = ProjectRecoveryStore::Discover(root_, package_);
  ASSERT_EQ(entries.size(), 1u);
  {
    project_pack::ProjectWorkspaceLock owner;
    auto external = Open(owner, {ProjectRecoveryOpenMode::kOpenSaved});
    ASSERT_TRUE(external.project);
    auto&      images = external.project->GetStorage()->GetImageStore();
    const auto image  = images.GetImageById(1);
    ASSERT_TRUE(image);
    image->exif_display_.rating_ = 2;
    images.UpdateImage(image);
    ProjectPackageWriter writer(external.project, external.project->GetMetaPath(), package_);
    ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  }
  project_pack::ProjectWorkspaceLock detect_owner;
  const auto                         choice = Open(detect_owner);
  ASSERT_FALSE(choice.project);
  ASSERT_EQ(choice.choices.size(), 1u);

  const auto                         copy = root_ / "recovered.alcd";
  project_pack::ProjectWorkspaceLock copy_owner;
  auto recovered = Open(copy_owner, {ProjectRecoveryOpenMode::kRecoverAsCopy,
                                     choice.choices.front().directory, copy});
  ASSERT_TRUE(recovered.project);
  ASSERT_TRUE(recovered.copied_from);
  EXPECT_TRUE(std::filesystem::exists(entries.front().directory));
  recovered.copied_from->Retire();
  EXPECT_FALSE(std::filesystem::exists(entries.front().directory));

  for (const auto& [package, expected] : {std::pair{package_, 2}, std::pair{copy, 3}}) {
    std::filesystem::path              workspace;
    project_pack::ProjectWorkspaceLock owner;
    QString                            error;
    ASSERT_TRUE(ProjectRecoveryStore::CreateWorkspace(root_, package, QStringLiteral("verify"),
                                                      &workspace, &owner, &error))
        << error.toStdString();
    auto reopened = OpenProjectWithRecovery(root_, package, workspace, QStringLiteral("verify"),
                                            {ProjectRecoveryOpenMode::kOpenSaved});
    ASSERT_TRUE(reopened.project);
    auto&      images = reopened.project->GetStorage()->GetImageStore();
    const auto image  = images.GetImageById(1);
    ASSERT_TRUE(image);
    EXPECT_EQ(image->exif_display_.rating_, expected);
    EXPECT_TRUE(images.GetImageById(2));
  }
}

TEST_F(ProjectRecoveryStoreTest, OccupiedCopyDestinationIsRejectedByPackageWriter) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("uncommitted")));
  const auto entries = ProjectRecoveryStore::Discover(root_, package_);
  ASSERT_EQ(entries.size(), 1u);
  const auto copy = root_ / "occupied.alcd";
  ASSERT_TRUE(std::filesystem::copy_file(package_, copy));
  project_pack::ProjectWorkspaceLock owner;
  EXPECT_THROW(
      (void)Open(owner, {ProjectRecoveryOpenMode::kRecoverAsCopy, entries.front().directory, copy}),
      project_pack::PackedProjectChanged);
  EXPECT_TRUE(std::filesystem::exists(entries.front().directory));
}

TEST_F(ProjectRecoveryStoreTest, RecoveredRatingMatchesStoredSearchValue) {
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("library-metadata")));
  const auto entries = ProjectRecoveryStore::Discover(root_, package_);
  ASSERT_EQ(entries.size(), 1u);
  auto wal = entries.front().db_path;
  wal += ".wal";
  ASSERT_GT(std::filesystem::file_size(wal), 0u);

  const auto check_metadata = [&](ProjectService& project) {
    auto&      storage = *project.GetStorage();
    const auto stored  = storage.GetImageStore().GetImageById(1);
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->exif_display_.rating_, 4);
    const auto rows = project.GetAlbumBrowseService()->ReadAlbumFileRows(std::array{file_ids_[0]});
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front().rating_, 4);
    EXPECT_EQ(stored->color_labels_, ColorLabelBit(ColorLabel::kBlue));
    EXPECT_TRUE(stored->delete_mark_);
    const auto caption = storage.GetAiStore().GetActiveUnderstanding(file_ids_[0]);
    const auto reason  = storage.GetAiStore().GetActiveRating(file_ids_[0]);
    ASSERT_TRUE(caption);
    ASSERT_TRUE(reason);
    EXPECT_EQ(caption->caption_, "Evening on the coast");
    EXPECT_EQ(reason->reasons_, "Sharp and well exposed");
  };
  {
    project_pack::ProjectWorkspaceLock saved_owner;
    const auto saved = Open(saved_owner, {ProjectRecoveryOpenMode::kOpenSaved});
    ASSERT_TRUE(saved.project);
    const auto image = saved.project->GetStorage()->GetImageStore().GetImageById(1);
    ASSERT_TRUE(image);
    EXPECT_EQ(image->exif_display_.rating_, 0);
  }
  project_pack::ProjectWorkspaceLock provisional;
  auto                               recovered = Open(provisional);
  ASSERT_TRUE(recovered.project) << recovered.recovery_error.toStdString();
  ASSERT_TRUE(recovered.recovered_owner.held());
  ASSERT_NO_FATAL_FAILURE(check_metadata(*recovered.project));
  ProjectPackageWriter writer(recovered.project, recovered.project->GetMetaPath(), package_);
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());

  project_pack::ProjectWorkspaceLock saved_owner;
  auto published = Open(saved_owner, {ProjectRecoveryOpenMode::kOpenSaved});
  ASSERT_TRUE(published.project);
  check_metadata(*published.project);
}

TEST_F(ProjectRecoveryStoreTest, RecoveryPreservesCommittedFolderLinksAndRemovals) {
  const auto source = root_ / "two.jpg";
  {
    std::ofstream file(source, std::ios::binary);
    file << "source image contents";
    ASSERT_TRUE(file);
  }
  ASSERT_NO_FATAL_FAILURE(CrashWithChanges(QStringLiteral("library-folders")));
  project_pack::ProjectWorkspaceLock provisional;
  auto                               reopened = Open(provisional);
  ASSERT_TRUE(reopened.project) << reopened.recovery_error.toStdString();
  ASSERT_TRUE(reopened.recovered_owner.held());
  auto&      sleeve = *reopened.project->GetSleeveService();
  const auto folder = sleeve.ResolveFolder(L"/collections/keepers");
  ASSERT_TRUE(folder);
  const auto members = sleeve.Read<std::vector<sl_element_id_t>>(
      [id = folder->element_id_](FileSystem& fs) { return fs.ListFileIds(id); });
  EXPECT_EQ(members, (std::vector<sl_element_id_t>{file_ids_[0]}));
  EXPECT_ANY_THROW((void)sleeve.ResolveFolder(L"/temporary"));
  auto& storage = *reopened.project->GetStorage();
  EXPECT_TRUE(storage.GetImageStore().GetImageById(1));
  EXPECT_FALSE(storage.GetImageStore().GetImageById(2));
  EXPECT_FALSE(storage.GetElementStore().FindElementById(file_ids_[1]));
  std::ifstream file(source, std::ios::binary);
  ASSERT_TRUE(file);
  EXPECT_EQ(std::string(std::istreambuf_iterator<char>(file), {}), "source image contents");
}

}  // namespace
}  // namespace altraw

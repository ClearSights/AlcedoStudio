//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_recovery_store.hpp"

#include <gtest/gtest.h>

#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "app/import_service.hpp"
#include "app/pipeline_history_applier.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_editor_recovery.hpp"
#include "app/project_library_mutations.hpp"
#include "app/project_package_writer.hpp"
#include "app/project_recovery_open.hpp"
#include "app/project_semantic_recovery.hpp"
#include "app/project_service.hpp"
#include "app/sleeve_service.hpp"
#include "edit/graph/grade_owned_mask_support.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "edit/mask/ai_mask_asset_references.hpp"
#include "sleeve/sleeve_filter/filter_factory.hpp"
#include "storage/query/filter_compiler.hpp"
#include "storage/store/storage_session.hpp"
#include "support/editor_mini_git_project_fixture.hpp"
#include "support/test_temp_directory.hpp"

namespace alcedo {
namespace {

class ProjectRecoveryStoreTest : public ::testing::Test {
 protected:
  test::TestTempDirectory     temp_;
  const std::filesystem::path root_ = temp_.Path();
};

auto ReadAll(const std::filesystem::path& path) -> std::string {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

auto RecoveryFixture(const std::filesystem::path& root) -> std::shared_ptr<ProjectService> {
  auto  project = std::make_shared<ProjectService>(root / "live.db", root / "live.json",
                                                   ProjectOpenMode::kCreateNew);
  auto& images  = project->GetStorage()->GetImageStore();
  images.AddImage(std::make_shared<Image>(1, root / "one.jpg", L"one.jpg", ImageType::JPEG));
  images.AddImage(std::make_shared<Image>(2, root / "two.jpg", L"two.jpg", ImageType::JPEG));
  // ProjectService removes image rows without a Library file when it opens the package.
  const auto files = project->GetSleeveService()->Write<void>([](FileSystem& library) {
    library.CreateFileInLibrary(L"one.jpg")->image_id_ = 1;
    library.CreateFileInLibrary(L"two.jpg")->image_id_ = 2;
  });
  if (!files.success_) {
    throw std::runtime_error("Cannot persist the Library files for the recovery fixture");
  }
  return project;
}

TEST_F(ProjectRecoveryStoreTest, ImportInProgressDefersPackageCapture) {
  using namespace std::chrono_literals;
  QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/ic-XXXXXX"));
  ASSERT_TRUE(directory.isValid());
  const auto fixture  = std::filesystem::path(directory.path().toStdWString());
  const auto recovery = fixture / "recovery";
  const auto package  = fixture / "project.alcd";
  const auto editing  = fixture / "editing";
  const auto saved    = fixture / "saved";
  const auto photo    = fixture / "photo.png";
  ASSERT_TRUE(std::filesystem::create_directory(editing));
  ASSERT_TRUE(std::filesystem::create_directory(saved));
  QImage pixels(16, 12, QImage::Format_RGB32);
  pixels.fill(Qt::yellow);
  ASSERT_TRUE(pixels.save(QString::fromStdWString(photo.wstring())));

  const auto base   = RecoveryFixture(fixture);
  const auto folder = base->GetSleeveService()->CreateFolder(L"/", L"Imported");
  ASSERT_TRUE(folder.second.success_);
  const auto folder_id = folder.first->element_id_;
  {
    ProjectPackageWriter writer(base, base->GetMetaPath(), package, std::make_shared<std::mutex>());
    ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  }
  const auto before = ReadAll(package);
  const auto opened =
      OpenProjectWithRecovery(recovery, package, editing, QStringLiteral("editing"));
  ASSERT_TRUE(opened.project) << opened.recovery_error.toStdString();
  auto& project   = *opened.project;
  auto  pipelines = std::make_shared<PipelineMgmtService>(project.GetStorage(),
                                                          AcceleratorBackendPreference::Vulkan);
  ImportServiceImpl importer(project.GetSleeveService(), project.GetImagePoolService(), pipelines,
                             std::make_shared<ProductDefaultRawImportLookSource>(),
                             project.GetRecoveryStore());
  auto              job = std::make_shared<ImportJob>();
  std::promise<ImportResult> finished;
  auto                       produced = finished.get_future();
  job->on_finished_ = [&finished](const ImportResult& result) { finished.set_value(result); };
  importer.ImportToFolder({photo}, L"/Imported", {}, job);
  ASSERT_EQ(produced.wait_for(15s), std::future_status::ready);
  ASSERT_EQ(produced.get().imported_, 1u);
  const auto log = job->import_log_->Snapshot();
  ASSERT_EQ(log.created_.size(), 1u);
  const auto& entry = log.created_.front();
  ASSERT_TRUE(project.GetStorage()->OpenSession().CommitGraph().LoadGraph(entry.element_id_));
  ASSERT_FALSE(project.GetStorage()->GetImageStore().GetImageById(entry.image_id_));

  std::promise<void>              prepared;
  auto                            started = prepared.get_future();
  std::promise<ProjectSaveResult> completion;
  auto                            result = completion.get_future();
  ProjectPackageWriter            writer(opened.project, project.GetMetaPath(), package,
                                         std::make_shared<std::mutex>());
  ASSERT_TRUE(log.finish_storage);
  const auto release_on_failure = qScopeGuard([&] { log.finish_storage(false); });
  writer.RequestSave(
      ProjectPackageWriter::Publication::kReplace, [&] { prepared.set_value(); },
      [&](ProjectSaveResult value) { completion.set_value(std::move(value)); });
  EXPECT_EQ(started.wait_for(250ms), std::future_status::timeout);
  EXPECT_EQ(ReadAll(package), before);
  importer.SyncImports(log, L"/Imported");
  ASSERT_EQ(result.wait_for(15s), std::future_status::ready);
  const auto published = result.get();
  ASSERT_TRUE(published.succeeded()) << published.error.toStdString();
  ASSERT_EQ(started.wait_for(0ms), std::future_status::ready);

  const auto packaged = OpenProjectWithRecovery(recovery, package, saved, QStringLiteral("saved"),
                                                {ProjectRecoveryOpenMode::kOpenSaved});
  ASSERT_TRUE(packaged.project);
  const auto stored = packaged.project->GetStorage();
  EXPECT_TRUE(stored->GetImageStore().GetImageById(entry.image_id_));
  EXPECT_TRUE(stored->OpenSession().CommitGraph().LoadGraph(entry.element_id_));
  EXPECT_EQ(packaged.project->GetSleeveService()->Read<std::vector<sl_element_id_t>>(
                [folder_id](FileSystem& fs) { return fs.ListFileIds(folder_id); }),
            std::vector<sl_element_id_t>{entry.element_id_});
}

TEST_F(ProjectRecoveryStoreTest, RecoveredMountKeepsAssignedPhotoIds) {
  QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/rc-XXXXXX"));
  ASSERT_TRUE(directory.isValid());
  const auto           fixture = std::filesystem::path(directory.path().toStdWString());
  const auto           root    = fixture / "recovery";
  const auto           package = fixture / "project.alcd";
  auto                 live    = RecoveryFixture(fixture);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto editing  = fixture / "editing";
  const auto reopened = fixture / "reopened";
  const auto source   = fixture / "source";
  const auto photo    = source / "nested" / "photo.png";
  std::filesystem::create_directories(editing);
  std::filesystem::create_directory(reopened);
  std::filesystem::create_directories(photo.parent_path());
  QImage pixels(16, 12, QImage::Format_RGB32);
  pixels.fill(Qt::yellow);
  ASSERT_TRUE(pixels.save(QString::fromStdWString(photo.wstring())));

  const auto broken = photo.parent_path() / "broken.png";
  {
    std::ofstream(broken, std::ios::binary) << "Invalid PNG";
  }

  mount_id_t                      mount     = 0;
  sl_element_id_t                 folder_id = 0;
  sl_element_id_t                 file_id   = 0;
  image_id_t                      image_id  = 0;
  root_id_t                       stored_root;
  std::optional<SourceFileRecord> stored_source;
  std::optional<std::time_t>      stored_scan_time;
  std::string                     stored_metadata;
  {
    const auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
    ASSERT_TRUE(opened.project);
    auto& project  = *opened.project;
    auto  pipeline = std::make_shared<PipelineMgmtService>(project.GetStorage(),
                                                           AcceleratorBackendPreference::Vulkan);
    ImportServiceImpl importer(project.GetSleeveService(), project.GetImagePoolService(), pipeline,
                               std::make_shared<ProductDefaultRawImportLookSource>(),
                               project.GetRecoveryStore());
    auto              mounts = project.GetMountService();
    mount                    = mounts->CreateMount(source);
    // A process can end after the importer completes and before the scan resumes. Verify the
    // source lookup at that boundary, while the scan has yet to write its completion time.
    class VerifyImportedSource final : public MountFileImporter {
     public:
      VerifyImportedSource(MountFileImporter& importer, Storage& storage)
          : importer_(importer), storage_(storage) {}

      auto ImportMountedFiles(std::span<const MountFileImportRequest> requests)
          -> std::vector<MountFileImportOutcome> override {
        auto outcomes = importer_.ImportMountedFiles(requests);
        for (const auto& outcome : outcomes) {
          if (outcome.element_id) {
            EXPECT_TRUE(storage_.GetMountStore().ReadSourceFile(*outcome.element_id));
          }
        }
        return outcomes;
      }

     private:
      MountFileImporter& importer_;
      Storage&           storage_;
    } verify_source(importer, *project.GetStorage());
    const auto scan = mounts->ScanMount({.mount_id = mount, .importer = &verify_source});
    ASSERT_EQ(scan.status, MountScanStatus::kComplete) << scan.error;
    ASSERT_EQ(scan.imported_count, 1u);
    EXPECT_EQ(scan.import_failed_count, 1u);
    const auto summaries = mounts->ListMounts();
    ASSERT_EQ(summaries.size(), 1u);
    ASSERT_EQ(summaries.front().present_element_ids.size(), 1u);
    file_id          = summaries.front().present_element_ids.front();
    stored_scan_time = summaries.front().record.last_scan_at;
    ASSERT_TRUE(stored_scan_time);
    stored_source = project.GetStorage()->GetMountStore().ReadSourceFile(file_id);
    ASSERT_TRUE(stored_source);
    const auto folders = project.GetSleeveService()->ReadMountFolders(
        summaries.front().record.root_folder_id, mount);
    ASSERT_EQ(folders.size(), 1u);
    folder_id          = folders.front().folder_id;
    auto       storage = project.GetStorage();
    const auto file =
        std::dynamic_pointer_cast<SleeveFile>(storage->GetElementStore().GetElementById(file_id));
    ASSERT_TRUE(file);
    image_id         = file->image_id_;
    const auto image = storage->GetImageStore().GetImageById(image_id);
    ASSERT_TRUE(image);
    const auto metadata = ImageMapper::ToParams(image);
    ASSERT_TRUE(metadata.metadata);
    stored_metadata  = *metadata.metadata;
    const auto label = storage->OpenSession().CommitGraph().GetMaterializedHistoryLabel(file_id);
    ASSERT_TRUE(label);
    stored_root = label->root_id;
  }

  std::filesystem::rename(source, fixture / "offline");
  const auto restored =
      OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
  ASSERT_TRUE(restored.project);
  const auto summaries = restored.project->GetMountService()->ListMounts();
  ASSERT_EQ(summaries.size(), 1u);
  EXPECT_EQ(summaries.front().record.id, mount);
  EXPECT_EQ(summaries.front().record.last_scan_at, stored_scan_time);
  EXPECT_EQ(restored.project->GetStorage()->GetMountStore().ReadSourceFile(file_id), stored_source);
  EXPECT_EQ(summaries.front().present_element_ids, std::vector<sl_element_id_t>{file_id});
  auto       sleeve  = restored.project->GetSleeveService();
  const auto folders = sleeve->ReadMountFolders(summaries.front().record.root_folder_id, mount);
  ASSERT_EQ(folders.size(), 1u);
  EXPECT_EQ(folders.front().folder_id, folder_id);
  EXPECT_EQ(sleeve->Read<std::vector<sl_element_id_t>>(
                [folder_id](FileSystem& fs) { return fs.ListFileIds(folder_id); }),
            std::vector<sl_element_id_t>{file_id});
  auto       storage = restored.project->GetStorage();
  const auto image   = storage->GetImageStore().GetImageById(image_id);
  ASSERT_TRUE(image);
  EXPECT_EQ(image->image_path_, photo);
  const auto metadata = ImageMapper::ToParams(image);
  ASSERT_TRUE(metadata.metadata);
  EXPECT_EQ(*metadata.metadata, stored_metadata);
  const auto label = storage->OpenSession().CommitGraph().GetMaterializedHistoryLabel(file_id);
  ASSERT_TRUE(label);
  EXPECT_EQ(label->root_id, stored_root);
}

TEST_F(ProjectRecoveryStoreTest, RecoveredSemanticResultsMatchCommittedRows) {
  QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/rc-XXXXXX"));
  ASSERT_TRUE(directory.isValid());
  const auto           fixture = std::filesystem::path(directory.path().toStdWString());
  const auto           root    = fixture / "recovery";
  const auto           package = fixture / "project.alcd";
  auto                 live    = RecoveryFixture(fixture);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto editing  = fixture / "editing";
  const auto reopened = fixture / "reopened";
  std::filesystem::create_directories(editing);
  std::filesystem::create_directory(reopened);

  const std::string  key     = "recovery-local-test";
  const std::string  prompts = "test-prompts";
  std::vector<float> landscape(kSemanticEmbeddingDim);
  std::vector<float> portrait(kSemanticEmbeddingDim);
  landscape[0] = 1.0F;
  portrait[1]  = 1.0F;
  std::string                           error;
  std::vector<SemanticImageLabelRecord> assigned;
  {
    const auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
    ASSERT_TRUE(opened.project);
    auto  storage  = opened.project->GetStorage();
    auto* recorder = opened.project->GetRecoveryStore().get();
    ASSERT_TRUE(CommitSemanticModel(recorder, storage->GetSemanticModelRegistry(),
                                    {.model_key_          = key,
                                     .model_id_           = "test",
                                     .revision_           = "1",
                                     .prompt_config_hash_ = prompts,
                                     .active_             = false},
                                    &error))
        << error;
    ASSERT_TRUE(ActivateSemanticModel(recorder, storage->GetSemanticModelRegistry(), key, &error))
        << error;
    const std::array<SemanticLabelPrototypeRecord, 2> prototypes{
        SemanticLabelPrototypeRecord{key, "landscape", prompts, landscape},
        SemanticLabelPrototypeRecord{key, "portrait", prompts, portrait}};
    ASSERT_TRUE(
        CommitSemanticPrototypes(recorder, storage->GetSemanticLabelStore(), prototypes, &error))
        << error;
    const std::array<SemanticImageEmbeddingRecord, 1> embeddings{
        SemanticImageEmbeddingRecord{1, 1, key, landscape}};
    ASSERT_TRUE(CommitSemanticEmbeddings(recorder, storage->GetSemanticEmbeddingStore(), embeddings,
                                         {.prompt_config_hash_ = prompts}, &assigned, &error))
        << error;
    const auto journal          = recorder->journal_path();
    const auto before_rejection = std::filesystem::file_size(journal);
    const std::array<SemanticImageEmbeddingRecord, 1> invalid{
        SemanticImageEmbeddingRecord{2, 2, key, {0.25f}}};
    EXPECT_FALSE(CommitSemanticEmbeddings(recorder, storage->GetSemanticEmbeddingStore(), invalid,
                                          {.prompt_config_hash_ = prompts}, nullptr, &error));
    EXPECT_EQ(std::filesystem::file_size(journal), before_rejection);
    ASSERT_EQ(assigned.size(), 1u);
    ASSERT_EQ(assigned.front().label_, "landscape");
  }

  const auto restored =
      OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
  ASSERT_TRUE(restored.project);
  const auto storage = restored.project->GetStorage();
  EXPECT_EQ(storage->GetSemanticLabelStore().CountLabelPrototypes(key, prompts), 2u);
  EXPECT_EQ(storage->GetSemanticEmbeddingStore().CountImageEmbeddingsForFile(1, key), 1u);
  EXPECT_EQ(storage->GetSemanticEmbeddingStore().CountImageEmbeddingsForFile(2, key), 0u);
  const auto label = storage->GetSemanticLabelStore().GetImageLabelForFile(1, key, &error);
  ASSERT_TRUE(label) << error;
  EXPECT_EQ(label->label_, assigned.front().label_);
  EXPECT_EQ(label->second_label_, assigned.front().second_label_);
  EXPECT_DOUBLE_EQ(label->score_, assigned.front().score_);
  EXPECT_EQ(label->top_scores_json_, assigned.front().top_scores_json_);
  const auto active_key = storage->GetSemanticModelRegistry().ActiveModelKey();
  ASSERT_EQ(active_key, key);
  const auto where = CompileFilterPredicate(
      sleeve_filter::BuildSemanticLabelBucketFilter(active_key, "landscape"));
  ASSERT_TRUE(where);
  const auto matches = storage->GetElementStore().ListFilesInFolderPage(0, 0, 0, where);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches.front().file_id_, 1u);
}

void TerminateRecoveryProcess(const std::filesystem::path& root,
                              const std::filesystem::path& package, const QString& mode) {
  QProcess process;
  process.start(
      QStringLiteral(ALCEDO_PROJECT_RECOVERY_PROCESS_PATH),
      {QString::fromStdWString(root.wstring()), QString::fromStdWString(package.wstring()), mode});
  ASSERT_TRUE(process.waitForStarted(15000)) << process.errorString().toStdString();
  // A newline confirms the real filesystem operation finished. Kill bypasses stack unwinding.
  QByteArray    ready;
  QElapsedTimer elapsed;
  elapsed.start();
  while (!ready.contains("ready\n") && !ready.contains("ready\r\n") && elapsed.elapsed() < 15000 &&
         process.waitForReadyRead(15000 - elapsed.elapsed())) {
    ready += process.readAllStandardOutput();
  }
  const bool reached     = ready.contains("ready\n") || ready.contains("ready\r\n");
  const auto child_error = process.readAllStandardError().toStdString();
  if (process.state() != QProcess::NotRunning) {
    process.kill();
    if (process.state() != QProcess::NotRunning) {
      ASSERT_TRUE(process.waitForFinished(15000)) << process.errorString().toStdString();
    }
  }
  ASSERT_TRUE(reached) << child_error;
}

TEST_F(ProjectRecoveryStoreTest, InterruptedAppendLeavesEarlierEditsRecoverable) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto           root    = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto           package = root_ / "project.alcd";
  const auto           live    = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());

  ASSERT_NO_FATAL_FAILURE(TerminateRecoveryProcess(root, package, QStringLiteral("append")));

  const auto workspace = root_ / "reopened";
  std::filesystem::create_directory(workspace);
  const auto opened = OpenProjectWithRecovery(root, package, workspace, QStringLiteral("reopened"));
  ASSERT_TRUE(opened.project);
  auto& images = opened.project->GetStorage()->GetImageStore();
  EXPECT_EQ(images.GetImageById(1)->exif_display_.rating_, 3);
  EXPECT_EQ(images.GetImageById(2)->exif_display_.rating_, 0);
  const auto&                              recovery = opened.project->GetRecoveryStore();
  std::vector<ProjectRatingRecoveryRecord> records;
  recovery->Replay(0, [&](ProjectRatingRecoveryRecord record) { records.push_back(record); });
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().image_id, 1u);
}

TEST_F(ProjectRecoveryStoreTest, JournalFlushFailureStopsCaptureUntilRetry) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root     = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package  = root_ / "project.alcd";
  const auto live     = RecoveryFixture(root_);
  auto       recovery = ProjectRecoveryStore::Create(root, package, live->GetProjectUUID());
  live->SetRecoveryStore(recovery);
  EXPECT_TRUE(recovery->SelectInput(std::nullopt).package.empty());
  EXPECT_FALSE(recovery->SelectInput(std::nullopt).conflicts);
  const auto journal = recovery->journal_path();
  const auto backup  = journal.parent_path() / "saved.journal";
  std::filesystem::rename(journal, backup);
  std::filesystem::create_directory(journal);

  EXPECT_THROW(recovery->CommitRating({1, 4}, [&] { live->ReplayRecoveryRating({1, 4}); }),
               std::runtime_error);
  EXPECT_EQ(live->GetStorage()->GetImageStore().GetImageById(1)->exif_display_.rating_, 4);
  bool later_ran = false;
  EXPECT_THROW(recovery->CommitRating({2, 5}, [&] { later_ran = true; }), std::runtime_error);
  EXPECT_FALSE(later_ran);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  const auto           failed = writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace);
  EXPECT_EQ(failed.step, ProjectSaveStep::kCapture);
  EXPECT_FALSE(std::filesystem::exists(package));

  ASSERT_TRUE(std::filesystem::remove(journal));
  std::filesystem::rename(backup, journal);
  recovery->RetryAppend();
  std::vector<ProjectRatingRecoveryRecord> records;
  recovery->Replay(0, [&](ProjectRatingRecoveryRecord record) { records.push_back(record); });
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().rating, 4);
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  EXPECT_TRUE(std::filesystem::is_regular_file(package));
}

TEST_F(ProjectRecoveryStoreTest, CrashAfterReplacementReplaysOnlyUnpublishedRecords) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto           root    = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto           package = root_ / "project.alcd";
  const auto           live    = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());

  ASSERT_NO_FATAL_FAILURE(TerminateRecoveryProcess(root, package, QStringLiteral("replace")));

  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  ASSERT_TRUE(entries.front().prepared);
  ASSERT_TRUE(entries.front().published);
  EXPECT_NE(entries.front().prepared->checksum, entries.front().published->checksum);
  auto     source   = ProjectRecoveryStore::Open(root, entries.front());
  uint64_t verified = 0;
  ASSERT_TRUE(project_pack::VerifyPackedProject(package, &verified, nullptr));
  const auto input = source->SelectInput(verified);
  EXPECT_FALSE(input.conflicts);
  ASSERT_EQ(input.offset, entries.front().prepared->offset);
  std::vector<ProjectRatingRecoveryRecord> suffix;
  source->Replay(input.offset,
                 [&](ProjectRatingRecoveryRecord record) { suffix.push_back(record); });
  ASSERT_EQ(suffix.size(), 1u);
  EXPECT_EQ(suffix.front().image_id, 2u);
  EXPECT_EQ(suffix.front().rating, 5);
  source.reset();

  QProcess reopen;
  reopen.start(QStringLiteral(ALCEDO_PROJECT_RECOVERY_PROCESS_PATH),
               {QString::fromStdWString(root.wstring()), QString::fromStdWString(package.wstring()),
                QStringLiteral("reopen")});
  ASSERT_TRUE(reopen.waitForFinished(15000)) << reopen.errorString().toStdString();
  EXPECT_EQ(reopen.exitStatus(), QProcess::NormalExit);
  EXPECT_EQ(reopen.exitCode(), 0) << reopen.readAllStandardError().toStdString();
}

TEST_F(ProjectRecoveryStoreTest, PreparedPackageBeforeReplaceKeepsPublishedOffset) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto           root    = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto           package = root_ / "project.alcd";
  const auto           live    = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto before = ReadAll(package);

  ASSERT_NO_FATAL_FAILURE(TerminateRecoveryProcess(root, package, QStringLiteral("prepare")));
  EXPECT_EQ(ReadAll(package), before);
  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  ASSERT_TRUE(entries.front().prepared);
  ASSERT_TRUE(entries.front().published);
  auto       source = ProjectRecoveryStore::Open(root, entries.front());
  const auto input  = source->SelectInput(entries.front().published->checksum);
  EXPECT_EQ(input.offset, 0u);
  std::vector<ProjectRatingRecoveryRecord> records;
  source->Replay(input.offset,
                 [&](ProjectRatingRecoveryRecord record) { records.push_back(record); });
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].rating, 3);
  EXPECT_EQ(records[1].rating, 5);
  source.reset();

  const auto workspace = root_ / "reopened";
  std::filesystem::create_directory(workspace);
  const auto opened = OpenProjectWithRecovery(root, package, workspace, QStringLiteral("reopened"));
  ASSERT_TRUE(opened.project);
  auto& images = opened.project->GetStorage()->GetImageStore();
  EXPECT_EQ(images.GetImageById(1)->exif_display_.rating_, 3);
  EXPECT_EQ(images.GetImageById(2)->exif_display_.rating_, 5);
}

TEST_F(ProjectRecoveryStoreTest, DamagedJournalOffersSavedPackageAndPreservesLocalFiles) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto           root    = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto           package = root_ / "project.alcd";
  const auto           live    = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto            saved_bytes = ReadAll(package);
  std::filesystem::path journal;
  {
    const auto session = root_ / "session";
    std::filesystem::create_directory(session);
    const auto opened = OpenProjectWithRecovery(root, package, session, QStringLiteral("session"));
    ASSERT_TRUE(opened.project);
    const auto& recovery = opened.project->GetRecoveryStore();
    recovery->CommitRating({1, 2}, [&] { opened.project->ReplayRecoveryRating({1, 2}); });
    recovery->CommitRating({2, 3}, [&] { opened.project->ReplayRecoveryRating({2, 3}); });
    journal = recovery->journal_path();
  }
  {
    std::fstream file(journal, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(file);
    file.seekp(-1, std::ios::end);
    file.put('\x04');
    ASSERT_TRUE(file);
  }
  const auto before  = ReadAll(journal);
  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_THROW((void)ProjectRecoveryStore::Open(root, entries.front()), std::runtime_error);

  const auto automatic = root_ / "automatic";
  std::filesystem::create_directory(automatic);
  const auto choice =
      OpenProjectWithRecovery(root, package, automatic, QStringLiteral("automatic"));
  EXPECT_FALSE(choice.project);
  EXPECT_FALSE(choice.recovery_error.isEmpty());
  ASSERT_EQ(choice.choices.size(), 1u);

  const auto saved = root_ / "saved";
  std::filesystem::create_directory(saved);
  const auto opened = OpenProjectWithRecovery(root, package, saved, QStringLiteral("saved"),
                                              {ProjectRecoveryOpenMode::kOpenSaved});
  ASSERT_TRUE(opened.project);
  const auto image = opened.project->GetStorage()->GetImageStore().GetImageById(1);
  ASSERT_TRUE(image);
  EXPECT_EQ(image->exif_display_.rating_, 0);
  EXPECT_EQ(ReadAll(package), saved_bytes);
  EXPECT_EQ(ReadAll(journal), before);
  EXPECT_TRUE(std::filesystem::exists(entries.front().directory / "session.json"));
}

TEST_F(ProjectRecoveryStoreTest, ActiveOwnerIsNotOfferedForRecovery) {
  const auto root     = root_ / "recovery";
  const auto package  = root_ / "project.alcd";
  const auto live     = RecoveryFixture(root_);
  auto       recovery = ProjectRecoveryStore::Create(root, package, live->GetProjectUUID());
  recovery->CommitRating({1, 3}, [&] { live->ReplayRecoveryRating({1, 3}); });

  EXPECT_TRUE(ProjectRecoveryStore::Discover(root, package).empty());
  recovery.reset();

  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  recovery = ProjectRecoveryStore::Open(root, entries.front());
  EXPECT_THROW((void)ProjectRecoveryStore::Open(root, entries.front()), std::runtime_error);
}

TEST_F(ProjectRecoveryStoreTest, AbandonedEmptyEntriesKeepTheBaseOnlyWhileItIsReferenced) {
  QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/er-XXXXXX"));
  ASSERT_TRUE(directory.isValid());
  const auto           fixture = std::filesystem::path(directory.path().toStdWString());
  const auto           root    = fixture / "recovery";
  const auto           package = fixture / "project.alcd";
  const auto           live    = RecoveryFixture(fixture);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  const auto           saved = writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace);
  ASSERT_TRUE(saved.succeeded());
  ASSERT_TRUE(saved.published_checksum);
  const auto base =
      root / "bases" / (project_pack::FormatChecksum(*saved.published_checksum) + ".alcd");
  const auto open = [&](const QString& name) {
    const auto dir = fixture / name.toStdWString();
    std::filesystem::create_directory(dir);
    return OpenProjectWithRecovery(root, package, dir, name).project;
  };
  auto active = open(QStringLiteral("active"));
  ASSERT_TRUE(active);
  {
    auto abandoned = open(QStringLiteral("abandoned"));
    ASSERT_TRUE(abandoned);
    const auto editor_directory = abandoned->GetRecoveryStore()->editor_journal_directory();
    ASSERT_TRUE(std::filesystem::create_directory(editor_directory));
    std::ofstream rewrite(editor_directory / "image-1.mini-git.wal.partial", std::ios::binary);
    ASSERT_TRUE(rewrite << "incomplete journal replacement");
  }
  EXPECT_TRUE(ProjectRecoveryStore::Discover(root, package).empty());
  EXPECT_EQ(ReadAll(base), ReadAll(package));
  active.reset();
  EXPECT_TRUE(ProjectRecoveryStore::Discover(root, package).empty());
  EXPECT_FALSE(std::filesystem::exists(base));
}

TEST_F(ProjectRecoveryStoreTest, RecoveredRatingMatchesStoredSearchValue) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto published_bytes = ReadAll(package);
  ASSERT_NO_FATAL_FAILURE(TerminateRecoveryProcess(root, package, QStringLiteral("library")));
  EXPECT_EQ(ReadAll(package), published_bytes);

  const auto workspace = root_ / "reopened";
  std::filesystem::create_directory(workspace);
  const auto opened = OpenProjectWithRecovery(root, package, workspace, QStringLiteral("reopened"));
  ASSERT_TRUE(opened.project);
  auto& storage = *opened.project->GetStorage();
  const auto image = storage.GetImageStore().GetImageById(1);
  ASSERT_TRUE(image);
  EXPECT_EQ(image->exif_display_.rating_, 4);
  const auto rows = opened.project->GetAlbumBrowseService()->ReadAlbumFileRows(
      std::array<sl_element_id_t, 1>{1});
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows.front().rating_, 4);
  EXPECT_EQ(image->color_labels_, ColorLabelBit(ColorLabel::kBlue));
  EXPECT_EQ(image->photo_flag_, PhotoFlag::kMarkedForDeletion);
  const auto caption = storage.GetAiStore().GetActiveUnderstanding(1);
  const auto reason = storage.GetAiStore().GetActiveRating(1);
  ASSERT_TRUE(caption);
  ASSERT_TRUE(reason);
  EXPECT_EQ(caption->caption_, "Evening on the coast");
  EXPECT_EQ(reason->reasons_, "Sharp and well exposed");
}

TEST_F(ProjectRecoveryStoreTest, ReplayPreservesFolderLinksAndRemovals) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto editing = root_ / "editing";
  const auto reopened = root_ / "reopened";
  std::filesystem::create_directory(editing);
  std::filesystem::create_directory(reopened);
  sl_element_id_t album = 0;
  {
    const auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
    ASSERT_TRUE(opened.project);
    auto& project = *opened.project;
    // A previous allocation can leave a gap. Recovery must use the recorded id.
    ASSERT_TRUE(project.GetSleeveService()->CreateFolder(L"/", L"unrecorded").second.success_);
    const auto created = CommitLibraryFolder(project, LibraryFolderChange::kCreate, L"/", L"album");
    ASSERT_EQ(created.status_, AlbumFolderEditStatus::Done);
    album = created.folder_.folder_id_;
    ASSERT_EQ(CommitLibraryLinks(project, album, {1, 2}).deleted_files_.size(), 2);
    ASSERT_EQ(CommitLibraryRemoval(project, album, {2}).deleted_files_.size(), 1);
    ASSERT_EQ(CommitLibraryFolder(project, LibraryFolderChange::kRename, L"/album", L"keepers")
                  .status_,
              AlbumFolderEditStatus::Done);
    ASSERT_EQ(CommitLibraryFolder(project, LibraryFolderChange::kCreate, L"/", L"collections")
                  .status_,
              AlbumFolderEditStatus::Done);
    ASSERT_EQ(CommitLibraryFolder(project, LibraryFolderChange::kMove, L"/keepers", L"/collections")
                  .status_,
              AlbumFolderEditStatus::Done);
    ASSERT_EQ(CommitLibraryFolder(project, LibraryFolderChange::kCreate, L"/", L"temporary")
                  .status_,
              AlbumFolderEditStatus::Done);
    ASSERT_EQ(CommitLibraryFolder(project, LibraryFolderChange::kDelete, L"/temporary").status_,
              AlbumFolderEditStatus::Done);
  }

  const auto restored = OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
  ASSERT_TRUE(restored.project);
  auto& sleeve = *restored.project->GetSleeveService();
  EXPECT_EQ(sleeve.ResolveFolder(L"/collections/keepers")->element_id_, album);
  const auto ids = sleeve.Read<std::vector<sl_element_id_t>>(
      [album](FileSystem& fs) { return fs.ListFileIds(album); });
  EXPECT_EQ(ids, (std::vector<sl_element_id_t>{1}));
  EXPECT_THROW((void)sleeve.ResolveFolder(L"/temporary"), std::runtime_error);
}

TEST_F(ProjectRecoveryStoreTest, ReplayOfRemovalDoesNotTouchSourceFiles) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto source = root_ / "one.jpg";
  {
    std::ofstream file(source, std::ios::binary);
    file << "source file bytes";
    ASSERT_TRUE(file);
  }
  auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());

  const auto editing = root_ / "editing";
  const auto reopened = root_ / "reopened";
  std::filesystem::create_directory(editing);
  std::filesystem::create_directory(reopened);
  {
    const auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
    ASSERT_TRUE(opened.project);
    ASSERT_EQ(CommitLibraryRemoval(*opened.project, 0, {1}).deleted_files_.size(), 1);
    EXPECT_EQ(opened.project->GetStorage()->GetImageStore().GetImageById(1), nullptr);
    EXPECT_EQ(ReadAll(source), "source file bytes");
  }
  const auto restored = OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
  ASSERT_TRUE(restored.project);
  auto& storage = *restored.project->GetStorage();
  EXPECT_FALSE(storage.GetElementStore().HasElement(1));
  EXPECT_TRUE(storage.GetElementStore().HasElement(2));
  EXPECT_EQ(storage.GetImageStore().GetImageById(1), nullptr);
  EXPECT_EQ(ReadAll(source), "source file bytes");
}

TEST_F(ProjectRecoveryStoreTest, EditorCheckpointRecoversHistoryAndMaskAssets) {
  test::EditorMiniGitProjectFixture project_;
  project_.SetUp();
  const auto    cleanup = qScopeGuard([&] { project_.TearDown(); });
  const auto    element = test::EditorMiniGitProjectFixture::kElementA;
  QTemporaryDir recovery_dir(QDir::tempPath() + QStringLiteral("/er-XXXXXX"));
  ASSERT_TRUE(recovery_dir.isValid());
  const auto root    = std::filesystem::path(recovery_dir.path().toStdWString());
  const auto package = project_.root_dir() / "base.alcd";
  auto       live    = std::shared_ptr<ProjectService>(project_.storage(), &project_.project());
  {
    ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
    ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  }
  const auto staged = root / "staged.alcd";
  ASSERT_TRUE(std::filesystem::copy_file(package, staged));
  uint64_t checksum = 0;
  ASSERT_TRUE(project_pack::VerifyPackedProject(staged, &checksum, nullptr));

  MaskAsset asset;
  asset.descriptor = {{2, 2}, {0.0f, 0.0f, 1.0f, 1.0f}};
  asset.pixels     = {0, 64, 128, 255};
  asset.key        = MakeMaskAssetKey(asset.descriptor, asset.pixels);
  head_commit_hash_t masked_head;
  head_commit_hash_t branch_head;
  version_ref_id_t   branch;
  {
    auto recovery =
        ProjectRecoveryStore::Create(root, package, live->GetProjectUUID(), staged, checksum);
    CommitEditorMaskAsset(*project_.storage(), recovery.get(), asset);
    CommitEditorMaskAsset(*project_.storage(), recovery.get(), asset);
    ASSERT_TRUE(project_.AppendExposureEdit(element, 0.0f, 1.25f));
    auto graph        = project_.graph(element);
    branch            = graph->CreateVersionRefAtActiveHead("Unmasked");
    branch_head       = graph->GetVersionRef(branch).head_commit_hash;
    auto source       = grade_mask_test::MakeAiSegmentationSource(std::string(asset.key.Value()));
    source.descriptor = asset.descriptor;
    source.analysis_extent = asset.descriptor.extent;
    const auto mask =
        grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.recovery"}, std::move(source));
    AddMaskChange change;
    change.node_id   = NodeId{"grade.primary"};
    change.mask_id   = MaskId{"mask.recovery"};
    change.mask      = MaskModelToJson(mask);
    const auto batch = PipelineEditBatch::Make(PipelineEditOperationKind::AddMask, {change},
                                               "history.operation.add_mask");
    ASSERT_TRUE(project_.working_history(element).AppendEdit(batch).committed);
    auto        capture    = project_.CaptureWorkingState(element, 1.25f);
    auto&       state      = capture.materialization.image_state;
    auto        checkpoint = DecodePipelineDocumentCheckpoint(*state.serialized_pipeline_state);
    std::string error;
    ASSERT_TRUE(ApplyPipelineEditBatch(checkpoint.document, batch,
                                       PipelineEditApplyDirection::Forward, &error))
        << error;
    state.serialized_pipeline_state = EncodePipelineDocumentCheckpoint(
        capture.root_id, capture.working_head, capture.transaction_chain_hash, checkpoint.document);
    masked_head                           = capture.working_head;
    auto                      coordinator = std::make_shared<EditorSaveCheckpointCoordinator>();
    EditorMiniGitMaterializer writer(project_.storage(), coordinator, recovery);
    auto                      lock = coordinator->AcquireBlocking(element);
    ASSERT_TRUE(lock.owns_lock());
    const auto result = writer.Materialize(capture, &error);
    ASSERT_TRUE(result.materialized) << error << result.error;
    ASSERT_TRUE(
        project_.journal(element).TruncateThroughSequence(*capture.last_journal_sequence, &error))
        << error;
    EXPECT_EQ(std::filesystem::file_size(capture.journal_path), 0u);
    int asset_records = 0;
    recovery->ReplayRecords(0, [&](const ProjectRecoveryRecord& record) {
      asset_records += record.operation == ProjectRecoveryOperation::kMaskAsset ? 1 : 0;
    });
    EXPECT_EQ(asset_records, 1);
  }

  const auto workspace = project_.root_dir() / "restored";
  std::filesystem::create_directory(workspace);
  const auto restored =
      OpenProjectWithRecovery(root, package, workspace, QStringLiteral("restored"));
  ASSERT_TRUE(restored.project);
  const auto verify_history = [&](ProjectService& project) {
    auto       session = project.GetStorage()->OpenSession();
    const auto graph   = session.CommitGraph().LoadGraph(element);
    ASSERT_TRUE(graph);
    EXPECT_EQ(graph->CommitCount(), 2u);
    EXPECT_EQ(graph->GetVersionRef(branch).head_commit_hash, branch_head);
    EXPECT_EQ(graph->GetActiveVersionRef().head_commit_hash, masked_head);
    std::set<MaskAssetKey> references;
    const auto&            checkpoint = graph->GetImageEditState().serialized_pipeline_state;
    ASSERT_TRUE(checkpoint);
    CollectAiMaskAssetKeys(*checkpoint, references);
    EXPECT_EQ(references, (std::set<MaskAssetKey>{asset.key}));
    EXPECT_EQ(session.MaskAssets().Read(asset.key).pixels, asset.pixels);
  };
  ASSERT_NO_FATAL_FAILURE(verify_history(*restored.project));

  ProjectPackageWriter writer(restored.project, restored.project->GetMetaPath(), package,
                              std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto packaged_workspace = project_.root_dir() / "packaged";
  ASSERT_TRUE(std::filesystem::create_directory(packaged_workspace));
  const auto packaged =
      OpenProjectWithRecovery(root, package, packaged_workspace, QStringLiteral("packaged"),
                              {ProjectRecoveryOpenMode::kOpenSaved});
  ASSERT_TRUE(packaged.project);
  ASSERT_NO_FATAL_FAILURE(verify_history(*packaged.project));
}

TEST_F(ProjectRecoveryStoreTest, UnfinishedEditorJournalReplaysAfterTheStoredPrefix) {
  test::EditorMiniGitProjectFixture fixture;
  fixture.SetUp();
  const auto     cleanup = qScopeGuard([&] { fixture.TearDown(); });
  auto           initial = std::shared_ptr<ProjectService>(fixture.storage(), &fixture.project());
  constexpr auto element = test::EditorMiniGitProjectFixture::kElementA;
  const auto     mix     = [](float before, float after) {
    const SetNodeMixChange change{NodeId{"grade.primary"}, before, after};
    return PipelineEditBatch::Make(PipelineEditOperationKind::SetNodeMix, {change},
                                   "history.operation.set_node_mix");
  };

  for (const bool publish_first : {false, true}) {
    SCOPED_TRACE(publish_first);
    QTemporaryDir directory(QDir::tempPath() + QStringLiteral("/ew-XXXXXX"));
    ASSERT_TRUE(directory.isValid());
    const auto root    = std::filesystem::path(directory.path().toStdWString());
    const auto package = root / "project.alcd";
    {
      ProjectPackageWriter writer(initial, initial->GetMetaPath(), package,
                                  std::make_shared<std::mutex>());
      ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
    }
    const auto editing = root / "editing";
    ASSERT_TRUE(std::filesystem::create_directory(editing));
    std::filesystem::path editor_journal;
    head_commit_hash_t    expected_head;
    {
      auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
      ASSERT_TRUE(opened.project);
      auto storage  = opened.project->GetStorage();
      auto recovery = opened.project->GetRecoveryStore();
      std::filesystem::create_directories(recovery->editor_journal_directory());
      editor_journal = recovery->editor_journal_directory() /
                       ("image-" + std::to_string(element) + ".mini-git.wal");
      auto stored    = storage->OpenSession().CommitGraph().LoadGraph(element);
      ASSERT_TRUE(stored);
      auto                  graph   = std::make_shared<CommitGraph>(std::move(*stored));
      auto                  journal = std::make_shared<MiniGitJournal>(editor_journal);
      MiniGitWorkingHistory history(graph, journal);
      ASSERT_TRUE(history.AppendEdit(mix(1.0f, 0.5f)).committed);

      if (publish_first) {
        const auto root_bytes = storage->OpenSession().CommitGraph().GetRootSerializedPipelineState(
            element, graph->GetRootId());
        ASSERT_TRUE(root_bytes);
        auto        original = DecodePipelineRootState(*root_bytes);
        std::string error;
        ASSERT_TRUE(ApplyPipelineEditBatch(original.document, mix(1.0f, 0.5f),
                                           PipelineEditApplyDirection::Forward, &error))
            << error;
        const auto                     head  = graph->GetActiveVersionRef().head_commit_hash;
        const auto                     chain = graph->ChainHashForHead(head);
        const auto                     wal   = journal->Snapshot();
        const EditorMiniGitSaveCapture capture{
            .element_id             = element,
            .version_id             = graph->GetActiveVersionId(),
            .root_id                = graph->GetRootId(),
            .working_head           = head,
            .transaction_chain_hash = chain,
            .materialization        = graph->CaptureMaterializationWithSerializedPipelineState(
                EncodePipelineDocumentCheckpoint(graph->GetRootId(), head, chain,
                                                 original.document)),
            .journal_records        = wal.records,
            .journal_path           = editor_journal,
            .first_journal_sequence = wal.first_sequence,
            .last_journal_sequence  = wal.last_sequence,
        };
        auto                      coordinator = std::make_shared<EditorSaveCheckpointCoordinator>();
        EditorMiniGitMaterializer materializer(storage, coordinator, recovery);
        auto                      lock = coordinator->AcquireBlocking(element);
        ASSERT_TRUE(lock.owns_lock());
        ASSERT_TRUE(materializer.Materialize(capture, &error).materialized) << error;
        ProjectPackageWriter writer(opened.project, opened.project->GetMetaPath(), package,
                                    std::make_shared<std::mutex>());
        ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
      }

      ASSERT_TRUE(history.AppendEdit(mix(0.5f, 0.25f)).committed);
      expected_head = graph->GetActiveVersionRef().head_commit_hash;
      ASSERT_EQ(journal->Snapshot().records.size(), 2u);
    }

    const auto reopened = root / "reopened";
    ASSERT_TRUE(std::filesystem::create_directory(reopened));
    const auto recovered =
        OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
    ASSERT_TRUE(recovered.project) << recovered.recovery_error.toStdString();
    const auto graph =
        recovered.project->GetStorage()->OpenSession().CommitGraph().LoadGraph(element);
    ASSERT_TRUE(graph);
    EXPECT_EQ(graph->CommitCount(), 2u);
    EXPECT_EQ(graph->GetActiveVersionRef().head_commit_hash, expected_head);
    const auto& stored = graph->GetImageEditState().serialized_pipeline_state;
    ASSERT_TRUE(stored);
    EXPECT_FLOAT_EQ(DecodePipelineDocumentCheckpoint(*stored).document.PrimaryGrade()->Mix(),
                    0.25f);
    EXPECT_EQ(std::filesystem::file_size(editor_journal), 0u);
  }
}

}  // namespace
}  // namespace alcedo

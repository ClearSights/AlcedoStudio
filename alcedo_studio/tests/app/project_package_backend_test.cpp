//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// Packed project save and open (#709): streaming of database payloads larger than 2 GiB, the
// header size check, the byte layout of existing packages, the project temp sweep, and the
// recovery of a failed DB snapshot.

#include "app/project_package_backend.hpp"

#include <duckdb.h>
#include <gtest/gtest.h>
#include <xxhash.h>

#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QLockFile>
#include <QProcess>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <json.hpp>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "../support/storage_test_access.hpp"
#include "app/import_service.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_library_mutations.hpp"
#include "app/project_package_writer.hpp"
#include "app/project_recovery_open.hpp"
#include "app/project_semantic_recovery.hpp"
#include "app/project_service.hpp"
#include "sleeve/sleeve_filter/filter_factory.hpp"
#include "storage/query/filter_compiler.hpp"
#include "support/test_temp_directory.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// psapi.h and winioctl.h need the Windows types above.
#include <psapi.h>
#include <winioctl.h>
#else
#include <sys/resource.h>
#endif

namespace alcedo {
namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kGiB = 1024ULL * kMiB;

void WriteText(const std::filesystem::path& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

auto ReadAll(const std::filesystem::path& path) -> std::string {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

auto CurrentMetadataJson() -> std::string {
  nlohmann::json metadata;
  metadata["project_file_version"] = std::string(project_pack::kProjectFileVersion);
  return metadata.dump();
}

void AppendU32Le(std::string* out, uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out->push_back(static_cast<char>((value >> (i * 8)) & 0xFFU));
  }
}

void AppendU64Le(std::string* out, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out->push_back(static_cast<char>((value >> (i * 8)) & 0xFFULL));
  }
}

/// The packed project byte layout of project_package_backend.hpp, built in memory with one
/// XXH3 call over the concatenated bytes, as the code before #709 computed it.
auto BuildPackageBytes(const std::string& meta, const std::string& db) -> std::string {
  std::string hashed(project_pack::kPackedProjectMagic.begin(),
                     project_pack::kPackedProjectMagic.end());
  AppendU32Le(&hashed, project_pack::kPackedProjectVersion);
  AppendU64Le(&hashed, meta.size());
  AppendU64Le(&hashed, db.size());
  const std::string payload = meta + db;
  const uint64_t checksum = XXH3_64bits((hashed + payload).data(), hashed.size() + payload.size());
  std::string    package  = hashed;
  AppendU64Le(&package, checksum);
  return package + payload;
}

void SetModifiedHoursAgo(const std::filesystem::path& path, int hours) {
  std::filesystem::last_write_time(
      path, std::filesystem::file_time_type::clock::now() - std::chrono::hours(hours));
}

auto PeakProcessMemoryBytes() -> uint64_t {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) == 0) {
    return 0;
  }
  return static_cast<uint64_t>(counters.PeakWorkingSetSize);
#else
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  return static_cast<uint64_t>(usage.ru_maxrss);  // bytes on macOS
#endif
}

/// Creates @p path with @p size bytes and no allocated data (NTFS sparse file, APFS hole).
auto CreateSparseFile(const std::filesystem::path& path, uint64_t size) -> bool {
#ifdef _WIN32
  HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD      returned = 0;
  const bool sparse =
      DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) != 0;
  CloseHandle(handle);
  if (!sparse) {
    return false;
  }
#else
  {
    std::ofstream create(path, std::ios::binary | std::ios::trunc);
  }
#endif
  std::error_code ec;
  std::filesystem::resize_file(path, size, ec);
  return !ec;
}

void WriteBytesAt(const std::filesystem::path& path, uint64_t offset, const std::string& bytes) {
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  file.seekp(static_cast<std::streamoff>(offset));
  file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

auto ReadBytesAt(const std::filesystem::path& path, uint64_t offset, size_t count) -> std::string {
  std::ifstream file(path, std::ios::binary);
  file.seekg(static_cast<std::streamoff>(offset));
  std::string bytes(count, '\0');
  file.read(bytes.data(), static_cast<std::streamsize>(count));
  return bytes;
}

class ProjectPackageBackendTest : public ::testing::Test {
 protected:
  void SetUp() override { root_ = temp_dir_.Path(); }

  test::TestTempDirectory temp_dir_;
  std::filesystem::path   root_;
};


auto RecoveryFixture(const std::filesystem::path& root) -> std::shared_ptr<ProjectService> {
  auto project = std::make_shared<ProjectService>(root / "live.db", root / "live.json",
                                                   ProjectOpenMode::kCreateNew);
  auto& images = project->GetStorage()->GetImageStore();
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

class AutosaveResults {
 public:
  void Add(ProjectSaveResult result) {
    {
      const std::lock_guard lock(mutex_);
      results_.push_back(std::move(result));
    }
    ready_.notify_all();
  }

  auto WaitFor(std::size_t count, std::chrono::milliseconds timeout = std::chrono::seconds(5))
      -> bool {
    std::unique_lock lock(mutex_);
    return ready_.wait_for(lock, timeout, [&] { return results_.size() >= count; });
  }

  auto At(std::size_t index) -> ProjectSaveResult {
    const std::lock_guard lock(mutex_);
    return results_.at(index);
  }

 private:
  std::mutex                     mutex_;
  std::condition_variable        ready_;
  std::vector<ProjectSaveResult> results_;
};

auto OpenAutosaveFixture(const std::filesystem::path& root) -> ProjectRecoveryOpenResult {
  const auto package = root / "autosave.alcd";
  {
    auto                 base = RecoveryFixture(root);
    ProjectPackageWriter writer(base, base->GetMetaPath(), package, std::make_shared<std::mutex>());
    const auto           initial = writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace);
    if (!initial.succeeded()) {
      throw std::runtime_error(initial.error.toStdString());
    }
  }
  const auto workspace = root / "working";
  std::filesystem::create_directory(workspace);
  return OpenProjectWithRecovery(root / "recovery", package, workspace, QStringLiteral("work"));
}

auto PublishedRating(const std::filesystem::path& package, const std::filesystem::path& output)
    -> int {
  std::string ignored;
  QString     error;
  if (!project_pack::ReadPackedProject(package, &ignored, output, &error)) {
    throw std::runtime_error(error.toStdString());
  }
  Storage database(output);
  return database.GetImageStore().GetImageById(1)->exif_display_.rating_;
}

TEST_F(ProjectPackageBackendTest, BurstRatingsPublishOnceAfterThePause) {
  using namespace std::chrono_literals;
  auto opened = OpenAutosaveFixture(root_);
  ASSERT_TRUE(opened.project);
  AutosaveResults                       results;
  std::chrono::steady_clock::time_point capture_started;
  ProjectPackageWriter writer(opened.project, opened.project->GetMetaPath(), opened.package,
                              std::make_shared<std::mutex>(), {300ms, 3s},
                              [&](ProjectSaveStep step) {
                                if (step == ProjectSaveStep::kCapture &&
                                    capture_started == std::chrono::steady_clock::time_point{}) {
                                  capture_started = std::chrono::steady_clock::now();
                                }
                              });
  writer.EnableAutosave([&](auto result) { results.Add(std::move(result)); });

  std::chrono::steady_clock::time_point last_input;
  for (const int stars : {1, 3, 5, 2, 4}) {
    last_input = std::chrono::steady_clock::now();
    opened.project->CommitLibraryRating(1, 1, stars);
  }
  ASSERT_TRUE(results.WaitFor(1));
  EXPECT_TRUE(results.At(0).succeeded()) << results.At(0).error.toStdString();
  EXPECT_GE(capture_started - last_input, 300ms);
  EXPECT_EQ(PublishedRating(opened.package, root_ / "burst.db"), 4);
  EXPECT_FALSE(results.WaitFor(2, 400ms));
}

TEST_F(ProjectPackageBackendTest, ContinuousRatingsStartSaveByTheMaximumWait) {
  using namespace std::chrono_literals;
  auto opened = OpenAutosaveFixture(root_);
  ASSERT_TRUE(opened.project);
  using Clock = std::chrono::steady_clock;
  std::promise<Clock::time_point> starting_capture;
  auto                            captured = starting_capture.get_future();
  bool                            first    = true;
  ProjectPackageWriter            writer(
      opened.project, opened.project->GetMetaPath(), opened.package, std::make_shared<std::mutex>(),
      {350ms, 750ms}, [&](ProjectSaveStep step) {
        if (step == ProjectSaveStep::kCapture && std::exchange(first, false)) {
          starting_capture.set_value(Clock::now());
        }
      });
  writer.EnableAutosave({});
  const auto first_input = Clock::now();
  const auto expiry      = first_input + 2s;
  int        stars       = 0;
  do {
    opened.project->CommitLibraryRating(1, 1, stars++ % 6);
    if (captured.wait_for(50ms) == std::future_status::ready) {
      break;
    }
  } while (std::chrono::steady_clock::now() < expiry);
  ASSERT_EQ(captured.wait_for(0ms), std::future_status::ready);
  EXPECT_LE(captured.get() - first_input, 1500ms);
  EXPECT_GT(stars, 1);
}

TEST_F(ProjectPackageBackendTest, FinalSavePublishesPendingRatingBeforeAutosaveDeadline) {
  using namespace std::chrono_literals;
  auto opened = OpenAutosaveFixture(root_);
  ASSERT_TRUE(opened.project);

  AutosaveResults autosaves;
  std::promise<ProjectSaveResult> final_result;
  auto final_save = final_result.get_future();
  ProjectPackageWriter writer(opened.project, opened.project->GetMetaPath(), opened.package,
                              std::make_shared<std::mutex>(), {1min, 2min});
  writer.EnableAutosave([&](auto result) { autosaves.Add(std::move(result)); });
  opened.project->CommitLibraryRating(1, 1, 5);
  ASSERT_EQ(PublishedRating(opened.package, root_ / "before-quit.db"), 0);

  // Closing an entered project submits a replacement request through the same writer.
  writer.RequestSave(ProjectPackageWriter::Publication::kReplace, {}, [&](auto result) {
    final_result.set_value(std::move(result));
  });
  ASSERT_EQ(final_save.wait_for(10s), std::future_status::ready);
  const auto saved = final_save.get();
  ASSERT_TRUE(saved.succeeded()) << saved.error.toStdString();
  EXPECT_EQ(PublishedRating(opened.package, root_ / "after-quit.db"), 5);
  EXPECT_FALSE(autosaves.WaitFor(1, 0ms));
}

TEST_F(ProjectPackageBackendTest, CompletionOfFirstSaveLeavesLaterRatingPending) {
  using namespace std::chrono_literals;
  auto opened = OpenAutosaveFixture(root_);
  ASSERT_TRUE(opened.project);
  AutosaveResults      results;
  std::promise<void>   first_captured, first_continue, second_capture, second_continue;
  auto                 first_ready    = first_captured.get_future();
  auto                 second_ready   = second_capture.get_future();
  auto                 proceed_first  = first_continue.get_future();
  auto                 proceed_second = second_continue.get_future();
  int                  captures       = 0;
  ProjectPackageWriter writer(opened.project, opened.project->GetMetaPath(), opened.package,
                              std::make_shared<std::mutex>(), {100ms, 2s},
                              [&](ProjectSaveStep step) {
                                if (step == ProjectSaveStep::kCapture && ++captures == 2) {
                                  second_capture.set_value();
                                  proceed_second.wait();
                                } else if (step == ProjectSaveStep::kMetadata && captures == 1) {
                                  first_captured.set_value();
                                  proceed_first.wait();
                                }
                              });
  auto                 release_first  = qScopeGuard([&] { first_continue.set_value(); });
  auto                 release_second = qScopeGuard([&] { second_continue.set_value(); });
  writer.EnableAutosave([&](auto result) { results.Add(std::move(result)); });
  opened.project->CommitLibraryRating(1, 1, 2);
  ASSERT_EQ(first_ready.wait_for(5s), std::future_status::ready);
  opened.project->CommitLibraryRating(1, 1, 5);
  first_continue.set_value();
  release_first.dismiss();

  ASSERT_TRUE(results.WaitFor(1));
  ASSERT_TRUE(results.At(0).succeeded()) << results.At(0).error.toStdString();
  ASSERT_EQ(second_ready.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(PublishedRating(opened.package, root_ / "first.db"), 2);
  second_continue.set_value();
  release_second.dismiss();
  ASSERT_TRUE(results.WaitFor(2));
  ASSERT_TRUE(results.At(1).succeeded()) << results.At(1).error.toStdString();
  EXPECT_EQ(PublishedRating(opened.package, root_ / "second.db"), 5);
}

TEST_F(ProjectPackageBackendTest, MaintenanceWaitsForRunningPublication) {
  using namespace std::chrono_literals;
  auto opened = OpenAutosaveFixture(root_);
  ASSERT_TRUE(opened.project);
  AutosaveResults      results;
  std::promise<void>   captured, continue_publication;
  auto                 reached_capture = captured.get_future();
  auto                 proceed         = continue_publication.get_future();
  bool                 first           = true;
  ProjectPackageWriter writer(
      opened.project, opened.project->GetMetaPath(), opened.package, std::make_shared<std::mutex>(),
      {60ms, 1s}, [&](ProjectSaveStep step) {
        if (step == ProjectSaveStep::kMetadata && std::exchange(first, false)) {
          captured.set_value();
          proceed.wait();
        }
      });
  std::future<void> maintenance;
  auto              release = qScopeGuard([&] { continue_publication.set_value(); });
  writer.EnableAutosave([&](auto result) { results.Add(std::move(result)); });
  opened.project->CommitLibraryRating(1, 1, 2);
  ASSERT_EQ(reached_capture.wait_for(5s), std::future_status::ready);
  maintenance = std::async(std::launch::async, [&] { writer.PauseAutosaveAndDrain(); });
  EXPECT_EQ(maintenance.wait_for(100ms), std::future_status::timeout);
  opened.project->CommitLibraryRating(1, 1, 3);
  continue_publication.set_value();
  release.dismiss();
  ASSERT_EQ(maintenance.wait_for(5s), std::future_status::ready);
  ASSERT_TRUE(results.WaitFor(1));
  EXPECT_TRUE(results.At(0).succeeded()) << results.At(0).error.toStdString();
  EXPECT_FALSE(results.WaitFor(2, 150ms));
  EXPECT_EQ(PublishedRating(opened.package, root_ / "drained.db"), 2);
  writer.ResumeAutosave();
  ASSERT_TRUE(results.WaitFor(2));
  EXPECT_TRUE(results.At(1).succeeded()) << results.At(1).error.toStdString();
  EXPECT_EQ(PublishedRating(opened.package, root_ / "resumed.db"), 3);
}

TEST_F(ProjectPackageBackendTest, AutosaveWaitsForImportedFilesAfterWritingTheirRoots) {
  using namespace std::chrono_literals;
  auto opened = OpenAutosaveFixture(root_);
  ASSERT_TRUE(opened.project);
  AutosaveResults      results;
  std::promise<void>   first_capture_started, first_capture_finished;
  auto                 capture    = first_capture_started.get_future();
  auto                 captured   = first_capture_finished.get_future();
  bool                 first      = true;
  bool                 first_copy = true;
  ProjectPackageWriter writer(
      opened.project, opened.project->GetMetaPath(), opened.package, std::make_shared<std::mutex>(),
      {60ms, 1s}, [&](ProjectSaveStep step) {
        if (step == ProjectSaveStep::kCapture && std::exchange(first, false)) {
          first_capture_started.set_value();
        }
        if (step == ProjectSaveStep::kMetadata && std::exchange(first_copy, false)) {
          first_capture_finished.set_value();
        }
      });
  writer.EnableAutosave([&](auto result) { results.Add(std::move(result)); });

  auto&             project  = *opened.project;
  auto              pipeline = std::make_shared<PipelineMgmtService>(project.GetStorage());
  ImportServiceImpl importer(project.GetSleeveService(), project.GetImagePoolService(), pipeline,
                             std::make_shared<ProductDefaultRawImportLookSource>(),
                             project.GetRecoveryStore());
  const auto        photo = root_ / "imported.png";
  QImage            image(16, 12, QImage::Format_RGB32);
  image.fill(Qt::yellow);
  ASSERT_TRUE(image.save(QString::fromStdWString(photo.wstring())));
  auto                       job = std::make_shared<ImportJob>();
  std::promise<ImportResult> read;
  auto                       read_complete = read.get_future();
  job->on_finished_ = [&](const ImportResult& result) { read.set_value(result); };
  importer.ImportToFolder({photo}, {}, {}, job);
  ASSERT_EQ(read_complete.wait_for(10s), std::future_status::ready);
  ASSERT_EQ(read_complete.get().imported_, 1u);
  EXPECT_EQ(project.GetStorage()->GetElementStore().CountFilesInFolder(0), 2);

  project.CommitLibraryRating(1, 1, 4);
  ASSERT_EQ(capture.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(captured.wait_for(250ms), std::future_status::timeout);
  EXPECT_EQ(PublishedRating(opened.package, root_ / "before-import.db"), 0);

  importer.SyncImports(job->import_log_->Snapshot(), {}, *job);
  ASSERT_TRUE(results.WaitFor(1));
  ASSERT_TRUE(results.At(0).succeeded()) << results.At(0).error.toStdString();
  std::string metadata;
  QString     error;
  const auto  copied = root_ / "after-import.db";
  ASSERT_TRUE(project_pack::ReadPackedProject(opened.package, &metadata, copied, &error))
      << error.toStdString();
  Storage published(copied);
  EXPECT_EQ(published.GetElementStore().CountFilesInFolder(0), 3);
  EXPECT_EQ(published.GetImageStore().GetImageById(1)->exif_display_.rating_, 4);
}

TEST_F(ProjectPackageBackendTest, ReplayRestoresImportedPhotosWithSourceOffline) {
  const auto root = root_ / "recovery";
  const auto package = root_ / "project.alcd";
  auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto editing = root_ / "editing";
  const auto reopened = root_ / "reopened";
  const auto source = root_ / "source";
  const auto photo = source / "nested" / "photo.png";
  std::filesystem::create_directories(editing);
  std::filesystem::create_directory(reopened);
  std::filesystem::create_directories(photo.parent_path());
  QImage pixels(16, 12, QImage::Format_RGB32);
  pixels.fill(Qt::yellow);
  ASSERT_TRUE(pixels.save(QString::fromStdWString(photo.wstring())));

  mount_id_t mount = 0;
  sl_element_id_t folder_id = 0;
  sl_element_id_t file_id = 0;
  image_id_t image_id = 0;
  root_id_t stored_root;
  std::optional<SourceFileRecord> stored_source;
  std::optional<std::time_t> stored_scan_time;
  std::string stored_metadata;
  {
    const auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
    ASSERT_TRUE(opened.project);
    auto& project = *opened.project;
    auto pipeline = std::make_shared<PipelineMgmtService>(project.GetStorage());
    ImportServiceImpl importer(project.GetSleeveService(), project.GetImagePoolService(), pipeline,
                              std::make_shared<ProductDefaultRawImportLookSource>(),
                              project.GetRecoveryStore());
    auto mounts = project.GetMountService();
    mount = mounts->CreateMount(source);
    const auto scan = mounts->ScanMount({.mount_id = mount, .importer = &importer});
    ASSERT_EQ(scan.status, MountScanStatus::kComplete) << scan.error;
    ASSERT_EQ(scan.imported_count, 1u);
    const auto summaries = mounts->ListMounts();
    ASSERT_EQ(summaries.size(), 1u);
    ASSERT_EQ(summaries.front().present_element_ids.size(), 1u);
    file_id = summaries.front().present_element_ids.front();
    stored_scan_time = summaries.front().record.last_scan_at;
    ASSERT_TRUE(stored_scan_time);
    stored_source = project.GetStorage()->GetMountStore().ReadSourceFile(file_id);
    ASSERT_TRUE(stored_source);
    const auto folders = project.GetSleeveService()->ReadMountFolders(
        summaries.front().record.root_folder_id, mount);
    ASSERT_EQ(folders.size(), 1u);
    folder_id = folders.front().folder_id;
    auto storage = project.GetStorage();
    const auto file =
        std::dynamic_pointer_cast<SleeveFile>(storage->GetElementStore().GetElementById(file_id));
    ASSERT_TRUE(file);
    image_id = file->image_id_;
    const auto image = storage->GetImageStore().GetImageById(image_id);
    ASSERT_TRUE(image);
    const auto metadata = ImageMapper::ToParams(image);
    ASSERT_TRUE(metadata.metadata);
    stored_metadata = *metadata.metadata;
    const auto label = storage->OpenSession().CommitGraph().GetMaterializedHistoryLabel(file_id);
    ASSERT_TRUE(label);
    stored_root = label->root_id;
  }

  std::filesystem::rename(source, root_ / "offline");
  const auto restored = OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
  ASSERT_TRUE(restored.project);
  const auto summaries = restored.project->GetMountService()->ListMounts();
  ASSERT_EQ(summaries.size(), 1u);
  EXPECT_EQ(summaries.front().record.id, mount);
  EXPECT_EQ(summaries.front().record.last_scan_at, stored_scan_time);
  EXPECT_EQ(restored.project->GetStorage()->GetMountStore().ReadSourceFile(file_id), stored_source);
  EXPECT_EQ(summaries.front().present_element_ids, std::vector<sl_element_id_t>{file_id});
  auto sleeve = restored.project->GetSleeveService();
  const auto folders = sleeve->ReadMountFolders(summaries.front().record.root_folder_id, mount);
  ASSERT_EQ(folders.size(), 1u);
  EXPECT_EQ(folders.front().folder_id, folder_id);
  EXPECT_EQ(sleeve->Read<std::vector<sl_element_id_t>>(
                [folder_id](FileSystem& fs) { return fs.ListFileIds(folder_id); }),
            std::vector<sl_element_id_t>{file_id});
  auto storage = restored.project->GetStorage();
  const auto image = storage->GetImageStore().GetImageById(image_id);
  ASSERT_TRUE(image);
  EXPECT_EQ(image->image_path_, photo);
  const auto metadata = ImageMapper::ToParams(image);
  ASSERT_TRUE(metadata.metadata);
  EXPECT_EQ(*metadata.metadata, stored_metadata);
  const auto label = storage->OpenSession().CommitGraph().GetMaterializedHistoryLabel(file_id);
  ASSERT_TRUE(label);
  EXPECT_EQ(label->root_id, stored_root);
}

TEST_F(ProjectPackageBackendTest, ReplayRestoresSemanticResultsWithoutModel) {
  const auto root = root_ / "recovery";
  const auto package = root_ / "project.alcd";
  auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto editing = root_ / "editing";
  const auto reopened = root_ / "reopened";
  std::filesystem::create_directories(editing);
  std::filesystem::create_directory(reopened);

  const std::string key = "recovery-local-test";
  const std::string prompts = "test-prompts";
  std::vector<float> landscape(kSemanticEmbeddingDim);
  std::vector<float> portrait(kSemanticEmbeddingDim);
  landscape[0] = 1.0F;
  portrait[1] = 1.0F;
  std::string error;
  std::vector<SemanticImageLabelRecord> assigned;
  {
    const auto opened = OpenProjectWithRecovery(root, package, editing, QStringLiteral("editing"));
    ASSERT_TRUE(opened.project);
    auto storage = opened.project->GetStorage();
    auto* recorder = opened.project->GetRecoveryStore().get();
    ASSERT_TRUE(CommitSemanticModel(
        recorder, storage->GetSemanticModelRegistry(),
        {.model_key_ = key, .model_id_ = "test", .revision_ = "1",
         .prompt_config_hash_ = prompts, .active_ = false}, &error)) << error;
    ASSERT_TRUE(ActivateSemanticModel(recorder, storage->GetSemanticModelRegistry(), key, &error))
        << error;
    const std::array<SemanticLabelPrototypeRecord, 2> prototypes{
        SemanticLabelPrototypeRecord{key, "landscape", prompts, landscape},
        SemanticLabelPrototypeRecord{key, "portrait", prompts, portrait}};
    ASSERT_TRUE(CommitSemanticPrototypes(recorder, storage->GetSemanticLabelStore(), prototypes,
                                        &error)) << error;
    const std::array<SemanticImageEmbeddingRecord, 1> embeddings{
        SemanticImageEmbeddingRecord{1, 1, key, landscape}};
    ASSERT_TRUE(CommitSemanticEmbeddings(recorder, storage->GetSemanticEmbeddingStore(), embeddings,
                                        {.prompt_config_hash_ = prompts}, &assigned, &error))
        << error;
    ASSERT_EQ(assigned.size(), 1u);
    ASSERT_EQ(assigned.front().label_, "landscape");
  }

  const auto restored = OpenProjectWithRecovery(root, package, reopened, QStringLiteral("reopened"));
  ASSERT_TRUE(restored.project);
  const auto storage = restored.project->GetStorage();
  EXPECT_EQ(storage->GetSemanticLabelStore().CountLabelPrototypes(key, prompts), 2u);
  EXPECT_EQ(storage->GetSemanticEmbeddingStore().CountImageEmbeddingsForFile(1, key), 1u);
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
  process.start(QStringLiteral(ALCEDO_PROJECT_RECOVERY_PROCESS_PATH),
                {QString::fromStdWString(root.wstring()), QString::fromStdWString(package.wstring()),
                 mode});
  ASSERT_TRUE(process.waitForStarted(15000)) << process.errorString().toStdString();
  // A newline confirms the real filesystem operation finished. Kill bypasses stack unwinding.
  QByteArray ready;
  QElapsedTimer elapsed;
  elapsed.start();
  while (!ready.contains("ready\n") && !ready.contains("ready\r\n") &&
         elapsed.elapsed() < 15000 && process.waitForReadyRead(15000 - elapsed.elapsed())) {
    ready += process.readAllStandardOutput();
  }
  const bool reached = ready.contains("ready\n") || ready.contains("ready\r\n");
  const auto child_error = process.readAllStandardError().toStdString();
  if (process.state() != QProcess::NotRunning) {
    process.kill();
    if (process.state() != QProcess::NotRunning) {
      ASSERT_TRUE(process.waitForFinished(15000)) << process.errorString().toStdString();
    }
  }
  ASSERT_TRUE(reached) << child_error;
}

TEST_F(ProjectPackageBackendTest, InterruptedAppendLeavesEarlierEditsRecoverable) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto live = RecoveryFixture(root_);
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
  const auto& recovery = opened.project->GetRecoveryStore();
  std::vector<ProjectRatingRecoveryRecord> records;
  recovery->Replay(0, [&](ProjectRatingRecoveryRecord record) { records.push_back(record); });
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().image_id, 1u);
}

TEST_F(ProjectPackageBackendTest, FailedJournalAppendBlocksPublication) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto live = RecoveryFixture(root_);
  auto recovery = ProjectRecoveryStore::Create(root, package, live->GetProjectUUID());
  live->SetRecoveryStore(recovery);
  EXPECT_TRUE(recovery->SelectInput(std::nullopt).package.empty());
  EXPECT_FALSE(recovery->SelectInput(std::nullopt).conflicts);
  const auto journal = recovery->journal_path();
  const auto backup = journal.parent_path() / "saved.journal";
  std::filesystem::rename(journal, backup);
  std::filesystem::create_directory(journal);

  EXPECT_THROW(recovery->CommitRating({1, 4}, [&] { live->ReplayRecoveryRating({1, 4}); }),
               std::runtime_error);
  EXPECT_EQ(live->GetStorage()->GetImageStore().GetImageById(1)->exif_display_.rating_, 4);
  bool later_ran = false;
  EXPECT_THROW(recovery->CommitRating({2, 5}, [&] { later_ran = true; }), std::runtime_error);
  EXPECT_FALSE(later_ran);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  const auto failed = writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace);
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

TEST_F(ProjectPackageBackendTest, ReplaceBeforePublicationRecordUpdateReplaysOnlyTheSuffix) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());

  ASSERT_NO_FATAL_FAILURE(TerminateRecoveryProcess(root, package, QStringLiteral("replace")));

  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  ASSERT_TRUE(entries.front().prepared);
  ASSERT_TRUE(entries.front().published);
  EXPECT_NE(entries.front().prepared->checksum, entries.front().published->checksum);
  auto source = ProjectRecoveryStore::Open(root, entries.front());
  uint64_t verified = 0;
  ASSERT_TRUE(project_pack::VerifyPackedProject(package, &verified, nullptr));
  const auto input = source->SelectInput(verified);
  EXPECT_FALSE(input.conflicts);
  ASSERT_EQ(input.offset, entries.front().prepared->offset);
  std::vector<ProjectRatingRecoveryRecord> suffix;
  source->Replay(input.offset, [&](ProjectRatingRecoveryRecord record) { suffix.push_back(record); });
  ASSERT_EQ(suffix.size(), 1u);
  EXPECT_EQ(suffix.front().image_id, 2u);
  EXPECT_EQ(suffix.front().rating, 5);
  source.reset();

  const auto workspace = root_ / "reopened";
  std::filesystem::create_directory(workspace);
  const auto opened = OpenProjectWithRecovery(root, package, workspace, QStringLiteral("reopened"));
  ASSERT_TRUE(opened.project);
  auto& images = opened.project->GetStorage()->GetImageStore();
  EXPECT_EQ(images.GetImageById(1)->exif_display_.rating_, 3);
  EXPECT_EQ(images.GetImageById(2)->exif_display_.rating_, 5);
}

TEST_F(ProjectPackageBackendTest, PreparedPackageBeforeReplaceKeepsPublishedOffset) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto live = RecoveryFixture(root_);
  ProjectPackageWriter writer(live, live->GetMetaPath(), package, std::make_shared<std::mutex>());
  ASSERT_TRUE(writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace).succeeded());
  const auto before = ReadAll(package);

  ASSERT_NO_FATAL_FAILURE(TerminateRecoveryProcess(root, package, QStringLiteral("prepare")));
  EXPECT_EQ(ReadAll(package), before);
  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  ASSERT_TRUE(entries.front().prepared);
  ASSERT_TRUE(entries.front().published);
  auto source = ProjectRecoveryStore::Open(root, entries.front());
  const auto input = source->SelectInput(entries.front().published->checksum);
  EXPECT_EQ(input.offset, 0u);
  std::vector<ProjectRatingRecoveryRecord> records;
  source->Replay(input.offset, [&](ProjectRatingRecoveryRecord record) { records.push_back(record); });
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

TEST_F(ProjectPackageBackendTest, CorruptCompleteJournalRecordKeepsEarlierRecoveryFiles) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto live = RecoveryFixture(root_);
  const auto journal = [&] {
    auto recovery = ProjectRecoveryStore::Create(root, package, live->GetProjectUUID());
    recovery->CommitRating({1, 2}, [&] { live->ReplayRecoveryRating({1, 2}); });
    recovery->CommitRating({2, 3}, [&] { live->ReplayRecoveryRating({2, 3}); });
    return recovery->journal_path();
  }();
  {
    std::fstream file(journal, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(file);
    file.seekp(-1, std::ios::end);
    file.put('\x04');
    ASSERT_TRUE(file);
  }
  const auto before = ReadAll(journal);
  const auto entries = ProjectRecoveryStore::Discover(root, package);
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_THROW((void)ProjectRecoveryStore::Open(root, entries.front()), std::runtime_error);
  EXPECT_EQ(ReadAll(journal), before);
  EXPECT_TRUE(std::filesystem::exists(entries.front().directory / "session.json"));
}

TEST_F(ProjectPackageBackendTest, CommittedRatingSurvivesProcessTermination) {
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
  EXPECT_EQ(image->color_labels_, ColorLabelBit(ColorLabel::kBlue));
  EXPECT_TRUE(image->delete_mark_);
  const auto caption = storage.GetAiStore().GetActiveUnderstanding(1);
  const auto reason = storage.GetAiStore().GetActiveRating(1);
  ASSERT_TRUE(caption);
  ASSERT_TRUE(reason);
  EXPECT_EQ(caption->caption_, "Evening on the coast");
  EXPECT_EQ(reason->reasons_, "Sharp and well exposed");
}

TEST_F(ProjectPackageBackendTest, ReplayedFolderLinkHasTheSameElementId) {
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

TEST_F(ProjectPackageBackendTest, ReplayOfRemovalDoesNotTouchSourceFiles) {
  QTemporaryDir recovery_directory(QDir::tempPath() + QStringLiteral("/rec-XXXXXX"));
  ASSERT_TRUE(recovery_directory.isValid());
  const auto root = std::filesystem::path(recovery_directory.path().toStdWString());
  const auto package = root_ / "project.alcd";
  const auto source = root_ / "one.jpg";
  WriteText(source, "source file bytes");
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

TEST_F(ProjectPackageBackendTest, WriterReportsEachPublicationAndCanRetryAfterLockFailure) {
  const auto metadata = root_ / "live.json";
  const auto package = root_ / "project.alcd";
  auto project = std::make_shared<ProjectService>(root_ / "live.db", metadata,
                                                  ProjectOpenMode::kCreateNew);
  ProjectPackageWriter writer(project, metadata, package, std::make_shared<std::mutex>());
  using Publication = ProjectPackageWriter::Publication;
  ASSERT_TRUE(writer.SaveAndWait(Publication::kReplace).succeeded());
  const auto before = ReadAll(package);
  ASSERT_FALSE(before.empty());

  QString error;
  auto write_lock = project_pack::LockPackedProjectWrite(package, &error);
  ASSERT_TRUE(write_lock) << error.toStdString();

  std::promise<void> prepare_entered;
  std::promise<void> allow_capture;
  std::promise<ProjectSaveResult> first_result;
  std::promise<ProjectSaveResult> second_result;
  std::promise<void> allow_retry;
  auto first = first_result.get_future();
  auto second = second_result.get_future();
  writer.RequestSave(Publication::kReplace, [&] {
    prepare_entered.set_value();
    allow_capture.get_future().wait();
  }, [&](ProjectSaveResult result) { first_result.set_value(std::move(result)); });
  prepare_entered.get_future().wait();
  writer.RequestSave(Publication::kReplace, [&] { allow_retry.get_future().wait(); },
                     [&](ProjectSaveResult result) {
                       second_result.set_value(std::move(result));
                     });
  EXPECT_EQ(second.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  EXPECT_EQ(ReadAll(package), before);
  allow_capture.set_value();

  const auto failed = first.get();
  EXPECT_EQ(failed.step, ProjectSaveStep::kPublish);
  EXPECT_FALSE(failed.error.isEmpty());
  EXPECT_EQ(ReadAll(package), before);
  write_lock.reset();
  allow_retry.set_value();
  const auto saved = second.get();
  ASSERT_TRUE(saved.succeeded()) << saved.error.toStdString();
  writer.Stop();

  const auto reopen = root_ / "reopen";
  ASSERT_TRUE(std::filesystem::create_directory(reopen));
  std::filesystem::path db;
  std::filesystem::path meta;
  ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(package, reopen, QStringLiteral("reopened"),
                                                     &db, &meta, &error))
      << error.toStdString();
  ProjectService reopened(db, meta, ProjectOpenMode::kLoadExisting);
  EXPECT_EQ(reopened.GetProjectUUID(), project->GetProjectUUID());
}

// ── Streaming of large payloads ─────────────────────────────────────────────

/// A database payload past 2 GiB (the old open limit) packs and unpacks byte for byte, and the
/// copy goes through fixed chunks: the process peak memory stays below half the payload size.
TEST_F(ProjectPackageBackendTest, DatabaseLargerThan2GiBRoundTripsWithBoundedMemory) {
  const uint64_t db_size = 2 * kGiB + 3 * kMiB + 7;
  // The package and the unpacked database are written in full (only the source is sparse).
  const auto     space   = std::filesystem::space(root_);
  if (space.available < 2 * db_size + kGiB) {
    GTEST_SKIP() << "Needs " << (2 * db_size + kGiB) / kMiB << " MiB free in " << root_ << ", has "
                 << space.available / kMiB << " MiB.";
  }

  const auto meta_path = root_ / "large.json";
  const auto db_path   = root_ / "large.db";
  WriteText(meta_path, CurrentMetadataJson());
  ASSERT_TRUE(CreateSparseFile(db_path, db_size));
  // Markers at the start, just past 2 GiB, and at the end; the rest of the file reads as zero.
  WriteBytesAt(db_path, 0, "head-marker");
  WriteBytesAt(db_path, 2 * kGiB + 1, "past-2GiB-marker");
  WriteBytesAt(db_path, db_size - 10, "end-marker");

  const auto packed_path = root_ / "large.alcd";
  QString    error;
  ASSERT_TRUE(project_pack::WritePackedProject(packed_path, meta_path, db_path, &error))
      << error.toStdString();
  EXPECT_EQ(
      std::filesystem::file_size(packed_path),
      project_pack::kPackedProjectHeaderBytes + std::filesystem::file_size(meta_path) + db_size);
  EXPECT_FALSE(std::filesystem::exists(root_ / "large.alcd.tmp"));
  std::error_code ec;
  std::filesystem::remove(db_path, ec);

  const auto            workspace = root_ / "workspace";
  std::filesystem::path unpacked_db;
  std::filesystem::path unpacked_meta;
  ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(packed_path, workspace, "large", &unpacked_db,
                                                     &unpacked_meta, &error))
      << error.toStdString();
  EXPECT_EQ(std::filesystem::file_size(unpacked_db), db_size);
  EXPECT_EQ(ReadBytesAt(unpacked_db, 0, 11), "head-marker");
  EXPECT_EQ(ReadBytesAt(unpacked_db, 2 * kGiB + 1, 16), "past-2GiB-marker");
  EXPECT_EQ(ReadBytesAt(unpacked_db, db_size - 10, 10), "end-marker");
  EXPECT_EQ(ReadBytesAt(unpacked_db, kGiB, 4), std::string(4, '\0'));

  const uint64_t peak = PeakProcessMemoryBytes();
  EXPECT_GT(peak, 0U);
  EXPECT_LT(peak, db_size / 2) << "peak process memory " << peak / kMiB << " MiB";
}

// ── Header size check ───────────────────────────────────────────────────────

/// The header sizes must add up to the file size. A trailing byte, a database size one byte
/// too large, and a size that would need more memory than exists are rejected without a
/// database file left behind.
TEST_F(ProjectPackageBackendTest, HeaderSizesThatDoNotAddUpToTheFileSizeAreRejected) {
  const std::string meta            = CurrentMetadataJson();
  const std::string db              = "database payload";
  const std::string package         = BuildPackageBytes(meta, db);
  const auto        db_out          = root_ / "out.db";

  auto              expect_rejected = [&](const std::string& bytes, const char* expected_error) {
    const auto packed_path = root_ / "case.alcd";
    WriteText(packed_path, bytes);
    std::string meta_out;
    QString     error;
    EXPECT_FALSE(project_pack::ReadPackedProject(packed_path, &meta_out, db_out, &error));
    EXPECT_EQ(error.toStdString(), expected_error);
    EXPECT_FALSE(std::filesystem::exists(db_out));
  };

  expect_rejected(package + "x", "Packed project contains unexpected trailing data.");

  auto with_db_size = [&](uint64_t db_size) {
    std::string bytes = package;
    std::string field;
    AppendU64Le(&field, db_size);
    bytes.replace(8 + 4 + 8, 8, field);
    return bytes;
  };
  expect_rejected(with_db_size(db.size() + 1), "Packed project header is corrupted.");
  expect_rejected(with_db_size(1ULL << 62), "Packed project header is corrupted.");
  expect_rejected(package.substr(0, package.size() - 1), "Packed project header is corrupted.");

  std::string meta_out;
  QString     error;
  const auto  packed_path = root_ / "valid.alcd";
  WriteText(packed_path, package);
  ASSERT_TRUE(project_pack::ReadPackedProject(packed_path, &meta_out, db_out, &error))
      << error.toStdString();
  EXPECT_EQ(meta_out, meta);
  EXPECT_EQ(ReadAll(db_out), db);
}

// ── Byte layout of existing packages ────────────────────────────────────────

/// A package of the current version laid out as before #709 (one-shot checksum over the
/// concatenated bytes) opens, and the streaming writer produces the same bytes.
TEST_F(ProjectPackageBackendTest, PackageInTheExistingByteLayoutOpensAndWriterMatchesIt) {
  const std::string meta = CurrentMetadataJson();
  std::string       db(3 * kMiB + 123, '\0');
  for (size_t i = 0; i < db.size(); ++i) {
    db[i] = static_cast<char>((i * 131U) & 0xFFU);
  }
  const std::string expected_package = BuildPackageBytes(meta, db);

  const auto        old_package      = root_ / "old.alcd";
  WriteText(old_package, expected_package);
  const auto            workspace = root_ / "workspace";
  std::filesystem::path unpacked_db;
  std::filesystem::path unpacked_meta;
  QString               error;
  ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(old_package, workspace, "old", &unpacked_db,
                                                     &unpacked_meta, &error))
      << error.toStdString();
  EXPECT_EQ(ReadAll(unpacked_db), db);

  const auto meta_path = root_ / "new.json";
  const auto db_path   = root_ / "new.db";
  WriteText(meta_path, meta);
  WriteText(db_path, db);
  const auto new_package = root_ / "new.alcd";
  ASSERT_TRUE(project_pack::WritePackedProject(new_package, meta_path, db_path, &error))
      << error.toStdString();
  EXPECT_EQ(ReadAll(new_package), expected_package);
}

/// A save whose database file cannot be read leaves no `.alcd.tmp` and keeps the previous
/// package.
TEST_F(ProjectPackageBackendTest, FailedWriteRemovesTempFileAndKeepsPackage) {
  const auto meta_path   = root_ / "p.json";
  const auto packed_path = root_ / "p.alcd";
  WriteText(meta_path, CurrentMetadataJson());
  WriteText(packed_path, "previous package");

  QString error;
  EXPECT_FALSE(
      project_pack::WritePackedProject(packed_path, meta_path, root_ / "missing.db", &error));
  EXPECT_FALSE(error.isEmpty());
  EXPECT_FALSE(std::filesystem::exists(root_ / "p.alcd.tmp"));
  EXPECT_EQ(ReadAll(packed_path), "previous package");
}

// ── Project temp sweep ──────────────────────────────────────────────────────

/// The sweep keeps a workspace whose owner lock is held and every entry modified after the
/// process started, and removes workspaces without a holder and stale DB snapshots.
TEST_F(ProjectPackageBackendTest, SweepRemovesOnlyAbandonedWorkspacesAndSnapshots) {
  const auto held = root_ / "runtime_held_1_1";
  std::filesystem::create_directories(held / "editor-journal");
  WriteText(held / "held.db", "db");
  project_pack::ProjectWorkspaceLock held_lock;
  QString                            error;
  ASSERT_TRUE(held_lock.Acquire(held, &error)) << error.toStdString();
  ASSERT_TRUE(held_lock.held());

  const auto released = root_ / "runtime_released_1_2";
  std::filesystem::create_directories(released / "editor-journal");
  WriteText(released / "released.db", "db");
  {
    project_pack::ProjectWorkspaceLock released_lock;
    ASSERT_TRUE(released_lock.Acquire(released, &error)) << error.toStdString();
  }

  // A workspace of an Alcedo version without owner locks.
  const auto unlocked = root_ / "runtime_unlocked_1_3";
  std::filesystem::create_directories(unlocked / "editor-journal");
  WriteText(unlocked / "unlocked.json", "{}");

  // Created after the process started, as a workspace before its lock exists.
  const auto recent = root_ / "runtime_recent_1_4";
  std::filesystem::create_directories(recent);

  const auto snapshot     = root_ / "pack_snapshot_1_5.db";
  const auto snapshot_wal = root_ / "pack_snapshot_1_5.db.wal";
  WriteText(snapshot, "snapshot");
  WriteText(snapshot_wal, "wal");
  const auto recent_snapshot = root_ / "pack_snapshot_1_6.db";
  WriteText(recent_snapshot, "snapshot");
  const auto unrelated = root_ / "unrelated.db";
  WriteText(unrelated, "other");

  for (const auto& path : {held, released, unlocked, snapshot, snapshot_wal, unrelated}) {
    SetModifiedHoursAgo(path, 1);
  }

#ifdef _WIN32
  // A workspace without a lock whose database is open stays. On macOS the check reads the
  // fcntl locks of other processes only, so this process cannot stand in for the holder there.
  const auto open_unlocked = root_ / "runtime_open_unlocked_1_7";
  std::filesystem::create_directories(open_unlocked);
  WriteText(open_unlocked / "open.db", "db");
  std::ifstream open_db(open_unlocked / "open.db", std::ios::binary);
  ASSERT_TRUE(open_db.is_open());
  SetModifiedHoursAgo(open_unlocked, 1);
#endif

  project_pack::RemoveAbandonedProjectTempFiles(root_);

  EXPECT_TRUE(std::filesystem::exists(held / "held.db"));
  EXPECT_TRUE(std::filesystem::exists(held / project_pack::kProjectWorkspaceLockFileName));
  EXPECT_FALSE(std::filesystem::exists(released));
  EXPECT_FALSE(std::filesystem::exists(unlocked));
  EXPECT_TRUE(std::filesystem::exists(recent));
  EXPECT_FALSE(std::filesystem::exists(snapshot));
  EXPECT_FALSE(std::filesystem::exists(snapshot_wal));
  EXPECT_TRUE(std::filesystem::exists(recent_snapshot));
  EXPECT_TRUE(std::filesystem::exists(unrelated));
#ifdef _WIN32
  EXPECT_TRUE(std::filesystem::exists(open_unlocked / "open.db"));
  open_db.close();
#endif

  // Once its holder releases the lock, the next sweep removes the workspace.
  held_lock.Release();
  SetModifiedHoursAgo(held, 1);
  project_pack::RemoveAbandonedProjectTempFiles(root_);
  EXPECT_FALSE(std::filesystem::exists(held));
}

TEST_F(ProjectPackageBackendTest, WorkspaceSweepKeepsTheSnapshotOfAnActivePublication) {
  const auto workspace = root_ / "runtime_active_package";
  const auto abandoned = root_ / "pack_snapshot_1_2.db";
  std::filesystem::create_directory(workspace);
  WriteText(abandoned, "abandoned");
  SetModifiedHoursAgo(abandoned, 1);
  project_pack::ProjectWorkspaceLock owner_lock;
  QString error;
  ASSERT_TRUE(owner_lock.Acquire(workspace, &error)) << error.toStdString();
  auto project = RecoveryFixture(workspace);
  const auto package = root_ / "active.alcd";
  std::filesystem::path staged_database;
  ProjectPackageWriter writer(
      project, project->GetMetaPath(), package, std::make_shared<std::mutex>(), {},
      [&](ProjectSaveStep step) {
        if (step != ProjectSaveStep::kPublish) {
          return;
        }
        for (const auto& entry : std::filesystem::directory_iterator(workspace)) {
          if (entry.is_directory() && entry.path().filename().wstring().starts_with(L"package-save-")) {
            staged_database = entry.path() / "project.db";
            break;
          }
        }
        ASSERT_TRUE(std::filesystem::exists(staged_database));
        SetModifiedHoursAgo(workspace, 1);
        project_pack::RemoveAbandonedProjectTempFiles(root_);
        EXPECT_TRUE(std::filesystem::exists(staged_database));
        EXPECT_FALSE(std::filesystem::exists(abandoned));
      });
  const auto result = writer.SaveAndWait(ProjectPackageWriter::Publication::kReplace);
  ASSERT_TRUE(result.succeeded()) << result.error.toStdString();
  EXPECT_TRUE(std::filesystem::exists(package));
  EXPECT_FALSE(staged_database.empty());
  EXPECT_FALSE(std::filesystem::exists(staged_database));
}

/// CreateProjectWorkspace returns the workspace with its owner lock held.
TEST_F(ProjectPackageBackendTest, CreatedWorkspaceHoldsItsOwnerLock) {
  std::filesystem::path              workspace;
  project_pack::ProjectWorkspaceLock lock;
  QString                            error;
  ASSERT_TRUE(project_pack::CreateProjectWorkspace("owner_lock_test", &workspace, &lock, &error))
      << error.toStdString();
  EXPECT_TRUE(lock.held());
  EXPECT_EQ(workspace.parent_path(), project_pack::ProjectTempRoot());
  EXPECT_TRUE(std::filesystem::exists(workspace / project_pack::kProjectWorkspaceLockFileName));

  // A second holder cannot take the lock while the first one holds it.
  project_pack::ProjectWorkspaceLock second;
  EXPECT_FALSE(second.Acquire(workspace, &error));

  lock.Release();
  std::error_code ec;
  std::filesystem::remove_all(workspace, ec);
  EXPECT_FALSE(ec) << ec.message();
}

// ── DB snapshot failure ─────────────────────────────────────────────────────

auto RunSql(const std::shared_ptr<ProjectService>& project, const std::string& sql) -> bool {
  auto&         db_ctrl = StorageTestAccess::GetDatabase(*project->GetStorage());
  auto          guard   = db_ctrl.GetConnectionGuard();
  auto          lock    = guard.Lock();
  duckdb_result result;
  const bool    ok = duckdb_query(guard.conn_, sql.c_str(), &result) == DuckDBSuccess;
  duckdb_destroy_result(&result);
  return ok;
}

auto CountAttachedSnapshots(const std::shared_ptr<ProjectService>& project) -> int64_t {
  auto&         db_ctrl = StorageTestAccess::GetDatabase(*project->GetStorage());
  auto          guard   = db_ctrl.GetConnectionGuard();
  auto          lock    = guard.Lock();
  duckdb_result result;
  if (duckdb_query(guard.conn_,
                   "SELECT COUNT(*) FROM duckdb_databases() WHERE database_name = "
                   "'pack_snapshot';",
                   &result) != DuckDBSuccess) {
    duckdb_destroy_result(&result);
    return -1;
  }
  const int64_t count = duckdb_value_int64(&result, 0, 0);
  duckdb_destroy_result(&result);
  return count;
}

/// A snapshot write that fails after the ATTACH (as on a full temp drive) detaches the snapshot
/// and removes its database file, so the next snapshot on the same connection succeeds.
TEST_F(ProjectPackageBackendTest, FailedSnapshotWriteDetachesSoNextSnapshotSucceeds) {
  const auto db_path   = root_ / "snapshot_failure.db";
  const auto meta_path = root_ / "snapshot_failure.json";
  {
    auto project =
        std::make_shared<ProjectService>(db_path, meta_path, ProjectOpenMode::kCreateNew);
    project->SaveProject(meta_path);
  }
  auto project =
      std::make_shared<ProjectService>(db_path, meta_path, ProjectOpenMode::kLoadExisting);

  // A non-empty directory where the snapshot WAL must go: the ATTACH succeeds, the first
  // write of the snapshot fails, and the snapshot cannot remove the directory.
  const auto snapshot_path = root_ / "pack_snapshot_failure.db";
  auto       wal_path      = snapshot_path;
  wal_path += ".wal";
  std::filesystem::create_directories(wal_path);
  WriteText(wal_path / "keep", "x");

  QString error;
  EXPECT_FALSE(project_pack::CreateLiveDbSnapshot(project, snapshot_path, &error));
  EXPECT_FALSE(error.isEmpty());
  EXPECT_EQ(CountAttachedSnapshots(project), 0) << error.toStdString();
  EXPECT_FALSE(std::filesystem::exists(snapshot_path)) << error.toStdString();

  std::filesystem::remove_all(wal_path);
  error.clear();
  EXPECT_TRUE(project_pack::CreateLiveDbSnapshot(project, snapshot_path, &error))
      << error.toStdString();
  EXPECT_EQ(CountAttachedSnapshots(project), 0);
  EXPECT_TRUE(std::filesystem::exists(snapshot_path));
  project.reset();
}

}  // namespace
}  // namespace alcedo

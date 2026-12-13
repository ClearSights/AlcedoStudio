//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_package_writer.hpp"

#include <gtest/gtest.h>

#include <QLockFile>
#include <QTemporaryDir>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include "app/project_package_backend.hpp"
#include "app/project_recovery_open.hpp"
#include "app/project_service.hpp"
#include "app/sleeve_service.hpp"
#include "storage/store/sleeve/element_store.hpp"
#include "support/test_temp_directory.hpp"

namespace alcedo {
namespace {

using namespace std::chrono_literals;
using Publication           = ProjectPackageWriter::Publication;
constexpr auto kSaveTimeout = 15s;

auto           PackageBytes(const std::filesystem::path& path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class ProjectPackageWriterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    project_ = std::make_shared<ProjectService>(dir_ / "working.db", metadata_,
                                                ProjectOpenMode::kCreateNew);
    writer_  = std::make_unique<ProjectPackageWriter>(project_, metadata_, package_,
                                                      std::make_shared<std::mutex>());
  }

  /// Commit a folder directly to the working project without requesting publication.
  auto AddFolder(const wchar_t* name) -> sl_element_id_t {
    auto [folder, sync] = project_->GetSleeveService()->CreateFolder(L"/", name);
    if (!folder || !sync.success_) {
      throw std::runtime_error("The test could not write a folder to the working database.");
    }
    return folder->element_id_;
  }

  /// Open a new copy of the portable package to read its published contents.
  auto ReopenPackage(const std::filesystem::path& destination) -> std::unique_ptr<ProjectService> {
    std::filesystem::create_directory(destination);
    std::filesystem::path database;
    std::filesystem::path metadata;
    QString               error;
    if (!project_pack::UnpackProjectToWorkspace(package_, destination, QStringLiteral("reopened"),
                                                &database, &metadata, &error)) {
      ADD_FAILURE() << error.toStdString();
      return nullptr;
    }
    return std::make_unique<ProjectService>(database, metadata, ProjectOpenMode::kLoadExisting);
  }

  test::TestTempDirectory               dir_;
  const std::filesystem::path           metadata_ = dir_ / "working.json";
  const std::filesystem::path           package_  = dir_ / "project.alcd";
  std::shared_ptr<ProjectService>       project_;
  std::unique_ptr<ProjectPackageWriter> writer_;
};

TEST_F(ProjectPackageWriterTest, ConcurrentSaveRequestsPublishInSubmissionOrder) {
  const auto                      first_folder = AddFolder(L"First");

  std::promise<void>              first_preparing;
  auto                            first_started = first_preparing.get_future();
  std::promise<void>              release_first;
  auto                            allow_first = release_first.get_future();
  std::promise<void>              second_preparing;
  auto                            second_started = second_preparing.get_future();
  std::promise<void>              release_second;
  auto                            allow_second = release_second.get_future();
  std::promise<ProjectSaveResult> first_completion;
  auto                            first = first_completion.get_future();
  std::promise<ProjectSaveResult> second_completion;
  auto                            second = second_completion.get_future();

  writer_->RequestSave(
      Publication::kReplace,
      [&] {
        first_preparing.set_value();
        if (allow_first.wait_for(kSaveTimeout) != std::future_status::ready) {
          throw std::runtime_error("Timed out waiting to start the first capture.");
        }
      },
      [&](ProjectSaveResult result) { first_completion.set_value(std::move(result)); });
  if (first_started.wait_for(kSaveTimeout) != std::future_status::ready) {
    release_first.set_value();
    writer_->Stop();
    FAIL() << "The first request never reached the worker.";
  }
  sl_element_id_t second_folder = 0;
  writer_->RequestSave(
      Publication::kReplace,
      [&] {
        second_preparing.set_value();
        if (allow_second.wait_for(kSaveTimeout) != std::future_status::ready) {
          throw std::runtime_error("Timed out waiting to start the second capture.");
        }
        second_folder = AddFolder(L"Second");
      },
      [&](ProjectSaveResult result) { second_completion.set_value(std::move(result)); });

  EXPECT_EQ(second_started.wait_for(0s), std::future_status::timeout);
  EXPECT_FALSE(std::filesystem::exists(package_));
  release_first.set_value();
  if (second_started.wait_for(kSaveTimeout) != std::future_status::ready) {
    release_second.set_value();
    writer_->Stop();
    FAIL() << "The second request never reached the worker.";
  }
  EXPECT_EQ(first.wait_for(0s), std::future_status::ready);
  EXPECT_EQ(second.wait_for(0s), std::future_status::timeout);
  const auto first_bytes = PackageBytes(package_);
  EXPECT_FALSE(first_bytes.empty());
  release_second.set_value();

  // Drain work before any assertion can release the objects captured by the worker.
  writer_->Stop();
  ASSERT_EQ(first.wait_for(0s), std::future_status::ready);
  ASSERT_EQ(second.wait_for(0s), std::future_status::ready);
  const auto first_result  = first.get();
  const auto second_result = second.get();
  EXPECT_TRUE(first_result.succeeded()) << first_result.error.toStdString();
  EXPECT_TRUE(second_result.succeeded()) << second_result.error.toStdString();
  EXPECT_NE(PackageBytes(package_), first_bytes);

  auto reopened = ReopenPackage(dir_ / "reopen");
  ASSERT_TRUE(reopened);
  EXPECT_EQ(reopened->GetProjectUUID(), project_->GetProjectUUID());
  auto& elements = reopened->GetStorage()->GetElementStore();
  EXPECT_TRUE(elements.GetElementById(first_folder));
  ASSERT_NE(second_folder, 0u);
  EXPECT_TRUE(elements.GetElementById(second_folder));
}

TEST_F(ProjectPackageWriterTest, FailedPublicationPreservesPackageAndAllowsRetry) {
  ASSERT_TRUE(writer_->SaveAndWait(Publication::kReplace).succeeded());
  const auto original = PackageBytes(package_);
  ASSERT_FALSE(original.empty());
  const auto folder = AddFolder(L"Unsaved");
  QString    error;
  auto       lock = project_pack::LockPackedProjectWrite(package_, &error);
  ASSERT_TRUE(lock) << error.toStdString();

  const auto failed = writer_->SaveAndWait(Publication::kReplace);
  EXPECT_EQ(failed.step, ProjectSaveStep::kPublish);
  EXPECT_FALSE(failed.error.isEmpty());
  EXPECT_EQ(PackageBytes(package_), original);
  EXPECT_TRUE(project_->GetStorage()->GetElementStore().GetElementById(folder));

  lock.reset();
  const auto retry = writer_->SaveAndWait(Publication::kReplace);
  ASSERT_TRUE(retry.succeeded()) << retry.error.toStdString();
  auto reopened = ReopenPackage(dir_ / "reopen");
  ASSERT_TRUE(reopened);
  EXPECT_TRUE(reopened->GetStorage()->GetElementStore().GetElementById(folder));
}

class TimedProjectPackageWriterTest : public ProjectPackageWriterTest {
 protected:
  void SetUp() override {
    ProjectPackageWriterTest::SetUp();
    ASSERT_TRUE(recovery_dir_.isValid());
    const auto root = std::filesystem::path(recovery_dir_.path().toStdWString());
    project_->SetRecoveryStore(
        ProjectRecoveryStore::Create(root, package_, project_->GetProjectUUID()));
    for (image_id_t id = 1; id <= 6; ++id) {
      const auto name = std::to_wstring(id) + L".jpg";
      project_->GetStorage()->GetImageStore().AddImage(
          std::make_shared<Image>(id, dir_ / name, name, ImageType::JPEG));
      const auto file = project_->GetSleeveService()->Write<void>(
          [&](FileSystem& fs) { fs.CreateFileInLibrary(name)->image_id_ = id; });
      ASSERT_TRUE(file.success_);
    }
    ASSERT_TRUE(writer_->SaveAndWait(Publication::kReplace).succeeded());
  }

  void TearDown() override { writer_->Stop(); }

  void StartTimedWriter(ProjectAutosaveTiming                timing       = {},
                        std::function<void(ProjectSaveStep)> observe_step = {}) {
    writer_->Stop();
    elapsed_ = 0;
    status_  = {};
    starts_.clear();
    ProjectPackageWriterOptions options{timing,
                                        [this] {
                                          std::lock_guard lock(observed_);
                                          ++clock_reads_;
                                          changed_.notify_all();
                                          return ProjectPackageWriterOptions::Clock::time_point(
                                              std::chrono::milliseconds(elapsed_));
                                        },
                                        std::move(observe_step)};
    writer_ = std::make_unique<ProjectPackageWriter>(
        project_, metadata_, package_, std::make_shared<std::mutex>(), std::move(options));
    writer_->EnableAutosave([this](const ProjectAutosaveStatus& status) {
      std::lock_guard lock(observed_);
      if (status.state == ProjectAutosaveState::kSaving) {
        starts_.push_back(elapsed_);
      }
      status_ = status;
      changed_.notify_all();
    });
  }

  // Ensure the worker inspected the new time before queuing an immediate no-op behind it.
  void Advance(std::chrono::milliseconds delta, bool await_decision = true) {
    std::unique_lock lock(observed_);
    const auto       previous_read = clock_reads_;
    elapsed_ += delta.count();
    lock.unlock();
    writer_->NotifyClockAdvanced();
    if (await_decision) {
      lock.lock();
      ASSERT_TRUE(
          changed_.wait_for(lock, kSaveTimeout, [&] { return clock_reads_ > previous_read; }));
      lock.unlock();
      ASSERT_TRUE(writer_->SaveAndWait(Publication::kSkip).succeeded());
    }
  }

  void Rate(image_id_t id, int rating) { project_->CommitLibraryRating(id, id, rating); }
  auto Starts() -> std::vector<std::int64_t> {
    std::lock_guard lock(observed_);
    return starts_;
  }
  auto WaitFor(ProjectAutosaveState state) -> bool {
    std::unique_lock lock(observed_);
    return changed_.wait_for(lock, kSaveTimeout, [&] { return status_.state == state; });
  }

  QTemporaryDir             recovery_dir_;
  std::mutex                observed_;
  std::condition_variable   changed_;
  std::int64_t              elapsed_     = 0;
  std::uint64_t             clock_reads_ = 0;
  std::vector<std::int64_t> starts_;
  ProjectAutosaveStatus     status_;
};

TEST_F(TimedProjectPackageWriterTest, LaterEditRestartsQuietButKeepsMaximumDeadline) {
  StartTimedWriter();
  Rate(1, 1);
  for (int i = 1; i <= 9; ++i) {
    ASSERT_NO_FATAL_FAILURE(Advance(1500ms));
    EXPECT_TRUE(Starts().empty());
    Rate(1, i % 5 + 1);
  }
  ASSERT_NO_FATAL_FAILURE(Advance(1499ms));
  EXPECT_TRUE(Starts().empty());
  ASSERT_NO_FATAL_FAILURE(Advance(1ms));
  EXPECT_EQ(Starts(), (std::vector<std::int64_t>{15000}));

  Rate(2, 2);
  ASSERT_NO_FATAL_FAILURE(Advance(1s));
  Rate(2, 3);
  ASSERT_NO_FATAL_FAILURE(Advance(1999ms));
  EXPECT_EQ(Starts().size(), 1u);
  ASSERT_NO_FATAL_FAILURE(Advance(1ms));
  EXPECT_EQ(Starts(), (std::vector<std::int64_t>{15000, 18000}));
}

TEST_F(TimedProjectPackageWriterTest, LightroomImportWaitsForExplicitPublication) {
  StartTimedWriter();
  writer_->SetLightroomImportAwaitingSave(true);
  Rate(1, 4);
  Advance(20s, false);
  ASSERT_TRUE(writer_->SaveAndWait(Publication::kSkip).succeeded());
  {
    std::unique_lock lock(observed_);
    EXPECT_FALSE(changed_.wait_for(lock, 100ms, [&] { return !starts_.empty(); }));
  }

  ASSERT_TRUE(writer_->SaveAndWait(Publication::kReplace).succeeded());
  EXPECT_EQ(Starts(), (std::vector<std::int64_t>{20000}));
  writer_->SetLightroomImportAwaitingSave(false);
  Rate(2, 5);
  ASSERT_NO_FATAL_FAILURE(Advance(2s));
  EXPECT_EQ(Starts(), (std::vector<std::int64_t>{20000, 22000}));
}

TEST_F(TimedProjectPackageWriterTest, OverdueGroupStartsAfterActivePublication) {
  for (const auto hold_at : {ProjectSaveStep::kPrepare, ProjectSaveStep::kPublish}) {
    SCOPED_TRACE(static_cast<int>(hold_at));
    struct PublicationHold {
      std::promise<void> first;
      std::promise<void> second;
      std::promise<void> release_first;
      std::promise<void> release_second;
      std::size_t        starts = 0;
    };
    auto hold           = std::make_shared<PublicationHold>();
    auto opened_first   = hold->first.get_future();
    auto opened_second  = hold->second.get_future();
    auto release_first  = hold->release_first.get_future().share();
    auto release_second = hold->release_second.get_future().share();
    StartTimedWriter({}, [hold, hold_at, release_first, release_second](auto step) {
      if (step == hold_at && hold->starts++ == 0) {
        hold->first.set_value();
        if (release_first.wait_for(kSaveTimeout) != std::future_status::ready) {
          throw std::runtime_error("The first publication did not resume.");
        }
      } else if (step == ProjectSaveStep::kPrepare && hold->starts > 0) {
        hold->second.set_value();
        if (release_second.wait_for(kSaveTimeout) != std::future_status::ready) {
          throw std::runtime_error("The second publication did not resume.");
        }
      }
    });
    const int initial = hold_at == ProjectSaveStep::kPrepare ? 1 : 3;
    Rate(1, initial);
    ASSERT_NO_FATAL_FAILURE(Advance(2s, false));
    ASSERT_EQ(opened_first.wait_for(kSaveTimeout), std::future_status::ready);
    Rate(1, initial + 1);
    ASSERT_NO_FATAL_FAILURE(Advance(3s, false));
    hold->release_first.set_value();
    ASSERT_EQ(opened_second.wait_for(kSaveTimeout), std::future_status::ready);
    const auto before_second = ReopenPackage(dir_ / ("first-" + std::to_string(initial)));
    hold->release_second.set_value();
    ASSERT_TRUE(before_second);
    const int first_rating = hold_at == ProjectSaveStep::kPrepare ? initial + 1 : initial;
    EXPECT_EQ(before_second->GetStorage()->GetImageStore().GetImageById(1)->exif_display_.rating_,
              first_rating);
    ASSERT_TRUE(WaitFor(ProjectAutosaveState::kIdle));
    EXPECT_EQ(Starts(), (std::vector<std::int64_t>{2000, 5000}));
    const auto after_second = ReopenPackage(dir_ / ("second-" + std::to_string(initial)));
    ASSERT_TRUE(after_second);
    EXPECT_EQ(after_second->GetStorage()->GetImageStore().GetImageById(1)->exif_display_.rating_,
              initial + 1);
  }
}

TEST_F(TimedProjectPackageWriterTest, FailedTimedSaveSuspendsAttemptsUntilRetry) {
  const auto original = PackageBytes(package_);
  StartTimedWriter({}, [fail = true](auto step) mutable {
    if (step == ProjectSaveStep::kPublish && std::exchange(fail, false)) {
      throw std::runtime_error("Publication was interrupted.");
    }
  });
  Rate(1, 4);
  ASSERT_NO_FATAL_FAILURE(Advance(2s));
  ASSERT_TRUE(WaitFor(ProjectAutosaveState::kFailed));
  Rate(2, 5);
  Advance(20s, false);
  ASSERT_TRUE(writer_->SaveAndWait(Publication::kSkip).succeeded());
  EXPECT_EQ(Starts().size(), 1u);
  EXPECT_EQ(PackageBytes(package_), original);
  ASSERT_TRUE(writer_->SaveAndWait(Publication::kReplace).succeeded());
  ASSERT_TRUE(WaitFor(ProjectAutosaveState::kIdle));
  const auto recovered = ReopenPackage(dir_ / "retried");
  ASSERT_TRUE(recovered);
  auto& images = recovered->GetStorage()->GetImageStore();
  EXPECT_EQ(images.GetImageById(1)->exif_display_.rating_, 4);
  EXPECT_EQ(images.GetImageById(2)->exif_display_.rating_, 5);
}

TEST_F(TimedProjectPackageWriterTest, PacedRatingsPublishFewerPackagesAndReopenWithAllRatings) {
  std::vector<std::size_t> publications;
  for (int pass = 1; pass <= 2; ++pass) {
    const ProjectAutosaveTiming timing =
        pass == 1 ? ProjectAutosaveTiming{400ms, 3s} : ProjectAutosaveTiming{};
    StartTimedWriter(timing);
    for (image_id_t id = 1; id <= 6; ++id) {
      Rate(id, pass);
      ASSERT_NO_FATAL_FAILURE(Advance(1s));
    }
    if (pass == 2) {
      ASSERT_NO_FATAL_FAILURE(Advance(1s));
    }
    ASSERT_TRUE(WaitFor(ProjectAutosaveState::kIdle));
    publications.push_back(Starts().size());
    const auto saved = ReopenPackage(dir_ / ("pace-" + std::to_string(pass)));
    ASSERT_TRUE(saved);
    auto& images = saved->GetStorage()->GetImageStore();
    for (image_id_t id = 1; id <= 6; ++id) {
      ASSERT_TRUE(images.GetImageById(id));
      EXPECT_EQ(images.GetImageById(id)->exif_display_.rating_, pass);
    }
  }
  EXPECT_EQ(publications, (std::vector<std::size_t>{6, 1}));
}

#ifdef _WIN32
TEST(ProjectAutosaveBenchmark, PacedCatalogRatingsPersistAtBothSchedules) {
  const auto* source = std::getenv("ALCEDO_AUTOSAVE_BENCHMARK_CATALOG");
  if (!source || !*source) {
    GTEST_SKIP() << "Set ALCEDO_AUTOSAVE_BENCHMARK_CATALOG to a packed catalog copy.";
  }
  using Clock    = ProjectPackageWriterOptions::Clock;
  const auto p95 = [](std::vector<double> samples) {
    std::ranges::sort(samples);
    return samples[(samples.size() * 95 + 99) / 100 - 1];
  };
  const auto milliseconds = [](auto duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
  };
  constexpr std::array intervals{650ms, 1050ms, 900ms, 1050ms, 1350ms, 1050ms, 3100ms, 820ms};
  for (const ProjectAutosaveTiming timing :
       {ProjectAutosaveTiming{400ms, 3s}, ProjectAutosaveTiming{2s, 15s}}) {
    for (int trial = 1; trial <= 3; ++trial) {
      QTemporaryDir temp;
      ASSERT_TRUE(temp.isValid());
      const auto root      = std::filesystem::path(temp.path().toStdWString());
      const auto package   = root / "catalog.alcd";
      const auto workspace = root / "editing";
      ASSERT_TRUE(std::filesystem::copy_file(source, package));
      ASSERT_TRUE(std::filesystem::create_directory(workspace));
      const auto opened =
          OpenProjectWithRecovery(root / "recovery", package, workspace, QStringLiteral("editing"));
      ASSERT_TRUE(opened.project) << opened.recovery_error.toStdString();
      const auto  storage     = opened.project->GetStorage();
      const auto& elements    = storage->GetElementStore();
      const auto  photo_count = elements.CountFilesInFolder(0);
      const auto  files       = elements.ListFilesInFolderPage(0, 0, 30);
      ASSERT_EQ(files.size(), 30u);
      std::vector<int> ratings;
      for (const auto& file : files) {
        const auto image = storage->GetImageStore().GetImageById(file.image_id_);
        ASSERT_TRUE(image);
        ratings.push_back((image->exif_display_.rating_ + 1) % 6);
      }

      struct PublicationSample {
        Clock::time_point capture_start;
        Clock::time_point capture_end;
        Clock::time_point replaced;
      };
      std::mutex                     samples_mutex;
      std::condition_variable        changed;
      std::vector<PublicationSample> publications;
      bool                           idle = true;
      ProjectPackageWriterOptions    options;
      options.timing       = timing;
      options.observe_step = [&](ProjectSaveStep step) {
        std::lock_guard lock(samples_mutex);
        if (step == ProjectSaveStep::kCapture) {
          publications.push_back({Clock::now(), {}, {}});
        } else if (step == ProjectSaveStep::kMetadata) {
          publications.back().capture_end = Clock::now();
        } else if (step == ProjectSaveStep::kRecovery) {
          publications.back().replaced = Clock::now();
        }
      };
      ProjectPackageWriter writer(opened.project, opened.project->GetMetaPath(), package,
                                  std::make_shared<std::mutex>(), std::move(options));
      writer.EnableAutosave([&](const ProjectAutosaveStatus& status) {
        std::lock_guard lock(samples_mutex);
        idle = status.state == ProjectAutosaveState::kIdle;
        changed.notify_all();
      });

      IO_COUNTERS before{}, after{};
      ASSERT_TRUE(GetProcessIoCounters(GetCurrentProcess(), &before));
      std::vector<Clock::time_point> durable;
      std::vector<double>            acknowledgements;
      auto                           next = Clock::now();
      for (std::size_t i = 0; i < files.size(); ++i) {
        std::this_thread::sleep_until(next);
        const auto start = Clock::now();
        opened.project->CommitLibraryRating(files[i].file_id_, files[i].image_id_, ratings[i]);
        durable.push_back(Clock::now());
        acknowledgements.push_back(milliseconds(durable.back() - start));
        next += intervals[i % intervals.size()];
      }
      {
        std::unique_lock lock(samples_mutex);
        ASSERT_TRUE(changed.wait_for(lock, 60s, [&] { return idle; }));
      }
      ASSERT_TRUE(GetProcessIoCounters(GetCurrentProcess(), &after));
      const auto          timed_publications = publications.size();
      std::vector<double> capture_intervals, freshness;
      for (const auto& saved : publications) {
        ASSERT_GT(saved.replaced, saved.capture_end);
        capture_intervals.push_back(milliseconds(saved.capture_end - saved.capture_start));
      }
      for (const auto at : durable) {
        const auto saved = std::ranges::find_if(publications, [&](const PublicationSample& sample) {
          return sample.capture_end >= at;
        });
        ASSERT_NE(saved, publications.end());
        freshness.push_back(milliseconds(saved->replaced - at));
      }
      const auto readback = root / "readback";
      ASSERT_TRUE(std::filesystem::create_directory(readback));
      const auto saved =
          OpenProjectWithRecovery(root / "recovery", package, readback, QStringLiteral("readback"),
                                  {ProjectRecoveryOpenMode::kOpenSaved});
      ASSERT_TRUE(saved.project);
      for (std::size_t i = 0; i < files.size(); ++i) {
        const auto image =
            saved.project->GetStorage()->GetImageStore().GetImageById(files[i].image_id_);
        ASSERT_TRUE(image);
        EXPECT_EQ(image->exif_display_.rating_, ratings[i]);
      }
      const auto explicit_start = Clock::now();
      ASSERT_TRUE(writer.SaveAndWait(Publication::kReplace).succeeded());
      const auto explicit_ms = milliseconds(Clock::now() - explicit_start);
      std::cout << "Autosave trial " << trial << " photos=" << photo_count
                << " quiet_ms=" << timing.quiet.count() << " max_ms=" << timing.maximum.count()
                << " saves=" << timed_publications
                << " write_bytes=" << after.WriteTransferCount - before.WriteTransferCount
                << " ack_p95_ms=" << p95(acknowledgements)
                << " capture_p95_ms=" << p95(capture_intervals)
                << " freshness_p95_ms=" << p95(freshness) << " explicit_ms=" << explicit_ms << '\n';
    }
  }
}
#endif

}  // namespace
}  // namespace alcedo

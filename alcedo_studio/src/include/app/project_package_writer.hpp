//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QString>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "app/project_service.hpp"

namespace alcedo {

enum class ProjectSaveStep { kComplete, kPrepare, kCapture, kMetadata, kPublish, kRecovery };

struct ProjectSaveResult {
  ProjectSaveStep    step = ProjectSaveStep::kComplete;
  QString            error;
  std::exception_ptr package_conflict;
  std::optional<uint64_t> published_checksum;
  [[nodiscard]] auto succeeded() const -> bool { return step == ProjectSaveStep::kComplete; }
};

struct ProjectAutosaveTiming {
  std::chrono::milliseconds quiet{2000};
  std::chrono::milliseconds maximum{15000};
};

enum class ProjectAutosaveState { kIdle, kPending, kSaving, kFailed };

struct ProjectAutosaveStatus {
  ProjectAutosaveState state = ProjectAutosaveState::kIdle;
  QString              error;
  auto                 operator==(const ProjectAutosaveStatus&) const -> bool = default;
};

struct ProjectPackageWriterOptions {
  using Clock = std::chrono::steady_clock;
  ProjectAutosaveTiming                timing;
  std::function<Clock::time_point()>   now = Clock::now;
  /// Optional worker-side observer for measuring or controlling publication boundaries.
  std::function<void(ProjectSaveStep)> observe_step;
};

/// Serial publisher for one live project. The runtime owner retires it before releasing the
/// workspace. Immediate requests remain FIFO and take the pending timed group at capture start.
class ProjectPackageWriter {
 public:
  enum class Publication { kReplace, kRequireCurrent, kSkip };
  using Prepare    = std::function<void()>;
  using Completion = std::function<void(ProjectSaveResult)>;
  using AutosaveObserver = std::function<void(const ProjectAutosaveStatus&)>;

  ProjectPackageWriter(std::shared_ptr<ProjectService> project, std::filesystem::path meta_path,
                       std::filesystem::path       package_path,
                       std::shared_ptr<std::mutex> publication_mutex,
                       ProjectPackageWriterOptions options = {});
  ~ProjectPackageWriter();
  ProjectPackageWriter(const ProjectPackageWriter&)                                  = delete;
  auto               operator=(const ProjectPackageWriter&) -> ProjectPackageWriter& = delete;

  /// Stop admission, drain accepted saves, and join. Only the runtime owner calls this.
  void               Stop();

  /// Attach the runtime's durable edit observer. The status observer queues UI work without
  /// reentering this writer. Enable and Stop run on the runtime owner thread.
  void               EnableAutosave(AutosaveObserver observer = {}, Prepare prepare = {});
  /// Keep arriving work pending while Maintenance verifies and activates a replacement.
  void               SetAutosavePaused(bool paused);
  /// Keep timed saves pending until a Lightroom import is explicitly saved or discarded.
  void               SetLightroomImportAwaitingSave(bool awaiting_save);
  /// Wake the worker after advancing an injected clock. The real clock wakes on its own.
  void               NotifyClockAdvanced();

  /// Runs @p prepare and capture on the writer thread. Completion runs there too, except
  /// that a retired writer reports rejection on the calling thread. A prepare
  /// exception stops the save and is returned with the failed step.
  void               RequestSave(Publication publication, Prepare prepare, Completion completion);
  /// Waits for the same worker from an existing immediate caller. Never call on the writer.
  [[nodiscard]] auto SaveAndWait(Publication publication, Prepare prepare = {})
      -> ProjectSaveResult;

 private:
  using Clock = ProjectPackageWriterOptions::Clock;

  struct Deadlines {
    Clock::time_point quiet;
    Clock::time_point maximum;
  };

  struct Request {
    Publication publication;
    Prepare     prepare;
    Completion  completion;
  };

  void                                  Run();
  auto Save(const Request& request, bool timed) -> ProjectSaveResult;
  void ScheduleDurableEdit();
  void PublishAutosaveStatusLocked();

  const std::shared_ptr<ProjectService> project_;
  const std::filesystem::path           meta_path_;
  const std::filesystem::path           package_path_;
  const std::shared_ptr<std::mutex>     publication_mutex_;
  const ProjectPackageWriterOptions     options_;
  std::mutex                            mutex_;
  std::condition_variable               ready_;
  std::deque<Request>                   requests_;
  AutosaveObserver                      autosave_observer_;
  Prepare                               autosave_prepare_;
  std::optional<Deadlines>              pending_autosave_;
  ProjectAutosaveStatus                 autosave_status_;
  QString                               autosave_error_;
  bool                                  autosave_enabled_ = false;
  bool                                  autosave_paused_  = false;
  bool                                  lightroom_import_awaiting_save_ = false;
  bool                                  saving_autosave_  = false;
  std::atomic<bool>                     stopping_{false};
  std::thread                           worker_;
};

}  // namespace alcedo

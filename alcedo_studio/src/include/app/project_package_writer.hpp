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

enum class ProjectSaveStep { kComplete, kPrepare, kCapture, kMetadata, kPublish };

struct ProjectSaveResult {
  ProjectSaveStep step = ProjectSaveStep::kComplete;
  QString error;
  std::exception_ptr package_conflict;
  std::optional<uint64_t> published_checksum;
  [[nodiscard]] auto succeeded() const -> bool { return step == ProjectSaveStep::kComplete; }
};

struct ProjectAutosaveTiming {
  std::chrono::milliseconds quiet{400};
  std::chrono::milliseconds maximum{3000};
};

/// Serial publisher for one live project. Immediate requests preserve submission order and may
/// take the current timed group. Later durable changes wait for the next publication.
class ProjectPackageWriter {
 public:
  enum class Publication { kReplace, kRequireCurrent, kSkip };
  using Prepare = std::function<void()>;
  using Completion = std::function<void(ProjectSaveResult)>;
  using StepObserver = std::function<void(ProjectSaveStep)>;

  ProjectPackageWriter(std::shared_ptr<ProjectService> project, std::filesystem::path meta_path,
                       std::filesystem::path       package_path,
                       std::shared_ptr<std::mutex> publication_mutex,
                       ProjectAutosaveTiming timing = {}, StepObserver observe_step = {});
  ~ProjectPackageWriter();
  ProjectPackageWriter(const ProjectPackageWriter&) = delete;
  auto operator=(const ProjectPackageWriter&) -> ProjectPackageWriter& = delete;

  /// Stop admission, drain accepted saves, and join. Only the runtime owner calls this.
  void Stop();

  /// Schedule portable saves after durable edits. The worker calls completion after publication.
  void               EnableAutosave(Completion completion);
  /// Join the current timed group. A stopped writer refuses further work.
  auto               RequestAutosave() -> bool;
  /// Wait for an active publication and queued immediate requests. New timed work waits for
  /// ResumeAutosave. Maintenance calls this on its worker before it reads the package.
  void               PauseAutosaveAndDrain();
  void               ResumeAutosave();

  /// Runs @p prepare and capture on the writer thread. Completion runs there too, except
  /// that a retired writer reports rejection on the calling thread. A prepare
  /// exception stops the save and is returned with the failed step.
  void RequestSave(Publication publication, Prepare prepare, Completion completion);
  /// Waits for the same worker from an existing immediate caller. Never call on the writer.
  [[nodiscard]] auto SaveAndWait(Publication publication, Prepare prepare = {})
      -> ProjectSaveResult;

 private:
  struct Request {
    Publication publication;
    Prepare prepare;
    Completion completion;
  };

  using Clock = std::chrono::steady_clock;

  struct PendingAutosave {
    Clock::time_point quiet_at;
    Clock::time_point maximum_at;
  };

  void Run();
  auto Save(const Request& request) -> ProjectSaveResult;

  const std::shared_ptr<ProjectService> project_;
  const std::filesystem::path meta_path_;
  const std::filesystem::path package_path_;
  const std::shared_ptr<std::mutex> publication_mutex_;
  const ProjectAutosaveTiming           timing_;
  const StepObserver                    observe_step_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Request> requests_;
  Completion                            autosave_completion_;
  std::optional<PendingAutosave>        pending_autosave_;
  bool                                  autosave_enabled_ = false;
  bool                                  autosave_failed_  = false;
  bool                                  paused_           = false;
  bool                                  saving_           = false;
  std::atomic<bool> stopping_{false};
  std::thread worker_;
};

}  // namespace alcedo

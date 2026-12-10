//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_package_writer.hpp"

#include <QTemporaryDir>
#include <algorithm>
#include <exception>
#include <future>
#include <utility>

#include "app/project_package_service.hpp"

namespace alcedo {

ProjectPackageWriter::ProjectPackageWriter(std::shared_ptr<ProjectService> project,
                                           std::filesystem::path           meta_path,
                                           std::filesystem::path           package_path,
                                           std::shared_ptr<std::mutex>     publication_mutex,
                                           ProjectAutosaveTiming timing, StepObserver observe_step)
    : project_(std::move(project)),
      meta_path_(std::move(meta_path)),
      package_path_(std::move(package_path)),
      publication_mutex_(std::move(publication_mutex)),
      timing_(timing),
      observe_step_(std::move(observe_step)),
      worker_([this] { Run(); }) {}

ProjectPackageWriter::~ProjectPackageWriter() { Stop(); }

void ProjectPackageWriter::Stop() {
  bool remove_observer = false;
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    remove_observer = std::exchange(autosave_enabled_, false);
  }
  if (const auto& recovery = project_->GetRecoveryStore()) {
    if (remove_observer) {
      recovery->ObserveDurableChanges({});
    }
    recovery->WakeCaptureWaiters();
  }
  ready_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
}

void ProjectPackageWriter::EnableAutosave(Completion completion) {
  const auto& recovery = project_->GetRecoveryStore();
  if (!recovery || package_path_.empty()) {
    return;
  }
  {
    std::lock_guard lock(mutex_);
    autosave_enabled_    = true;
    autosave_completion_ = std::move(completion);
  }
  // The commit lock excludes an invocation while Stop detaches this observer.
  recovery->ObserveDurableChanges([this] { (void)RequestAutosave(); });
}

auto ProjectPackageWriter::RequestAutosave() -> bool {
  const auto now = Clock::now();
  {
    std::lock_guard lock(mutex_);
    if (stopping_ || !autosave_enabled_) {
      return false;
    }
    if (!pending_autosave_) {
      pending_autosave_ = PendingAutosave{now + timing_.quiet, now + timing_.maximum};
    } else {
      pending_autosave_->quiet_at = now + timing_.quiet;
    }
  }
  ready_.notify_all();
  return true;
}

void ProjectPackageWriter::PauseAutosaveAndDrain() {
  std::unique_lock lock(mutex_);
  paused_ = true;
  ready_.notify_all();
  ready_.wait(lock, [this] { return !saving_ && requests_.empty(); });
}

void ProjectPackageWriter::ResumeAutosave() {
  {
    std::lock_guard lock(mutex_);
    paused_ = false;
  }
  ready_.notify_all();
}

void ProjectPackageWriter::RequestSave(Publication publication, Prepare prepare,
                                       Completion completion) {
  std::unique_lock lock(mutex_);
  if (stopping_ || (paused_ && publication == Publication::kReplace)) {
    const auto message = stopping_
                             ? QStringLiteral("The project has closed.")
                             : QStringLiteral("Project publication is paused for maintenance.");
    lock.unlock();
    if (completion) {
      completion({ProjectSaveStep::kPrepare, message});
    }
    return;
  }
  requests_.push_back({publication, std::move(prepare), std::move(completion)});
  lock.unlock();
  ready_.notify_all();
}

auto ProjectPackageWriter::SaveAndWait(Publication publication, Prepare prepare)
    -> ProjectSaveResult {
  auto completion = std::make_shared<std::promise<ProjectSaveResult>>();
  auto result = completion->get_future();
  RequestSave(publication, std::move(prepare),
              [completion](ProjectSaveResult save) { completion->set_value(std::move(save)); });
  return result.get();
}

/// Take requests before capture. Changes arriving after this point form their own timed group,
/// even when those changes reach the database before the active request obtains its snapshot.
void ProjectPackageWriter::Run() {
  for (;;) {
    std::unique_lock lock(mutex_);
    std::optional<Request> request;
    bool                   timed = false;
    while (!request) {
      if (!requests_.empty()) {
        request.emplace(std::move(requests_.front()));
        requests_.pop_front();
        if (request->publication != Publication::kSkip) {
          pending_autosave_.reset();
        }
      } else if (stopping_) {
        return;
      } else if (!paused_ && !autosave_failed_ && pending_autosave_) {
        const auto deadline = std::min(pending_autosave_->quiet_at, pending_autosave_->maximum_at);
        if (Clock::now() >= deadline) {
          request.emplace(Request{Publication::kReplace, {}, autosave_completion_});
          pending_autosave_.reset();
          timed = true;
        } else {
          ready_.wait_until(lock, deadline);
        }
      } else {
        ready_.wait(lock);
      }
    }
    saving_ = true;
    lock.unlock();
    auto result = Save(*request);
    lock.lock();
    if (request->publication != Publication::kSkip) {
      if (result.succeeded()) {
        autosave_failed_ = false;
      } else if (timed) {
        autosave_failed_ = true;
      }
    }
    saving_ = false;
    lock.unlock();
    ready_.notify_all();
    if (request->completion) {
      request->completion(std::move(result));
    }
  }
}

/// Stage the database and its metadata together before replacing the portable file.
auto ProjectPackageWriter::Save(const Request& request) -> ProjectSaveResult {
  auto step = ProjectSaveStep::kPrepare;
  const auto next_step = [&](ProjectSaveStep next) {
    step = next;
    if (observe_step_) {
      observe_step_(step);
    }
  };
  std::lock_guard lock(*publication_mutex_);
  try {
    next_step(ProjectSaveStep::kPrepare);
    if (request.prepare) {
      request.prepare();
    }
    if (request.publication == Publication::kSkip || meta_path_.empty()) {
      return {};
    }
    if (package_path_.empty()) {
      next_step(ProjectSaveStep::kMetadata);
      project_->SaveProject(meta_path_);
      return {};
    }

    next_step(ProjectSaveStep::kCapture);
    const auto packages = project_->GetProjectPackageService();
    QString error;
    // The runtime owner holds this workspace until the writer joins. The startup sweep can
    // remove orphaned workspaces without treating another process's closed staging DB as stale.
    const auto staging_pattern = project_->GetDBPath().parent_path() / "package-save-XXXXXX";
    const QTemporaryDir staging(QString::fromStdWString(staging_pattern.wstring()));
    if (!staging.isValid()) {
      return {step, staging.errorString()};
    }
    const auto staged = std::filesystem::path(staging.path().toStdWString());
    const auto snapshot = staged / "project.db";
    const auto metadata = staged / "project.json";
    const auto& recovery = project_->GetRecoveryStore();
    const auto capture = [&] {
      if (!packages->CreateLiveDbSnapshot(project_, snapshot, &error)) {
        throw std::runtime_error(error.toStdString());
      }
    };
    uint64_t offset = 0;
    if (recovery) {
      offset = recovery->Capture(capture, &stopping_);
    } else {
      capture();
    }

    next_step(ProjectSaveStep::kMetadata);
    project_->WritePackageMetadata(metadata, snapshot);

    std::optional<ProjectRecoveryPublication> publication;
    const project_pack::BeforePackageReplace prepare = [&](uint64_t checksum) {
      publication = ProjectRecoveryPublication{checksum, offset};
      if (recovery) {
        recovery->RecordPrepared(*publication);
      }
    };
    next_step(ProjectSaveStep::kPublish);
    const bool published = request.publication == Publication::kRequireCurrent
                               ? packages->SaveMaintenanceMarks(package_path_, metadata, snapshot,
                                                                &error, prepare)
                               : packages->SaveProjectPackage(package_path_, metadata, snapshot,
                                                              &error, prepare);
    if (!published) {
      return {step, error};
    }
    if (recovery) {
      recovery->RecordPublished(*publication);
    }
    return {ProjectSaveStep::kComplete, {}, {}, publication->checksum};
  } catch (const project_pack::PackedProjectChanged&) {
    // The existing Maintenance job reports this conflict separately from an I/O failure.
    return {step, QString(), std::current_exception()};
  } catch (const std::exception& error) {
    return {step, QString::fromUtf8(error.what())};
  } catch (...) {
    return {step, QStringLiteral("Unknown project save error.")};
  }
}

}  // namespace alcedo

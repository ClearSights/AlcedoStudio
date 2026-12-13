//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_package_writer.hpp"

#include <QTemporaryDir>
#include <algorithm>
#include <exception>
#include <future>
#include <stdexcept>
#include <utility>

#include "app/project_package_service.hpp"
#include "ui/alcedo_main/album_backend/path_utils.hpp"

namespace alcedo {

ProjectPackageWriter::ProjectPackageWriter(std::shared_ptr<ProjectService> project,
                                           std::filesystem::path           meta_path,
                                           std::filesystem::path           package_path,
                                           std::shared_ptr<std::mutex>     publication_mutex,
                                           ProjectPackageWriterOptions     options)
    : project_(std::move(project)),
      meta_path_(std::move(meta_path)),
      package_path_(std::move(package_path)),
      publication_mutex_(std::move(publication_mutex)),
      options_(std::move(options)),
      worker_([this] { Run(); }) {}

ProjectPackageWriter::~ProjectPackageWriter() { Stop(); }

void ProjectPackageWriter::Stop() {
  bool detach_observer;
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    detach_observer = std::exchange(autosave_enabled_, false);
  }
  if (const auto& recovery = project_->GetRecoveryStore()) {
    recovery->WakeCaptureWaiters();
    if (detach_observer) {
      recovery->ObserveDurableChanges({});
    }
  }
  ready_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
}

void ProjectPackageWriter::EnableAutosave(AutosaveObserver observer, Prepare prepare) {
  const auto& recovery = project_->GetRecoveryStore();
  if (!recovery || package_path_.empty()) {
    return;
  }
  {
    std::lock_guard lock(mutex_);
    if (stopping_ || autosave_enabled_) {
      return;
    }
    autosave_enabled_  = true;
    autosave_observer_ = std::move(observer);
    autosave_prepare_  = std::move(prepare);
  }
  recovery->ObserveDurableChanges([this] { ScheduleDurableEdit(); });
}

void ProjectPackageWriter::ScheduleDurableEdit() {
  {
    std::lock_guard lock(mutex_);
    if (stopping_ || !autosave_enabled_) {
      return;
    }
    const auto now = options_.now();
    if (pending_autosave_) {
      pending_autosave_->quiet = now + options_.timing.quiet;
    } else {
      pending_autosave_ = Deadlines{now + options_.timing.quiet, now + options_.timing.maximum};
    }
    PublishAutosaveStatusLocked();
  }
  ready_.notify_one();
}

void ProjectPackageWriter::PublishAutosaveStatusLocked() {
  if (!autosave_observer_) {
    return;
  }
  ProjectAutosaveStatus status;
  status.error = autosave_error_;
  if (saving_autosave_) {
    status.state = ProjectAutosaveState::kSaving;
  } else if (!status.error.isEmpty()) {
    status.state = ProjectAutosaveState::kFailed;
  } else if (pending_autosave_) {
    status.state = ProjectAutosaveState::kPending;
  }
  if (status != autosave_status_) {
    autosave_status_ = std::move(status);
    autosave_observer_(autosave_status_);
  }
}

void ProjectPackageWriter::SetAutosavePaused(bool paused) {
  {
    std::lock_guard lock(mutex_);
    autosave_paused_ = paused;
  }
  ready_.notify_one();
}

void ProjectPackageWriter::SetLightroomImportAwaitingSave(bool awaiting_save) {
  {
    std::lock_guard lock(mutex_);
    lightroom_import_awaiting_save_ = awaiting_save;
  }
  ready_.notify_one();
}

void ProjectPackageWriter::NotifyClockAdvanced() {
  std::lock_guard lock(mutex_);
  ready_.notify_one();
}

void ProjectPackageWriter::RequestSave(Publication publication, Prepare prepare,
                                       Completion completion) {
  std::unique_lock lock(mutex_);
  if (stopping_ || (autosave_paused_ && publication == Publication::kReplace)) {
    auto message = stopping_ ? QStringLiteral("The project has closed.")
                             : QStringLiteral("Project publication is paused for maintenance.");
    lock.unlock();
    if (completion) {
      completion({ProjectSaveStep::kPrepare, std::move(message)});
    }
    return;
  }
  requests_.push_back({publication, std::move(prepare), std::move(completion)});
  lock.unlock();
  ready_.notify_one();
}

auto ProjectPackageWriter::SaveAndWait(Publication publication, Prepare prepare)
    -> ProjectSaveResult {
  auto completion = std::make_shared<std::promise<ProjectSaveResult>>();
  auto result     = completion->get_future();
  RequestSave(publication, std::move(prepare),
              [completion](ProjectSaveResult save) { completion->set_value(std::move(save)); });
  return result.get();
}

/// Take a group before preparation. Edits arriving during the save keep their own deadlines.
void ProjectPackageWriter::Run() {
  for (;;) {
    std::unique_lock lock(mutex_);
    bool             timed = false;
    while (requests_.empty()) {
      if (stopping_) {
        return;
      }
      if (autosave_paused_ || lightroom_import_awaiting_save_ || !autosave_error_.isEmpty() ||
          !pending_autosave_) {
        ready_.wait(lock);
        continue;
      }
      const auto deadline  = std::min(pending_autosave_->quiet, pending_autosave_->maximum);
      const auto remaining = deadline - options_.now();
      if (remaining <= Clock::duration::zero()) {
        timed = true;
        break;
      }
      ready_.wait_for(lock, remaining);
    }
    Request request{Publication::kReplace, {}, {}};
    if (timed) {
      request.prepare = autosave_prepare_;
    } else {
      request = std::move(requests_.front());
      requests_.pop_front();
    }
    std::optional<Deadlines> taken;
    if (request.publication != Publication::kSkip) {
      taken            = std::exchange(pending_autosave_, std::nullopt);
      saving_autosave_ = taken.has_value();
      PublishAutosaveStatusLocked();
    }
    lock.unlock();
    auto result = Save(request, timed);
    if (request.publication != Publication::kSkip) {
      lock.lock();
      saving_autosave_ = false;
      if (result.succeeded()) {
        autosave_error_.clear();
      } else if (taken) {
        if (!pending_autosave_) {
          pending_autosave_ = taken;
        }
        autosave_error_ = result.error.isEmpty()
                              ? QStringLiteral("The project package could not be saved.")
                              : result.error;
      }
      PublishAutosaveStatusLocked();
      lock.unlock();
    }
    if (request.completion) {
      request.completion(std::move(result));
    }
  }
}

/// Stage the database and its metadata together before replacing the portable file.
auto ProjectPackageWriter::Save(const Request& request, bool timed) -> ProjectSaveResult {
  auto            step = ProjectSaveStep::kPrepare;
  const auto      next_step = [&](ProjectSaveStep next) {
    step = next;
    if (options_.observe_step) {
      options_.observe_step(next);
    }
  };
  std::lock_guard lock(*publication_mutex_);
  try {
    next_step(ProjectSaveStep::kPrepare);
    const auto& recovery             = project_->GetRecoveryStore();
    const auto  prepare_live_project = [&] {
      if (request.prepare) {
        request.prepare();
      }
    };
    if (request.publication == Publication::kSkip || meta_path_.empty()) {
      if (recovery && request.prepare) {
        recovery->WithImportsSettled(prepare_live_project);
      } else {
        prepare_live_project();
      }
      return {};
    }
    if (package_path_.empty()) {
      prepare_live_project();
      next_step(ProjectSaveStep::kMetadata);
      project_->SaveProject(meta_path_);
      return {};
    }

    const auto          packages = project_->GetProjectPackageService();
    QString             error;
    // The runtime keeps this workspace locked until the writer joins. Other sessions can sweep
    // abandoned workspaces without removing a closed snapshot that this writer is about to pack.
    const auto          pattern = project_->GetDBPath().parent_path() / "package-save-XXXXXX";
    const QTemporaryDir staging(ui::album_util::PathToQString(pattern));
    if (!staging.isValid()) {
      return {ProjectSaveStep::kCapture, staging.errorString()};
    }
    const auto staged   = ui::album_util::QStringToFsPath(staging.path());
    const auto snapshot = staged / "project.db";
    const auto metadata = staged / "project.json";
    const auto capture = [&] {
      if (!packages->CreateLiveDbSnapshot(project_, snapshot, &error)) {
        throw std::runtime_error(error.toStdString());
      }
    };
    uint64_t offset = 0;
    const auto prepare_and_capture = [&] {
      prepare_live_project();
      next_step(ProjectSaveStep::kCapture);
      if (recovery) {
        offset = recovery->Capture(capture);
      } else {
        capture();
      }
    };
    if (recovery) {
      recovery->WithImportsSettled(prepare_and_capture, timed ? &stopping_ : nullptr);
    } else {
      prepare_and_capture();
    }

    next_step(ProjectSaveStep::kMetadata);
    project_->WritePackageMetadata(metadata, snapshot);

    ProjectRecoveryPublication publication{0, offset};
    const project_pack::BeforePackageReplace prepare = [&](uint64_t checksum) {
      publication.checksum = checksum;
      if (recovery) {
        recovery->RecordPrepared(publication);
      }
    };
    next_step(ProjectSaveStep::kPublish);
    const bool published =
        request.publication == Publication::kRequireCurrent
            ? packages->SaveMaintenanceMarks(package_path_, metadata, snapshot, &error, prepare)
            : packages->SaveProjectPackage(package_path_, metadata, snapshot, &error, prepare);
    if (!published) {
      return {step, error};
    }
    if (recovery) {
      next_step(ProjectSaveStep::kRecovery);
      recovery->RecordPublished(publication);
    }
    return {ProjectSaveStep::kComplete, {}, {}, publication.checksum};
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

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_package_writer.hpp"

#include <QTemporaryDir>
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
                                           std::shared_ptr<std::mutex>     publication_mutex)
    : project_(std::move(project)),
      meta_path_(std::move(meta_path)),
      package_path_(std::move(package_path)),
      publication_mutex_(std::move(publication_mutex)),
      worker_([this] { Run(); }) {}

ProjectPackageWriter::~ProjectPackageWriter() { Stop(); }

void ProjectPackageWriter::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  ready_.notify_one();
  if (worker_.joinable()) {
    worker_.join();
  }
}

void ProjectPackageWriter::RequestSave(Publication publication, Prepare prepare,
                                       Completion completion) {
  std::unique_lock lock(mutex_);
  if (stopping_) {
    lock.unlock();
    if (completion) {
      completion({ProjectSaveStep::kPrepare, QStringLiteral("The project has closed.")});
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

/// Take the next request before capture. Later requests will observe their own save result.
void ProjectPackageWriter::Run() {
  for (;;) {
    std::unique_lock lock(mutex_);
    ready_.wait(lock, [this] { return stopping_ || !requests_.empty(); });
    if (requests_.empty()) {
      return;
    }
    auto request = std::move(requests_.front());
    requests_.pop_front();
    lock.unlock();
    auto result = Save(request);
    if (request.completion) {
      request.completion(std::move(result));
    }
  }
}

/// Stage the database and its metadata together before replacing the portable file.
auto ProjectPackageWriter::Save(const Request& request) -> ProjectSaveResult {
  auto            step = ProjectSaveStep::kPrepare;
  std::lock_guard lock(*publication_mutex_);
  try {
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
      step = ProjectSaveStep::kMetadata;
      project_->SaveProject(meta_path_);
      return {};
    }

    step                         = ProjectSaveStep::kCapture;
    const auto          packages = project_->GetProjectPackageService();
    QString             error;
    // The runtime keeps this workspace locked until the writer joins. Other sessions can sweep
    // abandoned workspaces without removing a closed snapshot that this writer is about to pack.
    const auto          pattern = project_->GetDBPath().parent_path() / "package-save-XXXXXX";
    const QTemporaryDir staging(ui::album_util::PathToQString(pattern));
    if (!staging.isValid()) {
      return {step, staging.errorString()};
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
      step = ProjectSaveStep::kPrepare;
      prepare_live_project();
      step = ProjectSaveStep::kCapture;
      if (recovery) {
        offset = recovery->Capture(capture);
      } else {
        capture();
      }
    };
    if (recovery) {
      recovery->WithImportsSettled(prepare_and_capture);
    } else {
      prepare_and_capture();
    }

    step = ProjectSaveStep::kMetadata;
    project_->WritePackageMetadata(metadata, snapshot);

    ProjectRecoveryPublication publication{0, offset};
    const project_pack::BeforePackageReplace prepare = [&](uint64_t checksum) {
      publication.checksum = checksum;
      if (recovery) {
        recovery->RecordPrepared(publication);
      }
    };
    step = ProjectSaveStep::kPublish;
    const bool published =
        request.publication == Publication::kRequireCurrent
            ? packages->SaveMaintenanceMarks(package_path_, metadata, snapshot, &error, prepare)
            : packages->SaveProjectPackage(package_path_, metadata, snapshot, &error, prepare);
    if (!published) {
      return {step, error};
    }
    if (recovery) {
      step = ProjectSaveStep::kRecovery;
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

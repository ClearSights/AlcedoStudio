//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_recovery_open.hpp"

#include <QFile>
#include <QTemporaryDir>
#include <algorithm>
#include <optional>
#include <stdexcept>

#include "app/project_catalogue_recovery.hpp"
#include "app/project_editor_recovery.hpp"
#include "app/project_library_mutations.hpp"
#include "app/project_semantic_recovery.hpp"
#include "app/project_package_service.hpp"
#include "app/project_package_writer.hpp"

namespace alcedo {
namespace {

auto PathText(const std::filesystem::path& path) -> QString {
  return QString::fromStdWString(path.wstring());
}

/// Take a private copy while package replacement is excluded. The caller unpacks these same
/// bytes and then moves the verified file into the immutable recovery base directory.
void CopyPackage(const std::filesystem::path& package, const std::filesystem::path& copy) {
  QString error;
  const auto hold = project_pack::LockPackedProjectWrite(package, &error);
  if (!hold) {
    throw std::runtime_error(error.toStdString());
  }
  QFile input(PathText(package));
  if (!input.copy(PathText(copy))) {
    throw std::runtime_error(input.errorString().toStdString());
  }
}

auto Unpack(const std::filesystem::path& package, const std::filesystem::path& workspace,
            const QString& name, uint64_t& checksum) -> std::shared_ptr<ProjectService> {
  QString error;
  std::filesystem::path db, meta;
  if (!project_pack::UnpackProjectToWorkspace(package, workspace, name, &db, &meta, &error,
                                               &checksum)) {
    throw std::runtime_error(error.toStdString());
  }
  return std::make_shared<ProjectService>(db, meta, ProjectOpenMode::kLoadExisting);
}

auto EmptyProject(const std::filesystem::path& workspace, const QString& name)
    -> std::shared_ptr<ProjectService> {
  const auto [db, meta] = project_pack::BuildRuntimeProjectPair(workspace, name);
  return std::make_shared<ProjectService>(db, meta, ProjectOpenMode::kCreateNew);
}

void ApplyJournal(ProjectService& project, const ProjectRecoveryStore& store, uint64_t offset) {
  project.UseRecoveryIdentity(store.project_uuid());
  store.ReplayRecords(offset, [&project](const ProjectRecoveryRecord& record) {
    switch (record.operation) {
      case ProjectRecoveryOperation::kRating:
        project.ReplayRecoveryRating(ProjectRecoveryStore::DecodeRating(record.payload));
        break;
      case ProjectRecoveryOperation::kLibrary:
        ReplayLibraryRecord(project, record.payload);
        break;
      case ProjectRecoveryOperation::kEditorCheckpoint:
        ReplayEditorCheckpoint(*project.GetStorage(), record.payload);
        break;
      case ProjectRecoveryOperation::kMaskAsset:
        ReplayEditorMaskAsset(*project.GetStorage(), record.payload);
        break;
      case ProjectRecoveryOperation::kSemantic:
        ReplaySemanticRecord(*project.GetStorage(), record.payload);
        break;
      case ProjectRecoveryOperation::kCatalogue:
        ReplayCatalogueRecord(project, record.payload);
        break;
    }
  });
}

}  // namespace

auto OpenProjectWithRecovery(const std::filesystem::path& root,
                             const std::filesystem::path& package,
                             const std::filesystem::path& workspace, const QString& name,
                             const ProjectRecoveryOpenRequest& request)
    -> ProjectRecoveryOpenResult {
  auto entries = request.mode == ProjectRecoveryOpenMode::kOpenSaved
                     ? std::vector<ProjectRecoveryEntry>{}
                     : ProjectRecoveryStore::Discover(root, package);
  std::filesystem::create_directories(root);
  QTemporaryDir staging(PathText(root / "open-XXXXXX"));
  if (!staging.isValid()) {
    throw std::runtime_error(staging.errorString().toStdString());
  }
  const auto stage = std::filesystem::path(staging.path().toStdWString()) / "base.alcd";
  if (request.mode == ProjectRecoveryOpenMode::kRecoverAsCopy) {
    const auto selected = std::ranges::find(entries, request.entry,
                                            &ProjectRecoveryEntry::directory);
    if (selected == entries.end() || !project_pack::IsPackedProjectPath(request.copy_path)) {
      throw std::runtime_error("The local recovery entry or copy destination is unavailable");
    }
    auto source = ProjectRecoveryStore::Open(root, *selected);
    const auto input = source->SelectInput(std::nullopt);
    uint64_t checksum = 0;
    auto project = input.package.empty() ? EmptyProject(workspace, name)
                                         : Unpack(input.package, workspace, name, checksum);
    if (selected->base_checksum && checksum != *selected->base_checksum) {
      throw std::runtime_error("The pinned recovery base failed its checksum check");
    }
    ApplyJournal(*project, *source, 0);
    RecoverEditorJournals(*project->GetStorage(), *source, false);
    ProjectPackageWriter writer(project, project->GetMetaPath(), request.copy_path,
                                std::make_shared<std::mutex>());
    const auto published = writer.SaveAndWait(ProjectPackageWriter::Publication::kRequireCurrent);
    if (!published.succeeded()) {
      if (published.package_conflict) {
        std::rethrow_exception(published.package_conflict);
      }
      throw std::runtime_error(published.error.toStdString());
    }
    CopyPackage(request.copy_path, stage);
    QString error;
    if (!project_pack::VerifyPackedProject(stage, &checksum, &error)) {
      throw std::runtime_error(error.toStdString());
    }
    if (published.published_checksum != checksum) {
      throw std::runtime_error("The recovery copy changed before it could open");
    }
    project->GetProjectPackageService()->SetOpenedPackageChecksum(checksum);
    project->SetRecoveryStore(ProjectRecoveryStore::Create(
        root, request.copy_path, project->GetProjectUUID(), stage, checksum));
    return {std::move(project), request.copy_path, {}, std::move(source)};
  }

  if (entries.size() > 1) {
    return {nullptr, package, std::move(entries), {}};
  }
  std::shared_ptr<ProjectService> project;
  std::optional<uint64_t> disk_checksum;
  if (std::filesystem::exists(package)) {
    CopyPackage(package, stage);
    uint64_t checksum = 0;
    try {
      project = Unpack(stage, workspace, name, checksum);
    } catch (const std::exception&) {
      if (!entries.empty()) {
        return {nullptr, package, std::move(entries), {}};
      }
      throw;
    }
    project->GetProjectPackageService()->SetOpenedPackageChecksum(checksum);
    disk_checksum = checksum;
  }
  if (!entries.empty()) {
    auto recovery = ProjectRecoveryStore::Open(root, entries.front());
    const auto input = recovery->SelectInput(disk_checksum);
    if (input.conflicts) {
      return {nullptr, package, std::move(entries), {}};
    }
    if (!project) {
      project = EmptyProject(workspace, name);
    }
    ApplyJournal(*project, *recovery, input.offset);
    recovery->AdoptVerifiedPublication(disk_checksum);
    RecoverEditorJournals(*project->GetStorage(), *recovery, true);
    project->SetRecoveryStore(std::move(recovery));
  } else {
    if (!project) {
      throw std::runtime_error("Project package was not found");
    }
    project->SetRecoveryStore(ProjectRecoveryStore::Create(
        root, package, project->GetProjectUUID(), stage, disk_checksum));
  }
  return {std::move(project), package, {}, {}};
}

}  // namespace alcedo

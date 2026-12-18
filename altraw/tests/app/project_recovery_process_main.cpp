//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QCoreApplication>
#include <QStringList>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>

#include "../support/storage_test_access.hpp"
#include "app/project_package_service.hpp"
#include "app/project_recovery_open.hpp"
#include "app/sleeve_service.hpp"

namespace {

void Rate(altraw::ProjectService& project, image_id_t id, int value) {
  auto& images = project.GetStorage()->GetImageStore();
  auto  image  = images.GetImageById(id);
  if (!image) throw std::runtime_error("Missing fixture image");
  image->exif_display_.rating_ = value;
  images.UpdateImage(image);
}

auto LibraryFile(altraw::ProjectService& project, image_id_t image_id) -> sl_element_id_t {
  return project.GetSleeveService()->Read<sl_element_id_t>([image_id](altraw::FileSystem& files) {
    for (const auto id : files.ListFileIds(0)) {
      const auto file = std::dynamic_pointer_cast<altraw::SleeveFile>(files.Get(id));
      if (file && file->image_id_ == image_id) return id;
    }
    throw std::runtime_error("Missing Library fixture file");
  });
}

void EditFolderMembership(altraw::ProjectService& project) {
  using altraw::AlbumFolderEditStatus;
  auto&      browse = *project.GetAlbumBrowseService();
  const auto first  = LibraryFile(project, 1);
  const auto second = LibraryFile(project, 2);
  const auto album  = browse.CreateFolder(L"/", L"album");
  if (album.status_ != AlbumFolderEditStatus::Done ||
      browse.LinkFilesToFolder({first, second}, album.folder_.folder_id_).deleted_files_.size() !=
          2 ||
      browse.DeleteFilesInFolderByElementIds(album.folder_.folder_id_, {second})
              .deleted_files_.size() != 1 ||
      browse.RenameFolder(L"/album", L"keepers").status_ != AlbumFolderEditStatus::Done ||
      browse.CreateFolder(L"/", L"collections").status_ != AlbumFolderEditStatus::Done ||
      browse.MoveFolder(L"/keepers", L"/collections").status_ != AlbumFolderEditStatus::Done ||
      browse.CreateFolder(L"/", L"temporary").status_ != AlbumFolderEditStatus::Done ||
      browse.DeleteFolder(L"/temporary").status_ != AlbumFolderEditStatus::Done ||
      browse.DeleteFilesInFolderByElementIds(0, {second}).deleted_files_.size() != 1) {
    throw std::runtime_error("Could not commit the fixture's Library changes");
  }
}

[[noreturn]] void Crash() { std::_Exit(42); }

}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  const auto       args = app.arguments();
  if (args.size() != 4) return 2;
  try {
    const std::filesystem::path root(args[1].toStdWString());
    const std::filesystem::path package(args[2].toStdWString());
    const auto                                 mode = args[3];
    std::filesystem::path                      workspace;
    altraw::project_pack::ProjectWorkspaceLock owner;
    QString                                    error;
    if (!altraw::ProjectRecoveryStore::CreateWorkspace(root, package, QStringLiteral("child"),
                                                       &workspace, &owner, &error)) {
      throw std::runtime_error(error.toStdString());
    }
    auto opened =
        altraw::OpenProjectWithRecovery(root, package, workspace, QStringLiteral("child"));
    if (!opened.project) throw std::runtime_error("Recovery unexpectedly requires a choice");
    auto& project = *opened.project;
    altraw::RegisterProjectRecovery(project, package);
    project.GetStorage()->Maintenance().Checkpoint();
    if (mode == QStringLiteral("library-metadata")) {
      const auto file = LibraryFile(project, 1);
      project.CommitLibraryRating(file, 1, 4);
      project.CommitLibraryMark(file, 1, altraw::ColorLabel::kBlue, true);
      project.CommitLibraryMark(file, 1, std::nullopt, true);
      auto& ai = project.GetStorage()->GetAiStore();
      if (!ai.SetManualCaption(file, "Evening on the coast") ||
          !ai.SetManualRatingReason(file, "Sharp and well exposed")) {
        throw std::runtime_error("Could not commit the fixture's Library metadata");
      }
      Crash();
    }
    if (mode == QStringLiteral("library-folders")) {
      EditFolderMembership(project);
      Crash();
    }
    Rate(project, 1, 3);

    if (mode == QStringLiteral("checkpoint")) {
      project.GetStorage()->Maintenance().Checkpoint();
      Crash();
    }
    if (mode == QStringLiteral("uncommitted")) {
      auto guard =
          altraw::StorageTestAccess::GetDatabase(*project.GetStorage()).GetConnectionGuard();
      auto       lock = guard.Lock();
      const auto state =
          duckdb_query(guard.conn_, "BEGIN TRANSACTION; DELETE FROM Image WHERE id = 2", nullptr);
      if (state != DuckDBSuccess) throw std::runtime_error("Cannot stage uncommitted write");
      Crash();
    }
    if (mode == QStringLiteral("prepare") || mode == QStringLiteral("replace")) {
      const auto snapshot = workspace / "capture.db";
      const auto metadata    = workspace / "capture.json";
      const auto packages    = project.GetProjectPackageService();
      const auto publication = packages->BeginPublication(package);
      if (!packages->CreateLiveDbSnapshot(opened.project, snapshot, &error)) {
        throw std::runtime_error(error.toStdString());
      }
      project.WritePackageMetadata(metadata, snapshot);
      const auto before_replace = [&](uint64_t checksum) {
        project.GetRecoveryStore()->RecordPrepared(checksum);
        Rate(project, 2, 5);
        if (mode == QStringLiteral("prepare")) Crash();
      };
      if (!publication.Save(metadata, snapshot, false, &error, before_replace)) {
        throw std::runtime_error(error.toStdString());
      }
      // The portable package is replaced, but the manifest still claims replacement is pending.
      Crash();
    }
    return 2;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}

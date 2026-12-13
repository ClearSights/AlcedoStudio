//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_library_mutations.hpp"

#include <QString>
#include <stdexcept>
#include <string_view>

#include "json.hpp"
#include "ui/alcedo_main/album_backend/path_utils.hpp"

namespace alcedo {
namespace {

using json                                      = nlohmann::json;

auto PathText(const std::filesystem::path& path) -> std::string {
  return ui::album_util::PathToQString(path).toUtf8().toStdString();
}

auto ReadPath(const json& value) -> std::filesystem::path {
  return ui::album_util::QStringToFsPath(QString::fromStdString(value.get<std::string>()));
}

auto Record(json data) -> ProjectRecoveryRecord {
  data["version"] = 1;
  return {ProjectRecoveryOperation::kLibrary, QByteArray::fromStdString(data.dump())};
}

auto FileIds(const AlbumDeleteResult& result) -> std::vector<sl_element_id_t> {
  std::vector<sl_element_id_t> ids;
  ids.reserve(result.deleted_files_.size());
  for (const auto& file : result.deleted_files_) {
    ids.push_back(file.element_id_);
  }
  return ids;
}

auto FolderOperation(LibraryFolderChange change) -> std::string_view {
  switch (change) {
    case LibraryFolderChange::kCreate:
      return "create";
    case LibraryFolderChange::kRename:
      return "rename";
    case LibraryFolderChange::kMove:
      return "move";
    case LibraryFolderChange::kDelete:
      return "delete_folder";
  }
  throw std::invalid_argument("Unknown Library folder operation");
}

auto ChangeFolder(AlbumBrowseService& browse, LibraryFolderChange change,
                  const std::filesystem::path& path, const std::filesystem::path& argument,
                  std::optional<sl_element_id_t> id = {}) -> AlbumFolderEditResult {
  switch (change) {
    case LibraryFolderChange::kCreate:
      return browse.CreateFolder(path, argument.wstring(), id);
    case LibraryFolderChange::kRename:
      return browse.RenameFolder(path, argument.wstring());
    case LibraryFolderChange::kMove:
      return browse.MoveFolder(path, argument);
    case LibraryFolderChange::kDelete:
      return browse.DeleteFolder(path);
  }
  throw std::invalid_argument("Unknown Library folder operation");
}

auto MutateMembership(ProjectService& project, sl_element_id_t folder,
                      const std::vector<sl_element_id_t>& ids, bool link) -> AlbumDeleteResult {
  auto& browse = *project.GetAlbumBrowseService();
  return link ? browse.LinkFilesToFolder(ids, folder)
              : browse.DeleteFilesInFolderByElementIds(folder, ids);
}

auto CommitMembership(ProjectService& project, sl_element_id_t folder,
                      const std::vector<sl_element_id_t>& ids, bool link) -> AlbumDeleteResult {
  AlbumDeleteResult result;
  const auto        apply = [&]() -> std::optional<ProjectRecoveryRecord> {
    result = MutateMembership(project, folder, ids, link);
    if (result.deleted_files_.empty()) {
      return {};
    }
    return Record({{"op", link ? "link" : "remove"}, {"folder", folder}, {"ids", FileIds(result)}});
  };
  if (const auto& recovery = project.GetRecoveryStore()) {
    recovery->CommitGenerated(apply);
  } else {
    (void)apply();
  }
  return result;
}

void ApplyMark(ProjectService& project, image_id_t id, std::optional<ColorLabel> color, bool on) {
  if (id == 0) {
    throw std::invalid_argument("Invalid Library mark image");
  }
  project.GetImagePoolService()->ApplyStoredFieldEdit(id, [color, on](Image& image) {
    if (color) {
      image.SetColorLabel(*color, on);
    } else {
      image.SetDeleteMark(on);
    }
  });
}

void ApplyText(ProjectService& project, sl_element_id_t file, LibraryTextField field,
               const std::string& value) {
  if (file == 0 || value.empty()) {
    throw std::invalid_argument("Invalid Library text edit");
  }
  auto&      storage = *project.GetStorage();
  const auto element = storage.GetElementStore().GetElementById(file);
  if (!element || element->type_ != ElementType::FILE || !element->IsLive()) {
    throw std::runtime_error("The Library text edit does not refer to a photo");
  }
  auto& ai = storage.GetAiStore();
  const bool saved = field == LibraryTextField::kCaption ? ai.SetManualCaption(file, value)
                                                        : ai.SetManualRatingReason(file, value);
  if (!saved) {
    throw std::runtime_error(field == LibraryTextField::kCaption
                                 ? "Failed to store the Library caption"
                                 : "Failed to store the Library rating reason");
  }
}

}  // namespace

auto CommitLibraryFolder(ProjectService& project, LibraryFolderChange change,
                         const std::filesystem::path& path, const std::filesystem::path& argument)
    -> AlbumFolderEditResult {
  AlbumFolderEditResult result;
  auto                  data = json{
      {"op", FolderOperation(change)}, {"path", PathText(path)}, {"argument", PathText(argument)}};
  const auto apply = [&]() -> std::optional<ProjectRecoveryRecord> {
    result = ChangeFolder(*project.GetAlbumBrowseService(), change, path, argument);
    if (result.status_ != AlbumFolderEditStatus::Done) {
      return {};
    }
    data["id"] = result.folder_.folder_id_;
    return Record(std::move(data));
  };
  if (const auto& recovery = project.GetRecoveryStore()) {
    recovery->CommitGenerated(apply);
  } else {
    (void)apply();
  }
  return result;
}

auto CommitLibraryLinks(ProjectService& project, sl_element_id_t folder,
                        const std::vector<sl_element_id_t>& ids) -> AlbumDeleteResult {
  return CommitMembership(project, folder, ids, true);
}

auto CommitLibraryRemoval(ProjectService& project, sl_element_id_t folder,
                          const std::vector<sl_element_id_t>& ids) -> AlbumDeleteResult {
  return CommitMembership(project, folder, ids, false);
}

void CommitLibraryMark(ProjectService& project, sl_element_id_t element, image_id_t image,
                       std::optional<ColorLabel> color, bool on) {
  const auto apply = [&] {
    project.RequireLibraryImage(element, image);
    ApplyMark(project, image, color, on);
  };
  if (const auto& recovery = project.GetRecoveryStore()) {
    recovery->Commit(Record({{"op", "mark"},
                             {"image", image},
                             {"on", on},
                             {"color", color ? json(static_cast<int>(*color)) : json(nullptr)}}),
                     apply);
  } else {
    apply();
  }
}

void CommitLibraryText(ProjectService& project, sl_element_id_t file, LibraryTextField field,
                       const std::string& value) {
  const auto apply = [&] { ApplyText(project, file, field, value); };
  if (const auto& recovery = project.GetRecoveryStore()) {
    recovery->Commit(Record({{"op", field == LibraryTextField::kCaption ? "caption" : "reason"},
                             {"file", file},
                             {"value", value}}),
                     apply);
  } else {
    apply();
  }
}

void ReplayLibraryRecord(ProjectService& project, const QByteArray& payload) {
  const auto data = json::parse(payload.cbegin(), payload.cend());
  if (data.at("version").get<int>() != 1) {
    throw std::runtime_error("Unsupported Library recovery record version");
  }
  const auto op = data.at("op").get<std::string>();
  if (op == "mark") {
    const auto&               value = data.at("color");
    std::optional<ColorLabel> color;
    if (!value.is_null()) {
      color = ColorLabelFromIndex(value.get<int>());
      if (!color) {
        throw std::runtime_error("Invalid color in Library recovery record");
      }
    }
    ApplyMark(project, data.at("image").get<image_id_t>(), color, data.at("on").get<bool>());
    return;
  }
  if (op == "caption" || op == "reason") {
    ApplyText(project, data.at("file").get<sl_element_id_t>(),
              op == "caption" ? LibraryTextField::kCaption : LibraryTextField::kRatingReason,
              data.at("value").get<std::string>());
    return;
  }
  if (op == "link" || op == "remove") {
    const auto ids    = data.at("ids").get<std::vector<sl_element_id_t>>();
    const auto folder = data.at("folder").get<sl_element_id_t>();
    const auto result = MutateMembership(project, folder, ids, op == "link");
    if (FileIds(result) != ids) {
      throw std::runtime_error("Library recovery did not restore the recorded membership");
    }
    return;
  }
  for (const auto change : {LibraryFolderChange::kCreate, LibraryFolderChange::kRename,
                            LibraryFolderChange::kMove, LibraryFolderChange::kDelete}) {
    if (op == FolderOperation(change)) {
      const auto id = data.at("id").get<sl_element_id_t>();
      const auto result =
          ChangeFolder(*project.GetAlbumBrowseService(), change, ReadPath(data.at("path")),
                       ReadPath(data.at("argument")), id);
      if (result.status_ != AlbumFolderEditStatus::Done || result.folder_.folder_id_ != id) {
        throw std::runtime_error("Library recovery did not restore the recorded folder");
      }
      return;
    }
  }
  throw std::runtime_error("Unknown Library recovery record");
}

}  // namespace alcedo

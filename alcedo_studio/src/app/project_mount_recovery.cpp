//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_mount_recovery.hpp"

#include <stdexcept>
#include <unordered_map>

#include "app/mount_tree.hpp"

namespace alcedo {
namespace {

using json = nlohmann::json;

auto Text(const std::wstring& value) -> std::string {
  return QString::fromStdWString(value).toUtf8().toStdString();
}

auto Wide(const json& value) -> std::wstring {
  return QString::fromStdString(value.get<std::string>()).toStdWString();
}

void RequireSync(const SyncResult& result) {
  if (!result.success_) {
    throw std::runtime_error(result.message_);
  }
}

auto ReadTree(const json& data) -> MountTreeChanges {
  MountTreeChanges tree;
  tree.mount_id       = data.at("mount");
  tree.root_folder_id = data.at("root_id");
  for (const auto& folder : data.at("added")) {
    tree.folders_to_add.push_back(Wide(folder.at(0)));
    tree.recorded_folder_ids.push_back(folder.at(1).get<sl_element_id_t>());
  }
  for (const auto& folder : data.at("removed")) {
    tree.folders_to_remove.push_back(Wide(folder));
  }
  for (const auto& file : data.at("placements")) {
    tree.placements.push_back({file.at(0), Wide(file.at(1)), Wide(file.at(2))});
  }
  return tree;
}

void ApplyLocations(ImagePoolService& images, const json& data) {
  const auto root = ReadProjectPath(data.at("path"));
  for (const auto& row : data.at("locations")) {
    const auto id   = row.at(0).get<image_id_t>();
    auto       path = root / Wide(row.at(1));
    path.make_preferred();
    images.ApplyStoredFieldEdit(id, [&](Image& image) {
      image.image_path_ = path;
      image.image_name_ = path.filename().wstring();
    });
  }
}

}  // namespace

void RecordMountMutation(const MountRecoveryRecorder& recorder,
                         const std::function<json()>& mutation, bool schedule_publication) {
  if (!recorder) {
    (void)mutation();
    return;
  }
  recorder([&]() -> std::optional<ProjectRecoveryRecord> {
    auto data = mutation();
    if (data.is_null()) {
      return {};
    }
    auto record = EncodeProjectData(ProjectRecoveryOperation::kCatalogue, std::move(data));
    record.schedule_publication = schedule_publication;
    return record;
  });
}

auto EncodeMountLocations(std::span<const std::pair<image_id_t, std::wstring>> locations) -> json {
  auto rows = json::array();
  for (const auto& [id, path] : locations) {
    rows.push_back({id, Text(path)});
  }
  return rows;
}

auto EncodeAppliedMountTree(SleeveServiceImpl& sleeve, const MountTreeChanges& tree,
                            const std::filesystem::path&                         root,
                            std::span<const std::pair<image_id_t, std::wstring>> locations,
                            std::span<const SourceFileRecord>                    sources) -> json {
  if (tree.folders_to_add.empty() && tree.folders_to_remove.empty() && tree.placements.empty() &&
      locations.empty() && sources.empty()) {
    return nullptr;
  }
  auto added = json::array();
  if (!tree.folders_to_add.empty()) {
    std::unordered_map<std::wstring, sl_element_id_t> ids;
    for (const auto& folder : sleeve.ReadMountFolders(tree.root_folder_id, tree.mount_id)) {
      ids.emplace(folder.relative_path, folder.folder_id);
    }
    for (const auto& path : tree.folders_to_add) {
      added.push_back({Text(path), ids.at(path)});
    }
  }
  auto removed = json::array();
  for (const auto& path : tree.folders_to_remove) {
    removed.push_back(Text(path));
  }
  auto placed = json::array();
  for (const auto& p : tree.placements) {
    placed.push_back({p.file_id, Text(p.directory), Text(p.file_name)});
  }
  return {{"op", "mount_tree"},
          {"mount", tree.mount_id},
          {"root_id", tree.root_folder_id},
          {"path", EncodeProjectPath(root)},
          {"added", std::move(added)},
          {"removed", std::move(removed)},
          {"placements", std::move(placed)},
          {"locations", EncodeMountLocations(locations)},
          {"sources", EncodeSourceRecords(sources)}};
}

void ReplayMountMutation(Storage& storage, SleeveServiceImpl& sleeve, ImagePoolService& images,
                         const json& data) {
  auto&      mounts = storage.GetMountStore();
  const auto op     = data.at("op").get<std::string>();
  if (op == "mount_sources") {
    const auto rows = ReadSourceRecords(data.at("sources"));
    mounts.UpsertSourceFiles(rows);
    return;
  }
  const auto id = data.at("mount").get<mount_id_t>();
  if (op == "mount_create") {
    MountRootRecord root{.id              = id,
                         .root_folder_id  = data.at("root_id"),
                         .volume_identity = data.at("volume"),
                         .root_path       = ReadProjectPath(data.at("path")),
                         .volume_name     = data.at("name")};
    RequireSync(sleeve.Write<void>([&](FileSystem& fs) {
      auto folder         = fs.CreateFolderIn(0, Wide(data.at("folder")), root.root_folder_id);
      folder->mount_id_   = id;
      folder->added_time_ = data.at("added");
      folder->last_modified_time_ = data.at("modified");
    }));
    mounts.InsertMountRoot(root);
  } else if (op == "mount_tree") {
    const auto tree = ReadTree(data);
    if (!tree.folders_to_add.empty() || !tree.placements.empty() ||
        !tree.folders_to_remove.empty()) {
      RequireSync(sleeve.ApplyMountTreeChanges(tree));
    }
    ApplyLocations(images, data);
    mounts.UpsertSourceFiles(ReadSourceRecords(data.at("sources")));
  } else if (op == "mount_scan_time") {
    mounts.UpdateMountLastScanTime(id, data.at("time").get<std::time_t>());
  } else if (op == "mount_volume") {
    mounts.UpdateMountVolumeName(id, data.at("name").get<std::string>());
  } else if (op == "mount_relocate") {
    mounts.UpdateMountRootLocation(id, ReadProjectPath(data.at("path")),
                                   data.at("volume").get<std::string>());
    ApplyLocations(images, data);
  } else if (op == "mount_remove") {
    const auto files = data.at("files").get<std::vector<sl_element_id_t>>();
    RequireSync(sleeve.RemoveMountTree(data.at("root_id").get<sl_element_id_t>(), id, files));
    mounts.RemoveMountRoot(id);
  } else if (op == "mount_remove_missing") {
    const auto ids               = data.at("files").get<std::vector<sl_element_id_t>>();
    const auto [removed, status] = sleeve.DeleteMissingMountedFiles(id, ids);
    RequireSync(status);
    if (removed.size() != ids.size()) {
      throw std::runtime_error("Mount recovery did not remove all recorded missing photos");
    }
  } else {
    throw std::runtime_error("Unknown mount recovery operation");
  }
}

}  // namespace alcedo

//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_catalogue_recovery.hpp"

#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "app/project_mount_recovery.hpp"
#include "image/photo_flag.hpp"
#include "storage/store/storage_session.hpp"

namespace alcedo {
namespace {

using json = nlohmann::json;

auto EncodeImage(const std::shared_ptr<Image>& image) -> json {
  const auto row = ImageMapper::ToParams(image);
  // The import recovery record stores the legacy delete mark as a Boolean.
  return {row.id,        *row.image_path,   *row.file_name,  row.type,
          *row.metadata, row.color_labels_,
          row.photo_flag_ == static_cast<int32_t>(PhotoFlag::kMarkedForDeletion)};
}

auto ReadImage(const json& row) -> std::shared_ptr<Image> {
  ImageMapperParams params{};
  params.id            = row.at(0);
  params.image_path    = std::make_unique<std::string>(row.at(1).get<std::string>());
  params.file_name     = std::make_unique<std::string>(row.at(2).get<std::string>());
  params.type          = row.at(3);
  params.metadata      = std::make_unique<std::string>(row.at(4).get<std::string>());
  params.color_labels_ = row.at(5);
  params.photo_flag_   = static_cast<int32_t>(
      PhotoFlagWithDeleteMark(PhotoFlag::kUnflagged, row.at(6).get<bool>()));
  return ImageMapper::FromParams(std::move(params));
}

void RestoreImportedFiles(ProjectService& project, const json& data) {
  auto                                storage = project.GetStorage();
  const auto&                         files   = data.at("files");
  std::vector<std::shared_ptr<Image>> images;
  images.reserve(files.size());
  std::vector<EncodedRootPipeline> roots;
  std::vector<std::string>         pipeline_json;
  {
    auto  session = storage->OpenSession();
    auto& graph   = session.CommitGraph();
    for (const auto& row : files) {
      auto image = ReadImage(row.at("image"));
      if (!storage->GetImageStore().GetImageById(image->image_id_)) {
        images.push_back(image);
      }
      project.GetImagePoolService()->AdvanceIdPast(image->image_id_);
      const auto id    = row.at("id").get<sl_element_id_t>();
      auto       state = ImageEditState::FromJSON(row.at("state"));
      if (state.element_id != id) {
        throw std::runtime_error("Imported image root has a different element id");
      }
      if (const auto stored = graph.GetMaterializedHistoryLabel(id)) {
        if (stored->root_id != state.root_id ||
            stored->active_version_id != state.active_version_id) {
          throw std::runtime_error("A recovered import refers to a different stored image root");
        }
      } else {
        EncodedRootPipeline root{id, state.root_id, row.at("root").get<std::string>(), {}};
        root.materialization.image_state = std::move(state);
        for (const auto& ref : row.at("versions")) {
          root.materialization.version_refs.push_back(VersionRef::FromJSON(ref));
        }
        roots.push_back(std::move(root));
        pipeline_json.push_back(row.at("pipeline").get<std::string>());
      }
    }
    session.InsertImageRoots(roots, std::move(pipeline_json));
  }
  storage->GetImageStore().AddImages(images);

  const auto result = project.GetSleeveService()->Write<void>([&](FileSystem& fs) {
    for (const auto& row : files) {
      const auto id       = row.at("id").get<sl_element_id_t>();
      const auto image_id = row.at("image").at(0).get<image_id_t>();
      if (storage->GetElementStore().HasElement(id)) {
        const auto existing = std::dynamic_pointer_cast<SleeveFile>(fs.Get(id));
        if (!existing || existing->image_id_ != image_id) {
          throw std::runtime_error("A recovered import refers to a different Library file");
        }
        continue;
      }
      const auto name   = QString::fromStdString(row.at("name").get<std::string>()).toStdWString();
      auto       file   = fs.CreateFileInLibrary(name, id);
      file->image_id_   = image_id;
      file->added_time_ = row.at("added");
      file->last_modified_time_ = row.at("modified");
      if (!row.at("mount").is_null()) {
        file->mount_id_ = row.at("mount").get<mount_id_t>();
      }
      for (const auto& parent : row.at("albums")) {
        fs.LinkFileToFolder(id, parent.get<sl_element_id_t>());
      }
    }
  });
  if (!result.success_) {
    throw std::runtime_error(result.message_);
  }
  const auto sources = ReadSourceRecords(data.at("sources"));
  storage->GetSourceFileStore().UpsertSourceFiles(sources);
}

}  // namespace

auto EncodeImportedFiles(Storage& storage, const ImportLogSnapshot& log)
    -> std::optional<ProjectRecoveryRecord> {
  const std::unordered_set<image_id_t> committed(log.metadata_ok_.begin(), log.metadata_ok_.end());
  std::vector<sl_element_id_t>         ids;
  for (const auto& entry : log.created_) {
    if (committed.contains(entry.image_id_)) {
      ids.push_back(entry.element_id_);
    }
  }
  if (ids.empty() && !log.source_records) {
    return {};
  }
  std::unordered_map<sl_element_id_t, std::vector<sl_element_id_t>> albums;
  for (const auto& [folder, file] : storage.GetFolderEntryStore().ReadImportedFileLinks(ids)) {
    albums[file].push_back(folder);
  }
  auto                   session     = storage.OpenSession();
  auto&                  graph_store = session.CommitGraph();
  const auto             graphs      = graph_store.LoadGraphs(ids);
  std::vector<root_id_t> root_ids;
  root_ids.reserve(graphs.size());
  for (const auto& read : graphs) {
    if (!read.graph || read.graph->CommitCount() != 0) {
      throw std::runtime_error("A committed import has no initial image history: " + read.error);
    }
    root_ids.push_back(read.graph->GetRootId());
  }
  const auto roots = graph_store.ListRootSerializedPipelineStates(root_ids);
  auto       files = json::array();
  for (const auto& read : graphs) {
    const auto  id   = read.element_id;
    const auto& root = roots.at(read.graph->GetRootId());
    if (root.element_id != id) {
      throw std::runtime_error("A committed import has a different pipeline root owner");
    }
    const auto file =
        std::dynamic_pointer_cast<SleeveFile>(storage.GetElementStore().GetElementById(id));
    if (!file || !committed.contains(file->image_id_)) {
      throw std::runtime_error("A committed import has a different image binding");
    }
    auto image = storage.GetImageStore().GetImageById(file->image_id_);
    if (!image) {
      throw std::runtime_error("A committed import has no stored image");
    }
    const auto pipeline = storage.GetElementStore().GetPipelineJsonByElementId(id);
    if (!pipeline) {
      throw std::runtime_error("A committed import has no stored element pipeline");
    }
    auto versions = json::array();
    for (const auto& [key, value] : read.graph->GetAllVersionRefs()) {
      versions.push_back(value.ToJSON());
    }
    files.push_back({{"id", id},
                     {"image", EncodeImage(image)},
                     {"albums", albums[id]},
                     {"name", QString::fromStdWString(file->element_name_).toUtf8().toStdString()},
                     {"added", file->added_time_},
                     {"modified", file->last_modified_time_},
                     {"mount", file->mount_id_ ? json(*file->mount_id_) : json(nullptr)},
                     {"root", root.serialized_pipeline_state},
                     {"pipeline", pipeline->dump()},
                     {"state", read.graph->GetImageEditState().ToJSON()},
                     {"versions", std::move(versions)}});
  }
  auto sources = log.source_records ? EncodeSourceRecords(*log.source_records) : json::array();
  return EncodeProjectData(
      ProjectRecoveryOperation::kCatalogue,
      {{"op", "import"}, {"files", std::move(files)}, {"sources", std::move(sources)}});
}

void ReplayCatalogueRecord(ProjectService& project, const QByteArray& payload) {
  const auto data = DecodeProjectData(payload);
  if (data.at("op") == "import") {
    RestoreImportedFiles(project, data);
    return;
  }
  ReplayMountMutation(*project.GetStorage(), *project.GetSleeveService(),
                      *project.GetImagePoolService(), data);
}

}  // namespace alcedo

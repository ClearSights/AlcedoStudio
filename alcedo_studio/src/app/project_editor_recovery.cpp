//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_editor_recovery.hpp"

#include <QtEndian>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include "app/pipeline_history_applier.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "json.hpp"
#include "storage/store/storage_session.hpp"

namespace alcedo {
namespace {

using json                                   = nlohmann::json;
constexpr std::string_view kEditorFilePrefix = "image-";
constexpr std::string_view kEditorFileSuffix = ".mini-git.wal";

auto Encode(ProjectRecoveryOperation operation, const json& fields) -> ProjectRecoveryRecord {
  const auto bytes = json::to_cbor(fields);
  if (bytes.size() > static_cast<std::size_t>(ProjectRecoveryRecord::kMaxPayloadBytes)) {
    throw std::runtime_error("The editor recovery record exceeds the journal size limit");
  }
  return {operation, QByteArray(reinterpret_cast<const char*>(bytes.data()), bytes.size())};
}

auto Decode(const QByteArray& payload) -> json {
  auto fields = json::from_cbor(payload.cbegin(), payload.cend());
  if (fields.at("version").get<int>() != 1) {
    throw std::runtime_error("Unsupported editor recovery record version");
  }
  return fields;
}

auto EncodeAsset(const MaskAsset& asset) -> ProjectRecoveryRecord {
  ValidateMaskAsset(asset);
  const auto compressed =
      qCompress(reinterpret_cast<const uchar*>(asset.pixels.data()), asset.pixels.size());
  if (compressed.isEmpty()) {
    throw std::runtime_error("Cannot compress the Mask asset for project recovery");
  }
  const auto& extent = asset.descriptor.extent;
  const auto& bounds = asset.descriptor.reference_bounds;
  return Encode(
      ProjectRecoveryOperation::kMaskAsset,
      {{"version", 1},
       {"key", asset.key.Value()},
       {"extent", {extent.width, extent.height}},
       {"bounds", {bounds.x, bounds.y, bounds.w, bounds.h}},
       {"pixels", json::binary(std::vector<uint8_t>(compressed.cbegin(), compressed.cend()))}});
}

auto ReadAsset(const json& fields) -> MaskAsset {
  const auto& extent = fields.at("extent");
  const auto& bounds = fields.at("bounds");
  const auto  width  = extent.at(0).get<uint32_t>();
  const auto  height = extent.at(1).get<uint32_t>();
  const auto& bytes  = fields.at("pixels").get_binary();
  if (width == 0 || height == 0 || width > kMaximumRasterMaskAxis ||
      height > kMaximumRasterMaskAxis || bytes.size() < sizeof(quint32) ||
      qFromBigEndian<quint32>(bytes.data()) != width * height) {
    throw std::runtime_error("Invalid Mask asset dimensions in project recovery");
  }
  const auto pixels = qUncompress(bytes.data(), bytes.size());
  if (pixels.size() != width * height) {
    throw std::runtime_error("Invalid Mask asset pixels in project recovery");
  }
  return {MaskAssetKey(fields.at("key").get<std::string>()),
          MaskAssetDescriptor{{width, height},
                              {bounds.at(0).get<float>(), bounds.at(1).get<float>(),
                               bounds.at(2).get<float>(), bounds.at(3).get<float>()}},
          std::vector<uint8_t>(pixels.cbegin(), pixels.cend())};
}

auto ReadCheckpoint(CommitGraphStore& store, const json& fields) -> CommitGraphMaterialization {
  CommitGraphMaterialization out;
  out.image_state  = ImageEditState::FromJSON(fields.at("state"));
  const auto prior = store.LoadGraph(out.image_state.element_id);
  if (!prior || prior->GetRootId() != out.image_state.root_id) {
    throw std::runtime_error("Editor recovery requires the recorded pipeline root");
  }
  for (const auto& ref : fields.at("versions")) {
    out.version_refs.push_back(VersionRef::FromJSON(ref));
  }
  out.commits.reserve(prior->CommitCount() + fields.at("commits").size());
  out.attributions = prior->GetAllCommitAttributions();
  for (const auto& [hash, commit] : prior->GetAllCommits()) {
    out.commits.push_back(commit);
  }
  for (const auto& item : fields.at("commits")) {
    auto       commit = EditCommit::FromJSON(item.at("commit"));
    const auto hash   = commit.GetCommitHash();
    if (!item.at("attribution").is_null()) {
      const auto& attribution = item.at("attribution");
      out.attributions.emplace(
          hash, EditCommitAttribution{attribution.at("author"), attribution.at("note")});
    }
    if (!prior->FindCommit(hash)) {
      out.commits.push_back(std::move(commit));
    }
  }
  return out;
}

auto EditorFileId(std::string_view name) -> std::optional<sl_element_id_t> {
  if (!name.starts_with(kEditorFilePrefix) || !name.ends_with(kEditorFileSuffix)) {
    return {};
  }
  const auto value = name.substr(kEditorFilePrefix.size(),
                                 name.size() - kEditorFilePrefix.size() - kEditorFileSuffix.size());
  sl_element_id_t id     = 0;
  const auto      result = std::from_chars(value.data(), value.data() + value.size(), id);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || id == 0) {
    throw std::runtime_error("Invalid editor recovery journal filename");
  }
  return id;
}

auto ApplyEditorJournal(CommitGraphStore& store, sl_element_id_t id,
                        const MiniGitJournalSnapshot& journal, bool record_replay)
    -> std::optional<ProjectRecoveryRecord> {
  auto graph = store.LoadGraph(id);
  if (!graph) {
    throw std::runtime_error("Editor recovery journal has no matching image graph");
  }
  std::size_t suffix = 0;
  std::string error;
  if (!MiniGitWorkingHistory::ReplaySkippingMaterializedPrefix(*graph, journal.records, &suffix,
                                                               &error)) {
    throw std::runtime_error(error);
  }
  if (suffix == journal.records.size()) {
    return {};
  }

  const auto root_json = store.GetRootSerializedPipelineState(id, graph->GetRootId());
  if (!root_json) {
    throw std::runtime_error("Editor recovery journal has no matching pipeline root");
  }
  const auto root = DecodePipelineRootState(*root_json);
  const auto head = graph->GetActiveVersionRef().head_commit_hash;
  auto document   = ReplayPipelineDocumentFromRoot(root.document,
                                                   FirstParentCommitsForHead(*graph, head), &error);
  if (!document) {
    throw std::runtime_error(error);
  }
  const auto capture =
      graph->CaptureMaterializationWithSerializedPipelineState(EncodePipelineDocumentCheckpoint(
          graph->GetRootId(), head, graph->ChainHashForHead(head), *document));
  const CommitGraphMaterialization* writes[] = {&capture};
  auto record = record_replay ? EncodeEditorCheckpoints(store, writes) : std::nullopt;
  store.Materialize(capture);
  return record;
}

}  // namespace

auto EncodeEditorCheckpoints(CommitGraphStore&                                  stored,
                             std::span<const CommitGraphMaterialization* const> materializations)
    -> std::optional<ProjectRecoveryRecord> {
  if (materializations.empty()) {
    return {};
  }
  std::vector<root_id_t> roots;
  roots.reserve(materializations.size());
  for (const auto* capture : materializations) {
    roots.push_back(capture->image_state.root_id);
  }
  auto seen   = stored.ListCommitHashesForRoots(roots);
  auto images = json::array();
  for (const auto* capture : materializations) {
    auto versions = json::array();
    for (const auto& version : capture->version_refs) {
      versions.push_back(version.ToJSON());
    }
    auto commits = json::array();
    for (const auto& commit : capture->commits) {
      if (!seen.insert(commit.GetCommitHash()).second) {
        continue;
      }
      json author = nullptr;
      if (const auto found = capture->attributions.find(commit.GetCommitHash());
          found != capture->attributions.end()) {
        author = {{"author", found->second.author_}, {"note", found->second.note_}};
      }
      commits.push_back({{"commit", commit.ToJSON()}, {"attribution", std::move(author)}});
    }
    images.push_back({{"state", capture->image_state.ToJSON()},
                      {"versions", std::move(versions)},
                      {"commits", std::move(commits)}});
  }
  return Encode(ProjectRecoveryOperation::kEditorCheckpoint,
                {{"version", 1}, {"images", std::move(images)}});
}

void CommitEditorMaskAsset(Storage& storage, ProjectRecoveryStore* recovery,
                           const MaskAsset& asset) {
  if (!recovery) {
    auto session = storage.OpenSession();
    (void)session.MaskAssets().Put(asset);
    return;
  }
  recovery->CommitGenerated([&]() -> std::optional<ProjectRecoveryRecord> {
    auto  session = storage.OpenSession();
    auto& masks   = session.MaskAssets();
    if (masks.Contains(asset.key)) {
      ValidateMaskAsset(asset);
      if (MakeMaskAssetKey(asset.descriptor, asset.pixels) != asset.key) {
        throw std::runtime_error("The Mask asset key does not match its pixels");
      }
      return {};
    }
    auto record = EncodeAsset(asset);
    (void)masks.Put(asset);
    return record;
  });
}

void ReplayEditorCheckpoint(Storage& storage, const QByteArray& payload) {
  auto       session = storage.OpenSession();
  auto&      graph   = session.CommitGraph();
  const auto fields  = Decode(payload);
  for (const auto& image : fields.at("images")) {
    graph.Materialize(ReadCheckpoint(graph, image));
  }
}

void ReplayEditorMaskAsset(Storage& storage, const QByteArray& payload) {
  (void)storage.OpenSession().MaskAssets().Put(ReadAsset(Decode(payload)));
}

void RecoverEditorJournals(Storage& storage, ProjectRecoveryStore& recovery, bool consume_source) {
  const auto root = recovery.editor_journal_directory();
  if (!std::filesystem::exists(root)) {
    return;
  }
  for (const auto& file : std::filesystem::directory_iterator(root)) {
    if (!file.is_regular_file() || file.file_size() == 0) {
      continue;
    }
    const auto id = EditorFileId(file.path().filename().string());
    if (!id) {
      continue;
    }
    MiniGitJournal journal(file.path());
    std::string    error;
    if (!journal.Load(&error)) {
      throw std::runtime_error(error);
    }
    const auto records = journal.Snapshot();
    const auto apply   = [&] {
      auto session = storage.OpenSession();
      return ApplyEditorJournal(session.CommitGraph(), *id, records, consume_source);
    };
    if (consume_source) {
      recovery.CommitGenerated(apply);
      if (!journal.TruncateMaterialized(&error)) {
        throw std::runtime_error(error);
      }
    } else {
      (void)apply();
    }
  }
}

}  // namespace alcedo

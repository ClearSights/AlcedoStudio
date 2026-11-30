// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "lightroom_import_proposal.hpp"

#include <QString>
#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "app/lightroom_path_match.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/store/sleeve/photo_stack_store.hpp"
#include "utils/string/convert.hpp"

namespace alcedo {

auto LightroomIdentityName(LightroomIdentityKind kind) -> const char* {
  using enum LightroomIdentityKind;
  switch (kind) {
    case kCatalogGroup:
      return "catalog_group";
    case kCollectionSet:
      return "collection_set";
    case kCollection:
      return "collection";
    case kFolderStack:
      return "folder_stack";
    case kCollectionStack:
      return "collection_stack";
    case kRating:
      return "rating";
    case kFlag:
      return "flag";
  }
  throw std::invalid_argument("Invalid Lightroom identity kind");
}

namespace {
using Kind     = LightroomIdentityKind;
using Target   = LightroomFolderTarget;
namespace expr = duckorm::expr;

struct IdentityRow {
  std::string                kind;
  std::string                source;
  std::optional<std::string> destination;
  using Columns =
      duckorm::RowColumns<&IdentityRow::kind, &IdentityRow::source, &IdentityRow::destination>;
};
using Identities = std::map<std::pair<std::string, std::string>, std::optional<std::string>>;

auto ReadIdentities(duckdb_connection& connection, const std::string& catalog) -> Identities {
  Identities result;
  for (auto& row :
       duckorm::query<IdentityRow>(connection, {"SELECT object_kind, source_id, alcedo_object_id "
                                                "FROM LightroomImportIdentity WHERE catalog_id = ?",
                                                {catalog}})) {
    result.emplace(std::pair{std::move(row.kind), std::move(row.source)},
                   std::move(row.destination));
  }
  return result;
}

auto PathReason(LightroomPathMatchStatus status) -> const char* {
  using enum LightroomPathMatchStatus;
  switch (status) {
    case kUnmatched:
      return "No Alcedo original has this path";
    case kAmbiguousCatalogPath:
      return "More than one Lightroom original claims this path";
    case kAmbiguousProjectPath:
      return "More than one Alcedo File claims this path";
    case kInvalidCatalogPhoto:
      return "Invalid Lightroom photo";
    case kVirtualCopy:
      return "Lightroom virtual copy";
    case kMissingCatalogPhoto:
      return "Lightroom photo is missing";
    case kMatched:
      return "Matched original";
  }
  throw std::invalid_argument("Invalid Lightroom match status");
}

auto CollectionName(const std::wstring& name) -> std::wstring {
  auto trimmed = QString::fromStdWString(name).trimmed().toStdWString();
  if (trimmed == L"." || trimmed == L".." || trimmed.find(L'\0') != std::wstring::npos ||
      trimmed.find_first_of(L"/\\") != std::wstring::npos)
    return {};
  return trimmed;
}

auto ExistingFolder(duckdb_connection& connection, const std::optional<std::string>& value)
    -> std::optional<Target> {
  if (!value) return std::nullopt;
  sl_element_id_t id     = 0;
  const auto      end    = value->data() + value->size();
  const auto      parsed = std::from_chars(value->data(), end, id);
  if (parsed.ec != std::errc{} || parsed.ptr != end || id == kLibraryRootFolderId) {
    throw std::runtime_error("Invalid saved Lightroom Collection identity");
  }
  if (!duckorm::select_int64(
          connection, {"SELECT id FROM Element WHERE id = ? AND type = ? AND mount_id IS NULL",
                       {static_cast<int64_t>(id), static_cast<int64_t>(ElementType::FOLDER)}}))
    return std::nullopt;
  return Target{.existing = id};
}

/// Derive only proposed operations. Folder references point to the live owner or an earlier
/// planned creation. Destination reads stay on the locked project transaction.
class Planner {
 public:
  Planner(duckdb_connection& connection, FileSystem& filesystem, const LightroomCatalog& catalog)
      : connection_(connection),
        filesystem_(filesystem),
        catalog_(catalog),
        matches_(
            MatchLightroomCatalogPaths(catalog, ElementStore::ReadOriginalFilePaths(connection))),
        identities_(ReadIdentities(connection, catalog.id)) {
    for (const auto& failure : catalog.issues)
      Omit(failure.kind, failure.record_id, failure.reason, failure.member_id);
  }

  auto Plan(const ImagePoolService::PhotoMarks& pool, const std::wstring& catalog_name)
      -> LightroomImportProposal {
    PlanMarks(pool);
    if (!catalog_.collections.empty()) PlanCollections(catalog_name);
    PlanStacks();
    return std::move(proposal_);
  }

 private:
  void Omit(LightroomRecordKind kind, std::optional<LightroomId> id, const std::string& reason,
            std::optional<LightroomId> member = {}) {
    proposal_.omissions.push_back({kind, id, member, reason});
  }

  void PlanMarks(const ImagePoolService::PhotoMarks& pool) {
    const auto stored = ImageStore::ReadPhotoMarks(connection_);
    auto&      counts = proposal_.counts;
    using enum LightroomPathMatchStatus;
    for (const auto& photo : catalog_.photos) {
      const auto match = matches_.ForPhoto(photo.id);
      if (!match.file_id) {
        ++counts.unmatched_photos;
        if (match.status == kAmbiguousCatalogPath || match.status == kAmbiguousProjectPath)
          ++counts.ambiguous_paths;
        Omit(LightroomRecordKind::kPhoto, photo.id, PathReason(match.status));
        continue;
      }
      ++counts.matched_photos;
      const bool rating =
          photo.rating && !identities_.contains({LightroomIdentityName(Kind::kRating), photo.uuid});
      const bool flag = photo.flag != PhotoFlag::kUnflagged &&
                        !identities_.contains({LightroomIdentityName(Kind::kFlag), photo.uuid});
      if (!rating && !flag) continue;
      const auto before = pool.Read(stored.at(*match.file_id));
      if (!before) {
        Omit(LightroomRecordKind::kPhoto, photo.id, "Alcedo Image is pending deletion");
        continue;
      }
      PhotoMarkWrite write{.image_id = before->image_id};
      if (rating) {
        if (before->rating == 0) {
          write.rating = photo.rating;
          ++counts.ratings;
        } else {
          ++counts.retained_ratings;
        }
      }
      if (flag) {
        if (before->flag == PhotoFlag::kUnflagged) {
          write.flag = photo.flag;
          if (photo.flag == PhotoFlag::kPicked)
            ++counts.picks;
          else
            ++counts.delete_marks;
        } else {
          ++counts.retained_flags;
        }
      }
      proposal_.marks.push_back({photo.uuid, *match.file_id, write, rating, flag});
    }
  }

  auto CreateFolder(Kind kind, LightroomId source, Target parent, const std::wstring& label,
                    std::vector<sl_element_id_t> files) -> Target {
    auto&      siblings = planned_names_[parent];
    const auto folder =
        parent.creation ? nullptr
                        : std::static_pointer_cast<SleeveFolder>(filesystem_.Get(parent.existing));
    auto name = label;
    for (std::size_t suffix = 2; siblings.contains(name) || (folder && folder->Contains(name));
         ++suffix) {
      name = label + L" (" + std::to_wstring(suffix) + L")";
    }
    siblings.insert(name);
    const Target target{.creation = proposal_.folders.size()};
    proposal_.folders.push_back({kind, source, parent, std::move(name), std::move(files)});
    return target;
  }

  void PlanCollections(const std::wstring& catalog_name) {
    const auto group = identities_.find({LightroomIdentityName(Kind::kCatalogGroup), "0"});
    if (group != identities_.end()) {
      proposal_.catalog_group = ExistingFolder(connection_, group->second);
    } else {
      const auto label = CollectionName(catalog_name);
      if (label.empty())
        throw std::invalid_argument("The Lightroom catalog name is not a valid Collection name");
      proposal_.catalog_group = CreateFolder(Kind::kCatalogGroup, 0, {}, label, {});
    }

    std::unordered_map<LightroomId, const LightroomCollection*> records;
    for (const auto& collection : catalog_.collections) records.emplace(collection.id, &collection);
    for (const auto& collection : catalog_.collections) {
      std::vector<const LightroomCollection*> to_plan;
      for (auto node = &collection; node && !collections_.contains(node->id);
           node      = node->parent_id ? records.at(*node->parent_id) : nullptr) {
        to_plan.push_back(node);
      }
      for (auto it = to_plan.rbegin(); it != to_plan.rend(); ++it) PlanCollection(**it);
    }
  }

  void PlanCollection(const LightroomCollection& collection) {
    const auto regular = collection.kind == LightroomCollection::Kind::kRegular;
    const auto kind    = regular ? Kind::kCollection : Kind::kCollectionSet;
    const auto identity =
        identities_.find({LightroomIdentityName(kind), std::to_string(collection.id)});
    auto& destination = collections_[collection.id];
    if (identity != identities_.end()) {
      destination = ExistingFolder(connection_, identity->second);
      if (!destination)
        Omit(LightroomRecordKind::kCollection, collection.id,
             "Previously imported Collection was deleted");
      return;
    }
    const auto parent =
        collection.parent_id ? collections_.at(*collection.parent_id) : proposal_.catalog_group;
    const auto label = CollectionName(conv::FromBytes(collection.name));
    if (!parent || label.empty()) {
      Omit(LightroomRecordKind::kCollection, collection.id,
           !parent ? "Destination Collection parent is unavailable" : "Invalid Collection name");
      return;
    }
    std::vector<sl_element_id_t> linked;
    for (auto photo : collection.photos) {
      const auto match = matches_.ForPhoto(photo);
      if (match.file_id)
        linked.push_back(*match.file_id);
      else
        Omit(LightroomRecordKind::kCollection, collection.id, PathReason(match.status), photo);
    }
    std::ranges::sort(linked);
    proposal_.counts.collection_links += linked.size();
    if (regular)
      ++proposal_.counts.collections;
    else
      ++proposal_.counts.collection_sets;
    destination = CreateFolder(kind, collection.id, *parent, label, std::move(linked));
  }

  bool AreLinked(Target collection, std::span<const sl_element_id_t> files) const {
    if (collection.creation) {
      const auto& links = proposal_.folders[*collection.creation].files;
      return std::ranges::all_of(
          files, [&](auto file) { return std::ranges::binary_search(links, file); });
    }
    auto query = expr::raw("SELECT COUNT(*) FROM FolderContent WHERE folder_id = ");
    query.append(expr::param(static_cast<int64_t>(collection.existing)));
    query.sql_.append(" AND ");
    query.append(expr::in_list(expr::col("element_id"), files));
    return duckorm::select_int64(connection_, query).value() == static_cast<int64_t>(files.size());
  }

  void PlanStacks() {
    // A corrupt source can place one photo in two stacks of the same scope. Omit both.
    std::map<std::pair<std::optional<LightroomId>, sl_element_id_t>, std::size_t> occurrences;
    for (const auto& stack : catalog_.stacks) {
      for (auto photo : stack.photos) {
        if (const auto file = matches_.ForPhoto(photo).file_id)
          ++occurrences[{stack.collection_id, *file}];
      }
    }
    for (const auto& stack : catalog_.stacks) {
      const auto kind   = stack.collection_id ? Kind::kCollectionStack : Kind::kFolderStack;
      const auto record = stack.collection_id ? LightroomRecordKind::kCollectionStack
                                              : LightroomRecordKind::kFolderStack;
      if (identities_.contains({LightroomIdentityName(kind), stack.uuid})) continue;
      const auto skip = [&](const char* reason) {
        ++proposal_.counts.skipped_stacks;
        Omit(record, stack.id, reason);
      };
      LightroomStackWrite write{.source_uuid = stack.uuid};
      bool                ambiguous = false;
      for (auto photo : stack.photos) {
        const auto match = matches_.ForPhoto(photo);
        if (match.file_id) {
          write.members.push_back(*match.file_id);
          ambiguous |= occurrences.at({stack.collection_id, *match.file_id}) > 1;
        } else {
          Omit(record, stack.id, PathReason(match.status), photo);
        }
      }
      if (ambiguous) {
        skip("Lightroom original appears in several stacks in this scope");
        continue;
      }
      if (write.members.size() < 2) {
        skip("Fewer than two stack members match");
        continue;
      }
      const auto cover = matches_.ForPhoto(stack.cover).file_id;
      if (stack.collection_id) {
        write.collection = collections_.at(*stack.collection_id);
        if (!write.collection || !cover || write.members.size() != stack.photos.size() ||
            !AreLinked(*write.collection, write.members)) {
          skip("Collection stack requires all members and its cover to be linked");
          continue;
        }
      }
      write.cover = cover.value_or(write.members.front());
      if (!write.collection || !write.collection->creation) {
        const PhotoStackScope scope =
            write.collection ? PhotoStackScope{write.collection->existing} : std::nullopt;
        write.existing =
            PhotoStackStore::FindImportOverlap(connection_, write.members, write.cover, scope);
      }
      if (write.existing) {
        if (write.existing->empty()) {
          skip("Overlaps an existing Alcedo stack in this scope");
          continue;
        }
        ++proposal_.counts.existing_stacks;
      } else if (write.collection) {
        ++proposal_.counts.collection_stacks;
      } else {
        ++proposal_.counts.folder_stacks;
      }
      if (!write.collection && write.members.size() != stack.photos.size())
        ++proposal_.counts.partial_folder_stacks;
      proposal_.stacks.push_back(std::move(write));
    }
  }

  duckdb_connection&                                     connection_;
  FileSystem&                                            filesystem_;
  const LightroomCatalog&                                catalog_;
  const LightroomPathMatches                             matches_;
  const Identities                                       identities_;
  std::map<Target, std::set<file_name_t>>                planned_names_;
  std::unordered_map<LightroomId, std::optional<Target>> collections_;
  LightroomImportProposal                                proposal_;
};
}  // namespace

auto ProposeLightroomImport(duckdb_connection& connection, FileSystem& filesystem,
                            const ImagePoolService::PhotoMarks& marks,
                            const LightroomCatalog& catalog, const std::wstring& catalog_name)
    -> LightroomImportProposal {
  return Planner(connection, filesystem, catalog).Plan(marks, catalog_name);
}

}  // namespace alcedo

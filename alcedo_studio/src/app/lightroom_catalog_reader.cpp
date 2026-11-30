// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "app/lightroom_catalog_reader.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace alcedo {
namespace {

using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

[[noreturn]] void ReadError(sqlite3* db, std::string_view operation) {
  throw std::runtime_error(std::string(operation) + ": " +
                           (db ? sqlite3_errmsg(db) : "SQLite could not allocate a connection"));
}

/// The statement and every text column view are scoped to this catalog read.
class Rows {
 public:
  Rows(sqlite3* db, const char* sql) {
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
      ReadError(db, "Cannot read Lightroom catalog schema");
    }
    statement_.reset(statement);
  }

  void BindText(std::string_view text) {
    if (sqlite3_bind_text(statement_.get(), 1, text.data(), static_cast<int>(text.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK) {
      ReadError(sqlite3_db_handle(statement_.get()), "Cannot bind Lightroom catalog query");
    }
  }

  auto Next() -> bool {
    switch (sqlite3_step(statement_.get())) {
      case SQLITE_ROW:
        return true;
      case SQLITE_DONE:
        return false;
      default:
        ReadError(sqlite3_db_handle(statement_.get()), "Cannot read Lightroom catalog rows");
    }
  }

  auto Type(int column) const -> int { return sqlite3_column_type(statement_.get(), column); }

  auto TextValue(int column) const -> std::optional<std::string_view> {
    if (Type(column) != SQLITE_TEXT) return std::nullopt;
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement_.get(), column));
    if (!text) return {};
    const std::string_view value(text, sqlite3_column_bytes(statement_.get(), column));
    return value.find('\0') == std::string_view::npos ? std::optional(value) : std::nullopt;
  }

  auto Text(int column) const -> std::string_view { return TextValue(column).value_or(""); }

  /// Lightroom stores some semantically integral fields as REAL. Accept only exact integers.
  auto Integer(int column) const -> std::optional<std::int64_t> {
    if (Type(column) == SQLITE_INTEGER) return sqlite3_column_int64(statement_.get(), column);
    if (Type(column) != SQLITE_FLOAT) return std::nullopt;
    const double     value       = sqlite3_column_double(statement_.get(), column);
    constexpr double exact_limit = 9007199254740991.0;
    if (!std::isfinite(value) || std::abs(value) > exact_limit || std::trunc(value) != value) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(value);
  }

  auto Id(int column) const -> std::optional<LightroomId> {
    const auto value = Integer(column);
    return value && *value > 0 ? value : std::nullopt;
  }

  auto Position(int column) const -> std::optional<double> {
    if (Type(column) != SQLITE_FLOAT && Type(column) != SQLITE_INTEGER) return std::nullopt;
    const double value = sqlite3_column_double(statement_.get(), column);
    return std::isfinite(value) && value > 0 ? std::optional(value) : std::nullopt;
  }

 private:
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement_{nullptr, sqlite3_finalize};
};

/// Completely absent optional table families name features this catalog does not store.
/// A partial family cannot support a reliable read.
auto HasTables(sqlite3* db, std::initializer_list<std::string_view> names) -> bool {
  std::size_t present = 0;
  for (const auto name : names) {
    Rows row(db, "SELECT type FROM sqlite_master WHERE name = ? COLLATE NOCASE");
    row.BindText(name);
    if (!row.Next()) continue;
    if (row.Text(0) != "table") {
      throw std::runtime_error("Expected a Lightroom catalog table named " + std::string(name));
    }
    ++present;
  }
  if (present != 0 && present != names.size()) {
    throw std::runtime_error("Incomplete Lightroom catalog table family " +
                             std::string(*names.begin()));
  }
  return present == names.size();
}

void ReadIdentity(sqlite3* db, LightroomCatalog& catalog) {
  Rows         rows(db,
                    "SELECT name,value FROM Adobe_variablesTable WHERE "
                    "name IN ('Adobe_DBVersion','Adobe_storeProviderID')");
  std::int64_t version = 0;
  while (rows.Next()) {
    const auto value = rows.Text(1);
    if (rows.Text(0) == "Adobe_storeProviderID") {
      if (value.empty() || !catalog.id.empty()) {
        throw std::runtime_error("Invalid Lightroom catalog identity (Adobe_storeProviderID)");
      }
      catalog.id = value;
    } else {
      if (version != 0) throw std::runtime_error("Multiple Lightroom catalog database versions");
      if (const auto number = rows.Integer(1)) {
        version = *number;
      } else if (!value.empty()) {
        const auto end    = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, version);
        if (parsed.ec != std::errc{} || parsed.ptr != end) version = 0;
      }
      if (version <= 0) throw std::runtime_error("Invalid Lightroom catalog database version");
    }
  }
  if (catalog.id.empty() || version <= 0) {
    throw std::runtime_error("Missing Lightroom catalog identity or database version");
  }
  catalog.database_version = version;
}

auto FromUtf8(std::string_view text) -> std::filesystem::path {
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

/// Join only relative components. Resolve neither links nor the physical photo path.
auto OriginalPath(std::string_view root_text, std::string_view folder_text,
                  std::string_view filename_text) -> std::filesystem::path {
  try {
    const auto root     = FromUtf8(root_text);
    const auto folder   = FromUtf8(folder_text);
    const auto filename = FromUtf8(filename_text);
    if (!root.is_absolute() || folder.has_root_path() || filename.empty() ||
        filename != filename.filename() || filename == "." || filename == ".." ||
        std::ranges::find(folder, std::filesystem::path("..")) != folder.end()) {
      return {};
    }
    return root / folder / filename;
  } catch (const std::system_error&) {
    return {};
  }
}

void AddIssue(LightroomCatalog& catalog, LightroomRecordKind kind, std::optional<LightroomId> id,
              std::string reason, std::optional<LightroomId> member = std::nullopt,
              LightroomRecordProblem problem = LightroomRecordProblem::kInvalidData) {
  catalog.issues.push_back({kind, problem, id, member, std::move(reason)});
}

void ReadPhotos(sqlite3* db, LightroomCatalog& catalog) {
  using enum LightroomRecordKind;
  Rows rows(db,
            "SELECT i.id_local,i.id_global,i.masterImage,i.rating,i.pick,r.absolutePath,"
            "d.pathFromRoot,f.idx_filename,COUNT(*) OVER (PARTITION BY i.id_global) "
            "FROM Adobe_images i LEFT JOIN AgLibraryFile f ON f.id_local=i.rootFile "
            "LEFT JOIN AgLibraryFolder d ON d.id_local=f.folder "
            "LEFT JOIN AgLibraryRootFolder r ON r.id_local=d.rootFolder ORDER BY i.id_local");
  while (rows.Next()) {
    const auto id   = rows.Id(0);
    const auto uuid = rows.Text(1);
    const auto master =
        rows.Type(2) == SQLITE_NULL ? std::optional<std::int64_t>(0) : rows.Integer(2);
    if (!id || uuid.empty() || rows.Integer(8) != 1 || !master || *master < 0) {
      AddIssue(catalog, kPhoto, id, "Invalid photo or master identity");
      continue;
    }
    if (*master != 0) {
      AddIssue(catalog, kPhoto, id, "Lightroom virtual copy", *master,
               LightroomRecordProblem::kVirtualCopy);
      continue;
    }
    const auto folder = rows.TextValue(6);
    auto       path =
        folder ? OriginalPath(rows.Text(5), *folder, rows.Text(7)) : std::filesystem::path{};
    if (path.empty()) {
      AddIssue(catalog, kPhoto, id, "Missing or invalid Lightroom original path");
      continue;
    }
    const auto rating =
        rows.Type(3) == SQLITE_NULL ? std::optional<std::int64_t>(0) : rows.Integer(3);
    const auto pick = rows.Integer(4);
    if (!rating || *rating < 0 || *rating > 5 || !pick || *pick < -1 || *pick > 1) {
      catalog.issues.push_back({kPhoto, LightroomRecordProblem::kInvalidData, id, std::nullopt,
                                "Invalid Lightroom rating or flag", std::move(path)});
      continue;
    }
    auto flag = PhotoFlag::kUnflagged;
    if (*pick == 1) flag = PhotoFlag::kPicked;
    if (*pick == -1) flag = PhotoFlag::kMarkedForDeletion;
    catalog.photos.push_back({*id, std::string(uuid), std::move(path),
                              *rating > 0 ? std::optional(static_cast<int>(*rating)) : std::nullopt,
                              flag});
  }
}

using Collections = std::unordered_map<LightroomId, LightroomCollection>;

/// Select regular collections with a valid chain of parent sets. The remaining sets have no
/// in-scope descendants. Keep parent IDs so the Collection owner can create them parent first.
auto ReadCollections(sqlite3* db, LightroomCatalog& catalog) -> Collections {
  using enum LightroomRecordKind;
  using enum LightroomCollection::Kind;
  Collections                     collections;
  std::unordered_set<LightroomId> known_collections;
  Rows rows(db, "SELECT id_local,parent,name,creationId,systemOnly FROM AgLibraryCollection");
  while (rows.Next()) {
    const auto id = rows.Id(0);
    if (id) known_collections.insert(*id);
    const auto parent = rows.Integer(1);
    const auto name   = rows.Text(2);
    const auto type   = rows.Text(3);
    const auto system = rows.Integer(4);
    if (!id || name.empty() || (rows.Type(1) != SQLITE_NULL && (!parent || *parent < 0))) {
      AddIssue(catalog, kCollection, id, "Invalid Lightroom collection identity, name, or parent");
      continue;
    }
    const bool ordinary = system == 0 || rows.TextValue(4) == std::string_view{};
    if (!ordinary ||
        (type != "com.adobe.ag.library.collection" && type != "com.adobe.ag.library.group")) {
      AddIssue(catalog, kCollection, id, "Lightroom collection type is outside the import scope",
               std::nullopt, LightroomRecordProblem::kUnsupportedCollection);
      continue;
    }
    const auto kind = type == "com.adobe.ag.library.group" ? kSet : kRegular;
    collections.emplace(*id, LightroomCollection{*id, rows.Id(1), std::string(name), kind, {}});
  }

  std::unordered_set<LightroomId> keep;
  for (const auto& [id, collection] : collections) {
    if (collection.kind != kRegular) continue;
    std::unordered_set<LightroomId> parents;
    auto                            parent = collection.parent_id;
    while (parent) {
      const auto found = collections.find(*parent);
      if (found == collections.end() || found->second.kind != kSet ||
          !parents.insert(*parent).second)
        break;
      parent = found->second.parent_id;
    }
    if (parent) {
      AddIssue(catalog, kCollection, id, "Missing, invalid, or cyclic Lightroom collection parent",
               parent);
      continue;
    }
    keep.insert(id);
    keep.insert(parents.begin(), parents.end());
  }
  std::erase_if(collections, [&](const auto& entry) { return !keep.contains(entry.first); });

  Rows members(db,
               "SELECT collection,image FROM AgLibraryCollectionImage ORDER BY collection,image");
  while (members.Next()) {
    const auto collection_id = members.Id(0);
    const auto photo         = members.Id(1);
    if (!collection_id || !photo) {
      AddIssue(catalog, kCollection, collection_id, "Invalid Lightroom collection member IDs",
               photo);
      continue;
    }
    const auto found = collections.find(*collection_id);
    if (found == collections.end()) {
      if (!known_collections.contains(*collection_id)) {
        AddIssue(catalog, kCollection, collection_id,
                 "Lightroom collection membership has no collection", photo);
      }
      continue;
    }
    auto& collection = found->second;
    if (collection.kind == kSet ||
        (!collection.photos.empty() && collection.photos.back() == *photo)) {
      AddIssue(catalog, kCollection, collection_id, "Unexpected Lightroom collection membership",
               photo);
      continue;
    }
    collection.photos.push_back(*photo);
  }
  return collections;
}

/// Only the columns and their scope differ between the two Lightroom stack families.
void ReadStacks(sqlite3* db, LightroomCatalog& catalog, const Collections& collections,
                LightroomRecordKind kind, const char* header_sql, const char* member_sql) {
  struct Members {
    std::vector<LightroomId>        photos;
    std::optional<double>           last_position;
    std::unordered_set<LightroomId> unique_photos;
    bool                            invalid = false;
  };
  const bool collection_stack = kind == LightroomRecordKind::kCollectionStack;
  std::unordered_map<LightroomId, Members> members_by_stack;
  Rows                                     member_rows(db, member_sql);
  while (member_rows.Next()) {
    const auto stack    = member_rows.Id(0);
    const auto photo    = member_rows.Id(1);
    const auto position = member_rows.Position(2);
    if (!stack) {
      AddIssue(catalog, kind, stack, "Missing or invalid Lightroom stack ID", photo);
      continue;
    }
    auto& list = members_by_stack[*stack];
    if (!photo || !position || position == list.last_position ||
        !list.unique_photos.insert(*photo).second || member_rows.Integer(3) != 1) {
      list.invalid = true;
      AddIssue(catalog, kind, stack, "Invalid or duplicate Lightroom stack member or position",
               photo);
      continue;
    }
    list.last_position = position;
    list.photos.push_back(*photo);
  }

  Rows headers(db, header_sql);
  while (headers.Next()) {
    const auto id         = headers.Id(0);
    const auto uuid       = headers.Text(1);
    const auto cover      = headers.Id(2);
    const auto count      = headers.Id(3);
    const auto collection = headers.Id(4);
    auto members = id ? members_by_stack.extract(*id) : decltype(members_by_stack)::node_type{};
    if (!id || uuid.empty() || !cover || !count || *count < 2 || headers.Integer(5) != 1 ||
        members.empty() || members.mapped().invalid ||
        static_cast<std::uint64_t>(*count) != members.mapped().photos.size() ||
        !members.mapped().unique_photos.contains(*cover)) {
      AddIssue(catalog, kind, id, "Invalid Lightroom stack header, cover, or member list", cover);
      continue;
    }
    if (collection_stack) {
      const auto found = collection ? collections.find(*collection) : collections.end();
      if (found == collections.end() || found->second.kind != LightroomCollection::Kind::kRegular ||
          !std::ranges::all_of(members.mapped().photos, [&](LightroomId photo) {
            return std::ranges::binary_search(found->second.photos, photo);
          })) {
        AddIssue(catalog, kind, id, "Stack members must belong to the same regular collection",
                 collection);
        continue;
      }
    }
    catalog.stacks.push_back(
        {*id, std::string(uuid), collection, *cover, std::move(members.mapped().photos)});
  }
  for (const auto& [id, members_without_header] : members_by_stack) {
    AddIssue(catalog, kind, id, "Lightroom stack members have no stack header");
  }
}

}  // namespace

auto ReadLightroomCatalog(const std::filesystem::path& path) -> LightroomCatalog {
  const auto utf8   = path.u8string();
  sqlite3*   handle = nullptr;
  const auto status = sqlite3_open_v2(reinterpret_cast<const char*>(utf8.c_str()), &handle,
                                      SQLITE_OPEN_READONLY, nullptr);
  const Db   db(handle, sqlite3_close);
  if (status != SQLITE_OK) ReadError(db.get(), "Cannot open Lightroom catalog read-only");
  if (sqlite3_db_config(db.get(), SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK ||
      sqlite3_exec(db.get(), "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) {
    ReadError(db.get(), "Cannot start Lightroom catalog read");
  }

  LightroomCatalog catalog{};
  if (!HasTables(db.get(), {"Adobe_variablesTable", "Adobe_images", "AgLibraryFile",
                            "AgLibraryFolder", "AgLibraryRootFolder"})) {
    throw std::runtime_error("Missing required Lightroom catalog tables");
  }
  ReadIdentity(db.get(), catalog);
  ReadPhotos(db.get(), catalog);

  Collections collections;
  if (HasTables(db.get(), {"AgLibraryCollection", "AgLibraryCollectionImage"})) {
    collections = ReadCollections(db.get(), catalog);
  }

  if (HasTables(db.get(), {"AgLibraryFolderStack", "AgLibraryFolderStackData",
                           "AgLibraryFolderStackImage"})) {
    ReadStacks(db.get(), catalog, collections, LightroomRecordKind::kFolderStack,
               "SELECT s.id_local,s.id_global,d.stackParent,d.stackCount,NULL,"
               "COUNT(*) OVER (PARTITION BY s.id_global) FROM AgLibraryFolderStack s "
               "LEFT JOIN AgLibraryFolderStackData d ON d.stack=s.id_local ORDER BY s.id_local",
               "SELECT stack,image,position,1 FROM AgLibraryFolderStackImage ORDER BY "
               "stack,position,image");
  }
  if (HasTables(db.get(), {"AgLibraryCollectionStack", "AgLibraryCollectionStackData",
                           "AgLibraryCollectionStackImage"})) {
    ReadStacks(db.get(), catalog, collections, LightroomRecordKind::kCollectionStack,
               "SELECT s.id_local,s.id_global,d.stackParent,d.stackCount,s.collection,"
               "COUNT(*) OVER (PARTITION BY s.id_global) FROM AgLibraryCollectionStack s "
               "LEFT JOIN AgLibraryCollectionStackData d ON d.stack=s.id_local AND "
               "d.collection=s.collection ORDER BY s.id_local",
               "SELECT m.stack,m.image,m.position,m.collection=s.collection "
               "FROM AgLibraryCollectionStackImage m LEFT JOIN AgLibraryCollectionStack s "
               "ON s.id_local=m.stack ORDER BY m.stack,m.position,m.image");
  }
  for (auto& [id, collection] : collections) catalog.collections.push_back(std::move(collection));
  std::ranges::sort(catalog.collections, {}, &LightroomCollection::id);
  if (sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
    ReadError(db.get(), "Cannot finish Lightroom catalog read");
  }
  return catalog;
}

}  // namespace alcedo

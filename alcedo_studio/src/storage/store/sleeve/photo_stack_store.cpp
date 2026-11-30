//  Copyright 2026 Alcedo Studio contributors
//  SPDX-License-Identifier: GPL-3.0-only
//  Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "storage/store/sleeve/photo_stack_store.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "sleeve/sleeve_element/sleeve_element.hpp"
#include "storage/mapper/duckorm/duckdb_expr.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/mapper/duckorm/duckdb_statement.hpp"
#include "storage/mapper/sleeve/photo_stack_mapper.hpp"
#include "storage/store/sleeve/element_store.hpp"

namespace alcedo {
namespace {
namespace expr = duckorm::expr;

/// Minimal query outputs, scoped to the operation; never written back as stored stack state.
struct FileIdRow {
  std::int64_t file_id;
  using Columns = duckorm::RowColumns<&FileIdRow::file_id>;
};
struct StackIdRow {
  std::string stack_id;
  using Columns = duckorm::RowColumns<&StackIdRow::stack_id>;
};
struct StackHeaderRow {
  std::int64_t                cover_file_id;
  std::optional<std::int64_t> collection_id;
  using Columns =
      duckorm::RowColumns<&StackHeaderRow::cover_file_id, &StackHeaderRow::collection_id>;

  /// Read after ValidateStack has checked the saved Collection ID and its range.
  auto Scope() const -> PhotoStackScope {
    if (!collection_id) return std::nullopt;
    return static_cast<sl_element_id_t>(*collection_id);
  }
};

/// A Collection is an ordinary Folder distinct from the Library root and mounted folders.
void ValidateCollection(duckdb_connection conn, PhotoStackScope scope) {
  if (!scope) return;
  if (*scope == kLibraryRootFolderId ||
      !duckorm::select_int64(conn, {"SELECT id FROM Element WHERE id = ? AND type = ? "
                                    "AND mount_id IS NULL",
                                    {static_cast<std::int64_t>(*scope),
                                     static_cast<std::int64_t>(ElementType::FOLDER)}})) {
    throw std::invalid_argument("Photo stack scope must identify an editable Collection");
  }
}

/// Recheck the clicked File and its displayed membership on the operation's own connection.
auto ValidateOccurrence(duckdb_connection conn, const PhotoStackOccurrence& occurrence)
    -> PhotoStackScope {
  const auto scope = PhotoStackStore::ReadAlbumStackScope(conn, occurrence.album);
  const auto file  = static_cast<std::int64_t>(occurrence.file_id);
  const auto album = BuildScopedFileQuery(occurrence.album, expr::column_eq("e.id", file));
  if (!duckorm::select_int64(conn, {"SELECT e.id " + album.from_where_, album.binds_.binds_})) {
    throw std::invalid_argument("The selected photo is no longer in this album");
  }
  if (!occurrence.stack_id.empty()) {
    duckorm::SqlFragment membership{
        "SELECT m.file_id FROM PhotoStackMember m JOIN PhotoStack s USING (stack_id) "
        "WHERE m.file_id = ? AND m.stack_id = ? AND ",
        {file, std::string(occurrence.stack_id)}};
    membership.append(PhotoStackStore::ScopePredicate(scope));
    if (!duckorm::select_int64(conn, membership)) {
      throw std::invalid_argument("The selected photo is no longer in this stack in this album");
    }
  }
  return scope;
}

/// ID-addressed commands must refer to the same stack that supplied the clicked occurrence.
void ValidateStackOccurrence(duckdb_connection conn, const PhotoStackOccurrence* occurrence,
                             const std::string& stack_id) {
  if (!occurrence) return;
  if (occurrence->stack_id != stack_id) {
    throw std::invalid_argument("The selected occurrence does not identify this stack");
  }
  ValidateOccurrence(conn, *occurrence);
}

/// Resolve an interactive target or check the explicit scope supplied by a storage caller.
auto CommandScope(duckdb_connection conn, PhotoStackScope scope,
                  const PhotoStackOccurrence* occurrence) -> PhotoStackScope {
  if (occurrence) return ValidateOccurrence(conn, *occurrence);
  ValidateCollection(conn, scope);
  return scope;
}

/// Reject noncanonical UUID text without introducing a Qt dependency in storage.
void ValidateStackId(const std::string& id) {
  if (id.size() != 36) {
    throw std::invalid_argument("Photo stack ID must be a canonical UUID");
  }
  for (std::size_t i = 0; i < id.size(); ++i) {
    const bool valid = (i == 8 || i == 13 || i == 18 || i == 23)
                           ? id[i] == '-'
                           : ((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'));
    if (!valid) {
      throw std::invalid_argument("Photo stack ID must be a canonical UUID");
    }
  }
}

/// Preserve first occurrence of explicit targets, without copying an owner-held object.
auto UniqueFiles(std::span<const sl_element_id_t> ids) -> std::vector<sl_element_id_t> {
  std::unordered_set<sl_element_id_t> seen;
  std::vector<sl_element_id_t>        result;
  for (const auto id : ids) {
    if (seen.insert(id).second) {
      result.push_back(id);
    }
  }
  return result;
}

/// Check persisted BIGINT IDs before conversion to the application's File ID type.
auto FileId(std::int64_t id) -> sl_element_id_t {
  if (id < 0 || static_cast<std::uint64_t>(id) > std::numeric_limits<sl_element_id_t>::max()) {
    throw std::runtime_error("Photo stack contains a File ID outside the supported range");
  }
  return static_cast<sl_element_id_t>(id);
}

/// Read the cover first, then saved order. This also reads projects saved before cover moves
/// changed member positions, without mutating their rows during a read.
auto MemberIds(duckdb_connection conn, const std::string& id) -> std::vector<sl_element_id_t> {
  std::vector<sl_element_id_t> result;
  for (const auto& row : duckorm::query<FileIdRow>(
           conn,
           {"SELECT m.file_id FROM PhotoStackMember m JOIN PhotoStack s USING (stack_id) "
            "WHERE m.stack_id = ? ORDER BY (m.file_id = s.cover_file_id) DESC, m.member_order",
            {id}})) {
    result.push_back(FileId(row.file_id));
  }
  return result;
}

/// Apply an order of validated member IDs on the caller's transaction. Reinsert avoids unique
/// position conflicts during shifts. Only IDs are read; no photo or stack state is mirrored.
void WriteMemberOrder(duckdb_connection& conn, const std::string& stack,
                      std::span<const sl_element_id_t> ids) {
  PhotoStackMemberMapper members(conn);
  members.RemoveStack(stack);
  for (std::size_t i = 0; i < ids.size(); ++i)
    members.Insert(ids[i], stack, static_cast<std::int64_t>(i));
}

/// Require live Files with one Image binding, and a direct link when the scope is a Collection.
void ValidateFiles(duckdb_connection conn, std::span<const sl_element_id_t> ids,
                   PhotoStackScope scope = {}) {
  if (ids.empty()) {
    return;
  }
  auto query = expr::raw(
      "SELECT e.id FROM Element e JOIN FileImage fi ON fi.file_id = e.id "
      "LEFT JOIN Image i ON i.id = fi.image_id WHERE ");
  query.append(expr::in_list(expr::col("e.id"), ids));
  query.append(expr::raw(" AND e.type = "));
  query.append(expr::param(static_cast<std::int64_t>(ElementType::FILE)));
  if (scope) {
    query.sql_.append(
        " AND EXISTS (SELECT 1 FROM FolderContent fc WHERE fc.element_id = e.id "
        "AND fc.folder_id = ");
    query.append(expr::param(static_cast<std::int64_t>(*scope)));
    query.sql_.append(")");
  }
  query.append(expr::raw(" GROUP BY e.id HAVING COUNT(*) = 1 AND COUNT(i.id) = 1"));
  if (duckorm::query<FileIdRow>(conn, query).size() != ids.size()) {
    throw std::invalid_argument(
        "Photo stack target has no valid File image binding or Collection link");
  }
}

/// Check the same persisted invariants for one stack or every header, with one grouped query.
/// The caller holds the connection lock and transaction; this read never repairs stored rows.
void ValidateRelations(duckdb_connection conn, const std::string* stack_id = nullptr,
                       const duckorm::SqlFragment* stack_ids = nullptr) {
  auto query = expr::raw(
      "SELECT s.stack_id FROM PhotoStack s LEFT JOIN PhotoStackMember m "
      "ON m.stack_id = s.stack_id "
      "LEFT JOIN Element c ON c.id = s.collection_id "
      "LEFT JOIN FolderContent fc ON fc.folder_id = s.collection_id AND fc.element_id = m.file_id "
      "LEFT JOIN (SELECT b.file_id, b.stack_id, h.collection_id FROM PhotoStackMember b "
      "JOIN PhotoStack h ON h.stack_id = b.stack_id) other ON other.file_id = m.file_id "
      "AND other.collection_id IS NOT DISTINCT FROM s.collection_id "
      "AND other.stack_id <> s.stack_id");
  if (stack_id) {
    query.append(expr::raw(" WHERE s.stack_id = "));
    query.append(expr::param(*stack_id));
  }
  if (stack_ids) {
    query.sql_.append(" WHERE s.stack_id IN (");
    query.append(*stack_ids);
    query.sql_.append(")");
  }
  query.append(expr::raw(
      " GROUP BY s.stack_id, s.cover_file_id, s.collection_id HAVING COUNT(m.file_id) < 2 "
      "OR COUNT(DISTINCT m.member_order) <> COUNT(m.file_id) OR MIN(m.member_order) < 0 "
      "OR COUNT(*) FILTER (WHERE m.file_id = s.cover_file_id) <> 1 "
      "OR COUNT(*) FILTER (WHERE m.file_id < 0 OR m.file_id > "));
  query.append(expr::param(static_cast<std::int64_t>(std::numeric_limits<sl_element_id_t>::max())));
  query.append(
      expr::raw(") > 0 OR COUNT(*) FILTER (WHERE NOT EXISTS (SELECT 1 FROM Element e "
                "JOIN FileImage fi ON fi.file_id = e.id LEFT JOIN Image i ON i.id = fi.image_id "
                "WHERE e.id = m.file_id AND e.type = "));
  query.append(expr::param(static_cast<std::int64_t>(ElementType::FILE)));
  query.sql_.append(
      " GROUP BY e.id HAVING COUNT(*) = 1 AND COUNT(i.id) = 1)) > 0 "
      "OR (s.collection_id IS NOT NULL AND (s.collection_id <= 0 "
      "OR s.collection_id > ");
  query.append(expr::param(static_cast<std::int64_t>(std::numeric_limits<sl_element_id_t>::max())));
  query.sql_.append(
      " OR COUNT(*) FILTER (WHERE c.id IS NULL OR c.mount_id IS NOT NULL OR fc.element_id IS NULL "
      "OR c.type IS DISTINCT FROM ");
  query.append(expr::param(static_cast<std::int64_t>(ElementType::FOLDER)));
  query.sql_.append(") > 0)) OR COUNT(other.stack_id) > 0 ORDER BY s.stack_id LIMIT 1");
  const auto invalid = duckorm::query<StackIdRow>(conn, query);
  if (!invalid.empty()) {
    throw std::runtime_error("Invalid persisted photo stack relation: " + invalid.front().stack_id);
  }
}

/// Validate the complete affected relation and return its saved cover and owning Collection ID.
auto ValidateStack(duckdb_connection conn, const std::string& id) -> StackHeaderRow {
  ValidateStackId(id);
  const auto header = duckorm::query_one<StackHeaderRow>(
      conn, {"SELECT cover_file_id, collection_id FROM PhotoStack WHERE stack_id = ?", {id}});
  if (!header) {
    throw std::invalid_argument("Unknown photo stack: " + id);
  }
  ValidateRelations(conn, &id);
  return *header;
}

/// Find and validate source stacks before mutation. An empty predicate covers all scopes.
auto SourceStacks(duckdb_connection conn, std::span<const sl_element_id_t> ids,
                  const duckorm::SqlFragment& scope = {}) -> std::vector<std::string> {
  std::vector<std::string> result;
  if (!ids.empty()) {
    auto query = expr::raw(
        "SELECT DISTINCT m.stack_id FROM PhotoStackMember m "
        "LEFT JOIN PhotoStack s ON s.stack_id = m.stack_id WHERE ");
    query.append(expr::in_list(expr::col("m.file_id"), ids));
    if (!scope.empty()) {
      query.sql_.append(" AND ");
      query.append(scope);
    }
    query.sql_.append(" ORDER BY m.stack_id");
    for (auto& row : duckorm::query<StackIdRow>(conn, query)) {
      ValidateStack(conn, row.stack_id);
      result.push_back(std::move(row.stack_id));
    }
  }
  return result;
}

/// Own one command's result and deduplication indices. Each ID is inserted once, without
/// rebuilding an index of previous output. No connection or live stack state is retained.
class PhotoStackChangeBuilder {
 public:
  explicit PhotoStackChangeBuilder(std::string stack_id = {}) {
    change_.stack_id = std::move(stack_id);
  }

  /// Capture affected saved members before a membership may disappear, in first-use order.
  void RecordStack(duckdb_connection conn, const std::string& id) {
    if (!stack_ids_.insert(id).second) {
      return;
    }
    change_.changed_stack_ids.push_back(id);
    for (const auto file : MemberIds(conn, id)) {
      RecordFile(file);
    }
  }

  /// Include an explicit new or moved File once in the command's ordered output.
  void RecordFile(sl_element_id_t file) {
    if (file_ids_.insert(file).second) {
      change_.changed_file_ids.push_back(file);
    }
  }

  /// Transfer the completed result to the transaction caller; call only once per command.
  auto Finish() -> PhotoStackChange { return std::move(change_); }

 private:
  PhotoStackChange                    change_;
  std::unordered_set<std::string>     stack_ids_;
  std::unordered_set<sl_element_id_t> file_ids_;
};

/// Repair a source after explicit removal, within the caller's still-uncommitted transaction.
void RepairStack(duckdb_connection& conn, const std::string& id) {
  const auto       count = duckorm::select_int64(
                               conn, {"SELECT COUNT(*) FROM PhotoStackMember WHERE stack_id = ?", {id}})
                               .value();
  PhotoStackMapper stacks(conn);
  if (count < 2) {
    PhotoStackMemberMapper(conn).RemoveStack(id);
    stacks.Remove(id);
  } else {
    const auto retained_cover =
        duckorm::select_int64(
            conn,
            {"SELECT COUNT(*) FROM PhotoStack s JOIN PhotoStackMember m "
             "ON m.stack_id = s.stack_id AND m.file_id = s.cover_file_id WHERE s.stack_id = ?",
             {id}})
            .value();
    if (retained_cover == 0) {
      stacks.SetCover(id,
                      FileId(duckorm::select_int64(
                                 conn, {"SELECT file_id FROM PhotoStackMember WHERE stack_id = ? "
                                        "ORDER BY member_order LIMIT 1",
                                        {id}})
                                 .value()));
    }
  }
}

/// Remove selected memberships and repair each already-validated source on one connection.
void Detach(duckdb_connection& conn, std::span<const sl_element_id_t> ids,
            const std::vector<std::string>& sources) {
  PhotoStackMemberMapper(conn).RemoveFiles(ids, sources);
  for (const auto& source : sources) {
    RepairStack(conn, source);
  }
}

/// Scope connection, serialization, and transaction to one owner operation; publish after commit.
template <typename Operation>
auto InTransaction(Database& database, Operation operation) {
  auto                 guard = database.GetConnectionGuard();
  auto                 lock  = guard.Lock();
  duckorm::Transaction transaction(guard.conn_);
  auto                 result = operation(guard.conn_);
  transaction.commit();
  return result;
}
}  // namespace

auto PhotoStackStore::ScopePredicate(PhotoStackScope scope) -> duckorm::SqlFragment {
  return scope ? expr::column_eq("s.collection_id", static_cast<std::int64_t>(*scope))
               : expr::raw("s.collection_id IS NULL");
}

auto PhotoStackStore::FindImportOverlap(duckdb_connection&               connection,
                                        std::span<const sl_element_id_t> members,
                                        sl_element_id_t cover, PhotoStackScope scope)
    -> std::optional<std::string> {
  const auto stacks = SourceStacks(connection, members, ScopePredicate(scope));
  if (stacks.empty()) return std::nullopt;
  if (stacks.size() != 1) return std::string{};
  const auto& id          = stacks.front();
  const auto  saved_cover = duckorm::select_int64(
      connection, {"SELECT cover_file_id FROM PhotoStack WHERE stack_id = ?", {id}});
  if (saved_cover != cover) return std::string{};
  const auto saved = duckorm::query<FileIdRow>(
      connection,
      {"SELECT file_id FROM PhotoStackMember WHERE stack_id = ? ORDER BY member_order", {id}});
  if (std::ranges::equal(saved, members, {}, &FileIdRow::file_id)) return id;
  return std::string{};
}

void PhotoStackStore::InsertImportedStack(duckdb_connection&               connection,
                                          const std::string&               stack_id,
                                          std::span<const sl_element_id_t> members,
                                          sl_element_id_t cover, PhotoStackScope scope) {
  ValidateStackId(stack_id);
  if (members.size() < 2 || UniqueFiles(members).size() != members.size() ||
      std::ranges::find(members, cover) == members.end()) {
    throw std::invalid_argument("Invalid imported photo stack");
  }
  ValidateCollection(connection, scope);
  ValidateFiles(connection, members, scope);
  if (FindImportOverlap(connection, members, cover, scope)) {
    throw std::invalid_argument("An imported photo already belongs to a stack in this scope");
  }
  PhotoStackMapper(connection).Insert(stack_id, cover, scope);
  PhotoStackMemberMapper mapper(connection);
  for (std::size_t i = 0; i < members.size(); ++i) {
    mapper.Insert(members[i], stack_id, static_cast<std::int64_t>(i));
  }
}

auto PhotoStackStore::ReadAlbumStackScope(duckdb_connection connection, AlbumScope album)
    -> PhotoStackScope {
  const auto folder = album.FolderId();
  if (folder == kLibraryRootFolderId) return std::nullopt;
  const auto imported = duckorm::scalar<bool>(
      connection, {"SELECT e.mount_id IS NULL AND EXISTS (SELECT 1 FROM LightroomImportIdentity "
                   "WHERE object_kind = 'collection' AND alcedo_object_id = ?) "
                   "FROM Element e WHERE e.id = ? AND e.type = ?",
                   {std::to_string(folder), static_cast<std::int64_t>(folder),
                    static_cast<std::int64_t>(ElementType::FOLDER)}});
  if (!imported) throw std::invalid_argument("The photo stack album is no longer available");
  if (*imported) return folder;
  return std::nullopt;
}

auto PhotoStackStore::CreateStack(const std::string&               stack_id,
                                  std::span<const sl_element_id_t> file_ids,
                                  sl_element_id_t cover_file_id, PhotoStackScope scope,
                                  PhotoStackCreateMode mode, const PhotoStackOccurrence* occurrence)
    -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    ValidateStackId(stack_id);
    if (mode != PhotoStackCreateMode::kMoveMembers &&
        mode != PhotoStackCreateMode::kPreserveStacks) {
      throw std::invalid_argument("Unknown photo stack creation mode");
    }
    auto ids = UniqueFiles(file_ids);
    if (ids.size() < 2 || std::find(ids.begin(), ids.end(), cover_file_id) == ids.end()) {
      throw std::invalid_argument("A photo stack requires two unique Files and a selected cover");
    }
    scope = CommandScope(conn, scope, occurrence);
    ValidateFiles(conn, ids, scope);
    if (duckorm::select_int64(conn,
                              {"SELECT COUNT(*) FROM PhotoStack WHERE stack_id = ?", {stack_id}})
            .value() != 0) {
      throw std::invalid_argument("Photo stack ID already exists: " + stack_id);
    }
    const auto cover = std::find(ids.begin(), ids.end(), cover_file_id);
    std::rotate(ids.begin(), cover, std::next(cover));
    const auto sources = SourceStacks(conn, ids, ScopePredicate(scope));
    if (sources.size() == 1) {
      const auto current = MemberIds(conn, sources.front());
      bool       same    = current == ids;
      if (!same && mode == PhotoStackCreateMode::kMoveMembers && current.size() == ids.size()) {
        const std::unordered_set<sl_element_id_t> current_ids(current.begin(), current.end());
        same =
            std::all_of(ids.begin(), ids.end(), [&](auto id) { return current_ids.contains(id); });
      }
      if (same) {
        return PhotoStackChange{.stack_id = sources.front()};
      }
    }
    if (mode == PhotoStackCreateMode::kPreserveStacks && !sources.empty()) {
      throw std::invalid_argument("A photo already belongs to another stack in this scope");
    }
    PhotoStackChangeBuilder change(stack_id);
    for (const auto& source : sources) {
      change.RecordStack(conn, source);
    }
    Detach(conn, ids, sources);
    PhotoStackMapper(conn).Insert(stack_id, cover_file_id, scope);
    PhotoStackMemberMapper members(conn);
    for (std::size_t i = 0; i < ids.size(); ++i) {
      members.Insert(ids[i], stack_id, static_cast<std::int64_t>(i));
    }
    change.RecordStack(conn, stack_id);
    return change.Finish();
  });
}

auto PhotoStackStore::AddMembers(const std::string&               stack_id,
                                 std::span<const sl_element_id_t> file_ids,
                                 const PhotoStackOccurrence*      occurrence) -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    ValidateStackOccurrence(conn, occurrence, stack_id);
    const auto scope = ValidateStack(conn, stack_id).Scope();
    auto ids = UniqueFiles(file_ids);
    ValidateFiles(conn, ids, scope);
    const auto                                current = MemberIds(conn, stack_id);
    const std::unordered_set<sl_element_id_t> current_ids(current.begin(), current.end());
    std::erase_if(ids, [&](auto id) { return current_ids.contains(id); });
    if (ids.empty()) {
      return PhotoStackChange{.stack_id = stack_id};
    }
    const auto sources = SourceStacks(conn, ids, ScopePredicate(scope));
    const auto last =
        duckorm::select_int64(
            conn, {"SELECT MAX(member_order) FROM PhotoStackMember WHERE stack_id = ?", {stack_id}})
            .value();
    if (ids.size() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - last)) {
      throw std::invalid_argument("Photo stack member order exceeds the supported range");
    }
    PhotoStackChangeBuilder change(stack_id);
    change.RecordStack(conn, stack_id);
    for (const auto& source : sources) {
      change.RecordStack(conn, source);
    }
    Detach(conn, ids, sources);
    PhotoStackMemberMapper              members(conn);
    auto                                order = last;
    for (const auto id : ids) {
      members.Insert(id, stack_id, ++order);
      change.RecordFile(id);
    }
    return change.Finish();
  });
}

auto PhotoStackStore::RemoveMembers(std::span<const sl_element_id_t> file_ids,
                                    PhotoStackScope scope, const PhotoStackOccurrence* occurrence)
    -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    const auto ids = UniqueFiles(file_ids);
    scope          = CommandScope(conn, scope, occurrence);
    ValidateFiles(conn, ids, scope);
    const auto              sources = SourceStacks(conn, ids, ScopePredicate(scope));
    PhotoStackChangeBuilder change;
    for (const auto& source : sources) {
      change.RecordStack(conn, source);
    }
    Detach(conn, ids, sources);
    return change.Finish();
  });
}

auto PhotoStackStore::UngroupStack(const std::string&          stack_id,
                                   const PhotoStackOccurrence* occurrence) -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    ValidateStackOccurrence(conn, occurrence, stack_id);
    ValidateStack(conn, stack_id);
    PhotoStackChangeBuilder change(stack_id);
    change.RecordStack(conn, stack_id);
    PhotoStackMemberMapper(conn).RemoveStack(stack_id);
    PhotoStackMapper(conn).Remove(stack_id);
    return change.Finish();
  });
}

auto PhotoStackStore::SetCover(const std::string& stack_id, sl_element_id_t file_id,
                               const PhotoStackOccurrence* occurrence) -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    ValidateStackOccurrence(conn, occurrence, stack_id);
    const auto cover  = FileId(ValidateStack(conn, stack_id).cover_file_id);
    auto       ids    = MemberIds(conn, stack_id);
    const auto member = std::find(ids.begin(), ids.end(), file_id);
    if (member == ids.end()) {
      throw std::invalid_argument("Photo stack cover must belong to that stack");
    }
    PhotoStackChangeBuilder change(stack_id);
    if (cover != file_id) {
      change.RecordStack(conn, stack_id);
      std::rotate(ids.begin(), member, std::next(member));
      WriteMemberOrder(conn, stack_id, ids);
      PhotoStackMapper(conn).SetCover(stack_id, file_id);
    }
    return change.Finish();
  });
}

auto PhotoStackStore::MoveMember(sl_element_id_t file_id, PhotoStackMove direction,
                                 PhotoStackScope scope, const PhotoStackOccurrence* occurrence)
    -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    if (direction != PhotoStackMove::kEarlier && direction != PhotoStackMove::kLater) {
      throw std::invalid_argument("Unknown photo stack move direction");
    }
    const std::array ids{file_id};
    if (occurrence && occurrence->file_id != file_id)
      throw std::invalid_argument("The selected occurrence does not identify this photo");
    scope = CommandScope(conn, scope, occurrence);
    ValidateFiles(conn, ids, scope);
    const auto sources = SourceStacks(conn, ids, ScopePredicate(scope));
    if (sources.empty()) {
      return PhotoStackChange{};
    }
    const auto&             stack_id = sources.front();
    PhotoStackChangeBuilder change(stack_id);
    auto                    ordered = MemberIds(conn, stack_id);
    auto       index = static_cast<std::size_t>(std::find(ordered.begin(), ordered.end(), file_id) -
                                                ordered.begin());
    if ((direction == PhotoStackMove::kEarlier && index == 0) ||
        (direction == PhotoStackMove::kLater && index + 1 == ordered.size())) {
      return change.Finish();
    }
    const auto neighbor = direction == PhotoStackMove::kEarlier ? index - 1 : index + 1;
    change.RecordStack(conn, stack_id);
    std::swap(ordered[index], ordered[neighbor]);
    WriteMemberOrder(conn, stack_id, ordered);
    PhotoStackMapper(conn).SetCover(stack_id, ordered.front());
    return change.Finish();
  });
}

auto PhotoStackStore::SplitStack(const std::string& stack_id, const std::string& new_stack_id,
                                 sl_element_id_t file_id, const PhotoStackOccurrence* occurrence)
    -> PhotoStackChange {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    ValidateStackOccurrence(conn, occurrence, stack_id);
    const auto scope = ValidateStack(conn, stack_id).Scope();
    ValidateStackId(new_stack_id);
    const auto members = MemberIds(conn, stack_id);
    const auto first   = std::find(members.begin(), members.end(), file_id);
    if (first == members.end())
      throw std::invalid_argument("Photo stack split point must belong to the stack");
    PhotoStackChangeBuilder change(stack_id);
    if (first == members.begin()) return change.Finish();
    if (duckorm::select_int64(
            conn, {"SELECT COUNT(*) FROM PhotoStack WHERE stack_id = ?", {new_stack_id}})
            .value() != 0)
      throw std::invalid_argument("Photo stack ID already exists: " + new_stack_id);
    const auto right = std::span<const sl_element_id_t>(members).subspan(first - members.begin());
    change.RecordStack(conn, stack_id);
    PhotoStackMemberMapper mapper(conn);
    const std::span        source(&stack_id, 1);
    mapper.RemoveFiles(right, source);
    RepairStack(conn, stack_id);
    if (right.size() >= 2) {
      PhotoStackMapper(conn).Insert(new_stack_id, file_id, scope);
      for (size_t i = 0; i < right.size(); ++i)
        mapper.Insert(right[i], new_stack_id, static_cast<int64_t>(i));
      change.RecordStack(conn, new_stack_id);
    }
    return change.Finish();
  });
}

auto PhotoStackStore::ReadActionOptions(std::span<const sl_element_id_t> ids,
                                        const std::string& stack, sl_element_id_t clicked,
                                        const PhotoStackOccurrence* occurrence)
    -> PhotoStackActionOptions {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    const auto scope = occurrence ? ValidateOccurrence(conn, *occurrence) : PhotoStackScope{};
    auto files = UniqueFiles(ids);
    ValidateFiles(conn, files, scope);
    PhotoStackActionOptions options;
    options.group = files.size() >= 2;
    if (!files.empty()) {
      const auto stacks = SourceStacks(conn, files, ScopePredicate(scope));
      options.remove    = !stacks.empty();
      if (stacks.size() == 1) {
        auto members = MemberIds(conn, stacks.front());
        auto sorted  = files;
        std::sort(members.begin(), members.end());
        std::sort(sorted.begin(), sorted.end());
        if (sorted == members) options.group = false;
      }
    }
    if (!stack.empty()) {
      ValidateRelations(conn, &stack);
      const auto members = MemberIds(conn, stack);
      options.add        = std::any_of(files.begin(), files.end(), [&](auto file) {
        return std::find(members.begin(), members.end(), file) == members.end();
      });
      const auto member  = std::find(members.begin(), members.end(), clicked);
      options.split      = member != members.end() && member != members.begin();
      if (files.size() == 1 && files.front() == clicked && member != members.end()) {
        options.earlier = member != members.begin();
        options.later   = std::next(member) != members.end();
      }
    }
    return options;
  });
}

auto PhotoStackStore::OrderCommandFiles(std::span<const sl_element_id_t> ids, AlbumScope album)
    -> std::vector<sl_element_id_t> {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    const auto scope = ReadAlbumStackScope(conn, album);
    auto files = UniqueFiles(ids);
    ValidateFiles(conn, files, scope);
    auto query = expr::raw(
        "SELECT e.id FROM Element e LEFT JOIN (SELECT m.file_id, m.stack_id, m.member_order, "
        "s.cover_file_id FROM PhotoStackMember m JOIN PhotoStack s USING (stack_id) "
        "WHERE ");
    query.append(ScopePredicate(scope));
    query.sql_.append(") m ON m.file_id = e.id WHERE ");
    query.append(expr::in_list(expr::col("e.id"), std::span<const sl_element_id_t>(files)));
    query.sql_.append(
        " ORDER BY m.stack_id NULLS LAST, "
        "(m.file_id = m.cover_file_id) DESC, m.member_order, e.id");
    std::vector<sl_element_id_t> result;
    for (const auto& row : duckorm::query<FileIdRow>(conn, query))
      result.push_back(FileId(row.file_id));
    return result;
  });
}

auto PhotoStackStore::ReadMemberIds(const std::string& stack_id, std::optional<AlbumScope> album)
    -> std::vector<sl_element_id_t> {
  return InTransaction(database_, [&](duckdb_connection& conn) {
    const auto header = ValidateStack(conn, stack_id);
    if (album && header.Scope() != ReadAlbumStackScope(conn, *album))
      throw std::invalid_argument("The selected stack is outside this album's stack layout");
    return MemberIds(conn, stack_id);
  });
}

void PhotoStackStore::ValidateAll() {
  auto                 guard = database_.GetConnectionGuard();
  auto                 lock  = guard.Lock();
  duckorm::Transaction transaction(guard.conn_);
  ValidateAll(guard.conn_);
  transaction.commit();
}

void PhotoStackStore::ValidateAll(duckdb_connection& connection) {
  const auto orphan = duckorm::query<StackIdRow>(
      connection, expr::raw("SELECT m.stack_id FROM PhotoStackMember m LEFT JOIN PhotoStack s "
                            "ON s.stack_id = m.stack_id WHERE s.stack_id IS NULL LIMIT 1"));
  if (!orphan.empty()) {
    throw std::runtime_error("Photo stack membership has no saved stack: " +
                             orphan.front().stack_id);
  }
  for (const auto& row :
       duckorm::query<StackIdRow>(connection, expr::raw("SELECT stack_id FROM PhotoStack"))) {
    try {
      ValidateStackId(row.stack_id);
    } catch (const std::invalid_argument& error) {
      throw std::runtime_error("Invalid persisted photo stack ID: " + row.stack_id + ": " +
                               error.what());
    }
  }
  ValidateRelations(connection);
}

void PhotoStackStore::RemoveFileMemberships(duckdb_connection&               connection,
                                            std::span<const sl_element_id_t> file_ids) {
  const auto sources = SourceStacks(connection, file_ids);
  Detach(connection, file_ids, sources);
}

void PhotoStackStore::RemoveCollectionMemberships(duckdb_connection&               connection,
                                                  sl_element_id_t                  collection_id,
                                                  std::span<const sl_element_id_t> file_ids) {
  const auto sources = SourceStacks(connection, file_ids, ScopePredicate(collection_id));
  Detach(connection, file_ids, sources);
}

void PhotoStackStore::RemoveCollectionStacks(duckdb_connection&               connection,
                                             std::span<const sl_element_id_t> collection_ids) {
  if (collection_ids.empty()) return;
  auto query = expr::raw("SELECT stack_id FROM PhotoStack WHERE ");
  query.append(expr::in_list(expr::col("collection_id"), collection_ids));
  const auto rows = duckorm::query<StackIdRow>(connection, query);
  for (const auto& row : rows) ValidateStack(connection, row.stack_id);
  PhotoStackMemberMapper members(connection);
  PhotoStackMapper       stacks(connection);
  for (const auto& row : rows) {
    members.RemoveStack(row.stack_id);
    stacks.Remove(row.stack_id);
  }
}

void PhotoStackStore::ValidateFileStacks(duckdb_connection&          connection,
                                         const duckorm::SqlFragment& file_ids,
                                         PhotoStackScope             scope) {
  auto ids = expr::raw(
      "SELECT DISTINCT m.stack_id FROM PhotoStackMember m LEFT JOIN PhotoStack s "
      "ON s.stack_id = m.stack_id WHERE ");
  ids.append(ScopePredicate(scope));
  ids.sql_.append(" AND m.file_id IN (");
  ids.append(file_ids);
  ids.sql_.append(")");
  auto headers = expr::raw("SELECT selected.stack_id FROM (");
  headers.append(ids);
  headers.sql_.append(
      ") selected LEFT JOIN PhotoStack s ON s.stack_id = selected.stack_id "
      "WHERE s.stack_id IS NULL LIMIT 1");
  if (const auto orphan = duckorm::query<StackIdRow>(connection, headers); !orphan.empty()) {
    throw std::runtime_error("Photo stack membership has no saved stack: " +
                             orphan.front().stack_id);
  }
  for (const auto& row : duckorm::query<StackIdRow>(connection, ids)) {
    try {
      ValidateStackId(row.stack_id);
    } catch (const std::invalid_argument& error) {
      throw std::runtime_error("Invalid persisted photo stack ID: " + row.stack_id + ": " +
                               error.what());
    }
  }
  ValidateRelations(connection, nullptr, &ids);
}

}  // namespace alcedo

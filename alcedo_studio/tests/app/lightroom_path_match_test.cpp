// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#include "app/lightroom_path_match.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>

#include "sleeve/sleeve_element/sleeve_element.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/store/database.hpp"
#include "support/test_temp_directory.hpp"
#include "utils/string/convert.hpp"

namespace alcedo {
namespace {

class LightroomPathMatchTest : public ::testing::Test {
 protected:
  void AddBinding(std::int64_t id, const std::filesystem::path& path,
                  ElementType type = ElementType::FILE) {
    auto guard = database_.GetConnectionGuard();
    auto lock  = guard.Lock();
    duckorm::execute(guard.conn_, {"INSERT INTO Element(id,type) VALUES (?,?)",
                                   {id, static_cast<std::int64_t>(type)}});
    duckorm::execute(guard.conn_, {"INSERT INTO Image(id,image_path) VALUES (?,?)",
                                   {id, conv::ToBytes(path.wstring())}});
    duckorm::execute(guard.conn_, {"INSERT INTO FileImage VALUES (?,?)", {id, id}});
  }

  test::TestTempDirectory directory_;
  std::filesystem::path   db_path_ = directory_ / "project.db";
  Database                database_{db_path_};
  ElementStore            elements_{database_};
};

TEST_F(LightroomPathMatchTest, MatchesOfflineOriginalUsingItsStoredPath) {
  const auto path = directory_ / "session/Offline.dng";
  ASSERT_FALSE(std::filesystem::exists(path));
  AddBinding(401, path);
  LightroomCatalog catalog{};
#ifdef _WIN32
  const auto source = directory_ / "Session/extra/../OFFLINE.dng";
#else
  const auto source = directory_ / "session/extra/../Offline.dng";
#endif
  catalog.photos.push_back({21, "photo-id", source, 5, PhotoFlag::kPicked});

  const auto matches = MatchLightroomCatalogPaths(catalog, elements_);

  EXPECT_EQ(matches.ForPhoto(21).status, LightroomPathMatchStatus::kMatched);
  EXPECT_EQ(matches.ForPhoto(21).file_id, 401);
}

TEST_F(LightroomPathMatchTest, ReportsAmbiguousDestinationPathWithoutSelectingAFile) {
  const auto path = directory_ / "session/same.dng";
  AddBinding(401, path);
  AddBinding(402, path.parent_path() / "subfolder/../same.dng");
  LightroomCatalog catalog{};
  catalog.photos.push_back({21, "photo-id", path, 2, PhotoFlag::kUnflagged});

  const auto match = MatchLightroomCatalogPaths(catalog, elements_).ForPhoto(21);

  EXPECT_EQ(match.status, LightroomPathMatchStatus::kAmbiguousProjectPath);
  EXPECT_FALSE(match.file_id);
}

TEST_F(LightroomPathMatchTest, AnInvalidOriginalStillMakesItsClaimedCatalogPathAmbiguous) {
  const auto path = directory_ / "same.dng";
  AddBinding(401, path);
  LightroomCatalog catalog{};
  catalog.photos.push_back({21, "valid", path, 5, PhotoFlag::kUnflagged});
  catalog.issues.push_back({LightroomRecordKind::kPhoto, LightroomRecordProblem::kInvalidData, 22,
                            std::nullopt, "Invalid Lightroom rating or flag", path});

  const auto matches = MatchLightroomCatalogPaths(catalog, elements_);

  EXPECT_EQ(matches.ForPhoto(21).status, LightroomPathMatchStatus::kAmbiguousCatalogPath);
  EXPECT_FALSE(matches.ForPhoto(21).file_id);
  EXPECT_EQ(matches.ForPhoto(22).status, LightroomPathMatchStatus::kInvalidCatalogPhoto);
}

TEST_F(LightroomPathMatchTest, MapsUnresolvedCollectionAndStackMembersToSpecificReasons) {
  const auto path        = directory_ / "same.dng";
  const auto folder_path = directory_ / "folder.dng";
  AddBinding(401, path);
  AddBinding(402, folder_path, ElementType::FOLDER);
  LightroomCatalog catalog{};
  catalog.photos = {{21, "one", path, 5, PhotoFlag::kUnflagged},
                    {22, "two", path, 1, PhotoFlag::kPicked},
                    {23, "folder", folder_path, 4, PhotoFlag::kUnflagged}};
  catalog.issues = {
      {LightroomRecordKind::kPhoto, LightroomRecordProblem::kVirtualCopy, 24, 21, "Virtual copy"},
      {LightroomRecordKind::kPhoto, LightroomRecordProblem::kInvalidData, 25, std::nullopt,
       "Invalid path"}};
  catalog.collections.push_back(
      {8, std::nullopt, "Photos", LightroomCollection::Kind::kRegular, {21, 22, 23, 24, 25}});
  catalog.stacks.push_back({9, "stack-id", std::nullopt, 25, {25, 26}});

  const auto  matches = MatchLightroomCatalogPaths(catalog, elements_);
  const auto& members = catalog.collections.front().photos;
  using enum LightroomPathMatchStatus;
  EXPECT_EQ(matches.ForPhoto(members[0]).status, kAmbiguousCatalogPath);
  EXPECT_FALSE(matches.ForPhoto(members[0]).file_id);
  EXPECT_EQ(matches.ForPhoto(members[1]).status, kAmbiguousCatalogPath);
  EXPECT_FALSE(matches.ForPhoto(members[1]).file_id);
  EXPECT_EQ(matches.ForPhoto(members[2]).status, kUnmatched);
  EXPECT_EQ(matches.ForPhoto(members[3]).status, kVirtualCopy);
  EXPECT_EQ(matches.ForPhoto(members[4]).status, kInvalidCatalogPhoto);
  EXPECT_EQ(matches.ForPhoto(catalog.stacks.front().photos[1]).status, kMissingCatalogPhoto);
}

}  // namespace
}  // namespace alcedo

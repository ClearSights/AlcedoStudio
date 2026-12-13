//  Copyright 2025 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "storage/store/image/image_store.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "concurrency/thread_pool.hpp"
#include "image/image.hpp"
#include "storage/mapper/duckorm/duckdb_expr.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/mapper/image/image_mapper.hpp"
#include "utils/queue/queue.hpp"

namespace alcedo {
namespace {

struct PhotoFlagUpdateResult {
  int64_t image_id = 0;
  using Columns    = duckorm::RowColumns<&PhotoFlagUpdateResult::image_id>;
};

struct PhotoMarkRow {
  int64_t file_id;
  int64_t image_id;
  int32_t rating;
  int32_t flag;
  using Columns = duckorm::RowColumns<&PhotoMarkRow::file_id, &PhotoMarkRow::image_id,
                                      &PhotoMarkRow::rating, &PhotoMarkRow::flag>;
};

}  // namespace

/**
 * @brief Construct a new Image Controller:: Image Controller object
 *
 * @param guard
 */
ImageStore::ImageStore(ConnectionGuard&& guard)
    : guard_(std::move(guard)), image_mapper_(guard_.conn_) {}

/**
 * @brief Capture the image pool and insert the parameters into the database.
 *
 * @param image_pool
 */
void ImageStore::CaptureImagePool(std::shared_ptr<ImagePoolManager> image_pool) {
  ThreadPool                                 thread_pool{8};
  auto&                                      pool = image_pool->GetPool();
  ConcurrentBlockingQueue<ImageMapperParams> converted_params{348};
  for (auto& pool_val : pool) {
    auto img = pool_val.second;
    thread_pool.Submit(
        [img, &converted_params]() { converted_params.push_r(ImageMapper::ToParams(img)); });
  }

  auto db_lock = guard_.Lock();
  for (size_t i = 0; i < pool.size(); ++i) {
    auto result = converted_params.pop_r();
    image_mapper_.InsertParams(result);
  }
}

/**
 * @brief Add an image to the database.
 *
 * @param image
 */
void ImageStore::AddImage(std::shared_ptr<Image> image) {
  auto db_lock = guard_.Lock();
  image_mapper_.Insert(image);
}

void ImageStore::AddImages(std::span<const std::shared_ptr<Image>> images) {
  if (images.empty()) {
    return;
  }
  auto                 db_lock = guard_.Lock();
  duckorm::Transaction transaction(guard_.conn_);
  image_mapper_.InsertBatch(images);
  transaction.commit();
}

/**
 * @brief Remove an image by its ID.
 *
 * @param remove_id
 */
void ImageStore::RemoveImageById(uint32_t remove_id) {
  auto db_lock = guard_.Lock();
  image_mapper_.RemoveById(remove_id);
}

void ImageStore::RemoveImagesByIds(std::span<const image_id_t> remove_ids) {
  auto db_lock = guard_.Lock();
  image_mapper_.RemoveByIds(remove_ids);
}

void ImageStore::RemoveImagesWithoutFileBinding() {
  auto db_lock = guard_.Lock();
  image_mapper_.RemoveWhere(
      duckorm::expr::raw("NOT EXISTS (SELECT 1 FROM FileImage fi WHERE fi.image_id = Image.id)"));
}

void ImageStore::RemoveUnreferencedImagesInTransaction(duckdb_connection&          connection,
                                                       std::span<const image_id_t> ids) {
  const bool source_sizes =
      duckorm::select_int64(connection,
                            duckorm::expr::raw("SELECT count(*) FROM information_schema.tables "
                                               "WHERE table_name='ImageSourceSize'"))
          .value_or(0) != 0;
  for (auto id : ids) {
    if (duckorm::select_int64(
            connection,
            duckorm::expr::raw(std::format("SELECT count(*) FROM FileImage WHERE image_id={}", id)))
            .value() != 0) {
      continue;
    }
    if (source_sizes) {
      duckorm::execute(connection, duckorm::expr::raw(std::format(
                                       "DELETE FROM ImageSourceSize WHERE image_id={}", id)));
    }
    ImageMapper(connection).RemoveById(id);
  }
}

/**
 * @brief Remove an image by its type.
 *
 * @param type
 */
void ImageStore::RemoveImageByType(ImageType type) {
  auto db_lock = guard_.Lock();
  image_mapper_.RemoveWhere(
      duckorm::expr::column_eq("type", static_cast<std::int64_t>(static_cast<uint32_t>(type))));
}

void ImageStore::UpdateImage(const std::shared_ptr<Image> image) {
  auto db_lock = guard_.Lock();
  image_mapper_.Update(image, image->image_id_);
}

void ImageStore::SetPhotoFlag(image_id_t id, PhotoFlag flag) {
  auto lock  = guard_.Lock();
  auto query = duckorm::expr::raw("UPDATE Image SET photo_flag = ");
  query.append(duckorm::expr::param(static_cast<int64_t>(flag)));
  query.sql_.append(" WHERE id = ");
  query.append(duckorm::expr::param(static_cast<int64_t>(id)));
  query.sql_.append(" RETURNING id");
  if (!duckorm::query_one<PhotoFlagUpdateResult>(guard_.conn_, query)) {
    throw std::runtime_error("Cannot set the photo flag of a missing image");
  }
}

auto ImageStore::ReadPhotoMarks(duckdb_connection& connection)
    -> std::unordered_map<sl_element_id_t, StoredPhotoMarks> {
  std::unordered_map<sl_element_id_t, StoredPhotoMarks> result;
  for (const auto& row : duckorm::query<PhotoMarkRow>(
           connection, {"SELECT f.file_id, i.id, i.rating, i.photo_flag "
                        "FROM FileImage f JOIN Image i ON i.id = f.image_id",
                        {}})) {
    const auto flag = PhotoFlagFromCode(row.flag);
    if (!flag || row.rating < 0 || row.rating > 5 || !std::in_range<sl_element_id_t>(row.file_id) ||
        !std::in_range<image_id_t>(row.image_id)) {
      throw std::runtime_error("Invalid stored Library photo marks");
    }
    result.emplace(static_cast<sl_element_id_t>(row.file_id),
                   StoredPhotoMarks{static_cast<image_id_t>(row.image_id), row.rating, *flag});
  }
  return result;
}

void ImageStore::StagePhotoMarks(duckdb_connection&              connection,
                                 std::span<const PhotoMarkWrite> marks) {
  constexpr std::size_t chunk_size = duckorm::kMultiRowStatementRows;
  for (std::size_t begin = 0; begin < marks.size(); begin += chunk_size) {
    const auto  batch = marks.subspan(begin, std::min(chunk_size, marks.size() - begin));
    std::string sql =
        "UPDATE Image SET rating = COALESCE(v.rating, Image.rating), "
        "photo_flag = COALESCE(v.flag, Image.photo_flag), "
        "metadata = CASE WHEN v.rating IS NULL THEN Image.metadata ELSE "
        "json_merge_patch(COALESCE(Image.metadata, '{}'::JSON), "
        "json_object('Rating', v.rating)) END FROM (VALUES ";
    for (std::size_t i = 0; i < batch.size(); ++i)
      sql += i == 0 ? "(?::BIGINT, ?::INTEGER, ?::UTINYINT)"
                    : ", (?::BIGINT, ?::INTEGER, ?::UTINYINT)";
    sql += ") v(id, rating, flag) WHERE Image.id = v.id RETURNING Image.id";
    duckorm::Statement statement(connection, sql);
    idx_t              parameter = 1;
    for (const auto& change : batch) {
      statement.Bind(parameter++, static_cast<int64_t>(change.image_id));
      statement.Bind(parameter++, std::optional<int64_t>(change.rating));
      statement.Bind(parameter++, change.flag
                                      ? std::optional<int64_t>(static_cast<int64_t>(*change.flag))
                                      : std::nullopt);
    }
    const auto& updated = statement.Execute();
    if (updated.RowCount() != batch.size()) throw std::runtime_error("A Library Image is missing");
  }
}

void ImageStore::ApplyFieldEdit(image_id_t id, const std::function<void(Image&)>& edit) {
  auto lock = guard_.Lock();
  auto images = image_mapper_.GetImageById(id);
  if (images.empty()) {
    throw std::runtime_error("The Library image no longer exists");
  }
  edit(*images.front());
  image_mapper_.Update(images.front(), id);
}

void ImageStore::UpdateImages(
    std::span<const std::pair<image_id_t, std::shared_ptr<Image>>> updates) {
  if (updates.empty()) {
    return;
  }
  auto                 db_lock = guard_.Lock();
  duckorm::Transaction transaction(guard_.conn_);
  image_mapper_.UpdateBatch(updates);
  transaction.commit();
}

/**
 * @brief Get an image by its ID.
 *
 * @param id
 * @return std::shared_ptr<Image>
 */
auto ImageStore::GetImageById(image_id_t id) -> std::shared_ptr<Image> {
  auto db_lock = guard_.Lock();
  auto result  = image_mapper_.GetImageById(id);
  // Assume the id is unique
  if (result.empty()) {
    return nullptr;
  }
  auto img = result[0];
  img->MarkSyncState(ImageSyncState::SYNCED);
  return img;
}

/**
 * @brief Get images by their type.
 *
 * @param type
 * @return std::vector<std::shared_ptr<Image>>
 */
auto ImageStore::GetImageByType(ImageType type) -> std::vector<std::shared_ptr<Image>> {
  auto db_lock = guard_.Lock();
  return image_mapper_.GetImageByType(type);
}

/**
 * @brief Get images by their name.
 *
 * @param name
 * @return std::vector<std::shared_ptr<Image>>
 */
auto ImageStore::GetImageByName(const std::wstring& name)
    -> std::vector<std::shared_ptr<Image>> {
  auto db_lock = guard_.Lock();
  return image_mapper_.GetImageByName(name);
}

/**
 * @brief Get images by their path.
 *
 * @param path
 * @return std::vector<std::shared_ptr<Image>>
 */
auto ImageStore::GetImageByPath(const std::filesystem::path path)
    -> std::vector<std::shared_ptr<Image>> {
  auto db_lock = guard_.Lock();
  return image_mapper_.GetImageByPath(path);
}
};  // namespace alcedo

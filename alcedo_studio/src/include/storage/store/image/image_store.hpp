//  Copyright 2025 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "image/image.hpp"
#include "storage/image_pool/image_pool_manager.hpp"
#include "storage/mapper/image/image_mapper.hpp"
#include "storage/store/store_types.hpp"
#include "type/type.hpp"

namespace alcedo {
/// Minimal owner values for a Library File with a live Image binding.
struct StoredPhotoMarks {
  image_id_t image_id;
  int        rating;
  PhotoFlag  flag;
};

/// Explicit fields to change. Missing fields stay as stored.
struct PhotoMarkWrite {
  image_id_t               image_id;
  std::optional<int>       rating;
  std::optional<PhotoFlag> flag;
  bool                     operator==(const PhotoMarkWrite&) const = default;
};

class ImageStore {
 private:
  ConnectionGuard guard_;
  ImageMapper    image_mapper_;

 public:
  ImageStore(ConnectionGuard&& guard);
  void CaptureImagePool(const std::shared_ptr<ImagePoolManager> image_pool);
  void AddImage(const std::shared_ptr<Image> image);
  // Bulk-insert a batch of images in a single transaction. Callers that persist more
  // than one image (e.g. import sync) should prefer this over the per-row AddImage,
  // since one transaction for N rows is dramatically cheaper in DuckDB than N.
  void AddImages(std::span<const std::shared_ptr<Image>> images);
  void RemoveImageById(const image_id_t remove_id);
  void RemoveImagesByIds(std::span<const image_id_t> remove_ids);
  /// Delete every Image row that no FileImage row references. Such a row belongs to no
  /// library file, so nothing can display or edit it. Runs one DELETE under the connection
  /// lock; throws when DuckDB rejects the statement.
  void RemoveImagesWithoutFileBinding();
  /// Remove only the nominated Images whose last file binding is gone, including optional
  /// source identities. The caller owns the connection, database lock, and transaction.
  static void RemoveUnreferencedImagesInTransaction(duckdb_connection&          connection,
                                                    std::span<const image_id_t> ids);
  void RemoveImageByType(const ImageType type);

  void UpdateImage(const std::shared_ptr<Image> image);

  /// Write the flag of a stored image. Throws when SQL fails or the image does not exist.
  void SetPhotoFlag(image_id_t id, PhotoFlag flag);
  /// Read the File-to-Image mark projection on the caller's locked project connection.
  static auto ReadPhotoMarks(duckdb_connection& connection)
      -> std::unordered_map<sl_element_id_t, StoredPhotoMarks>;
  /// Write only the supplied marks and their stored display metadata on a shared transaction.
  static void StagePhotoMarks(duckdb_connection& connection, std::span<const PhotoMarkWrite> marks);
  /// Edit one stored image and its search columns under one storage lock. Throws for a missing
  /// image or a rejected update. The edit may only update fields of the image it receives.
  void ApplyFieldEdit(image_id_t id, const std::function<void(Image&)>& edit);
  // Bulk-update a batch of images in a single transaction, keyed by image id.
  void UpdateImages(std::span<const std::pair<image_id_t, std::shared_ptr<Image>>> updates);
  
  auto GetImageById(const image_id_t id) -> std::shared_ptr<Image>;
  auto GetImageByType(const ImageType type) -> std::vector<std::shared_ptr<Image>>;
  auto GetImageByName(const std::wstring& name) -> std::vector<std::shared_ptr<Image>>;
  auto GetImageByPath(const std::filesystem::path path) -> std::vector<std::shared_ptr<Image>>;
};
};  // namespace alcedo

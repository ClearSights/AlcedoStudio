//  Copyright 2026 Alcedo Studio contributors
//  SPDX-License-Identifier: GPL-3.0-only
//  Additional permission under GPLv3 section 7 applies; see the LICENSE file.

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "type/album_scope.hpp"

namespace alcedo {

/// Direction in persisted member order, independent of Library filters.
enum class PhotoStackMove { kEarlier, kLater };

/// Empty for a Library stack. A value identifies the owning Collection.
using PhotoStackScope = std::optional<sl_element_id_t>;

/// Clicked File and displayed stack in an Album. The caller owns stack_id for the synchronous
/// call. An empty ID also describes the ordinary photo layout, which omits stack identities.
struct PhotoStackOccurrence {
  AlbumScope       album;
  sl_element_id_t  file_id;
  std::string_view stack_id;
};

/// Choose whether creation moves existing members or requires them to be available.
enum class PhotoStackCreateMode { kMoveMembers, kPreserveStacks };

/// Read-only command availability, computed under a storage read transaction. No membership cache.
struct PhotoStackActionOptions {
  bool group   = false;
  bool add     = false;
  bool remove  = false;
  bool earlier = false;
  bool later   = false;
  bool split   = false;
};

/// Committed change facts, owned by the caller. No membership cache or editable stack state.
struct PhotoStackChange {
  std::string stack_id;  ///< Created, existing, or targeted stack; empty for bulk removal.
  std::vector<std::string>     changed_stack_ids;
  std::vector<sl_element_id_t> changed_file_ids;

  /// False when the command made no persistent change.
  [[nodiscard]] auto           Changed() const -> bool { return !changed_stack_ids.empty(); }
};

}  // namespace alcedo

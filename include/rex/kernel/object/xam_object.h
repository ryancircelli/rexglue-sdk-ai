/**
 * @file        kernel/object/xam_object.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>
#include <type_traits>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>

namespace rex::kernel {

class IXAMObject {
 public:
  virtual ~IXAMObject() = default;

  /** Returns the tag Pinned checks before it casts. It is the kTag of the concrete class. */
  [[nodiscard]] virtual u32 GetTag() const = 0;
  /**
   * Save point: appends what the restore function registered for this tag rebuilds the object
   * from. False (the default) = the object cannot be saved.
   */
  virtual bool SaveState(std::vector<u8>& /*out*/) const { return false; }
  /** Releases external resources before this object leaves a restored object table. */
  virtual void OnRetire() {}
  /** Called after a restored object table has retired its previous host objects. */
  virtual void OnRestore() {}
};

/** Rebuilds a saved XAM object from SaveState's bytes (nullptr = cannot). */
using XAMRestoreFunction = std::unique_ptr<IXAMObject> (*)(const std::vector<u8>& state);
/** Registers the save point restore for a tag; the library that defines the class calls it (rexbase). */
REX_API void RegisterXAMRestore(u32 tag, XAMRestoreFunction restore);
REX_API XAMRestoreFunction FindXAMRestore(u32 tag);

struct XAMObject {
  explicit XAMObject(std::unique_ptr<IXAMObject> body_in) : body(std::move(body_in)) {}

  std::unique_ptr<IXAMObject> body;
};

/**
 * Matches the classes the table keeps as an XAMObject.
 *
 * @tparam T A class with a kTag member.
 */
template <typename T>
concept XAMObjectClass = std::is_base_of_v<IXAMObject, T> && requires { T::kTag; };

}  // namespace rex::kernel

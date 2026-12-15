/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @file        kernel/object/notify_listener_object.h
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @remarks     Parts derived from Xenia (Ben Vanik, 2022).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2015).
 * @remarks     Parts derived from Xenia (Ben Vanik, 2020).
 */

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/types/list.h>
#include <rex/kernel/types/memory.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/types/thread.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>
#include <rex/platform/timer.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>
#include <rex/kernel/object/notification_broadcaster.h>

namespace rex::kernel {

class INotifyListenerQueue {
 public:
  virtual ~INotifyListenerQueue() = default;

  /**
   * Removes the oldest notification with a given ID.
   *
   * @param out_data Receives the data.
   * @return True when a notification was removed.
   */
  virtual bool DequeueByID(XNotificationID id, u32* out_data) = 0;

  /**
   * Removes the oldest notification.
   *
   * @param out_id Receives the ID.
   * @param out_data Receives the data.
   * @return True when a notification was removed.
   */
  virtual bool Dequeue(XNotificationID* out_id, u32* out_data) = 0;
};

/** Size of the guest body of a notify listener. */
inline constexpr u32 kNotifyListenerObjectSize = 0x30;

struct NotifyListenerObject : INotifyListenerQueue {
  /**
   * Notification queue that keeps a per-listener atomic pending count in sync across Enqueue,
   * Dequeue, DequeueByID, and direct savepoint restore mutations.
   */
  class TrackedNotificationQueue {
   public:
    using value_type = std::pair<XNotificationID, u32>;
    using storage_type = std::vector<value_type>;
    using iterator = storage_type::iterator;
    using const_iterator = storage_type::const_iterator;

    TrackedNotificationQueue() = default;
    TrackedNotificationQueue(const TrackedNotificationQueue&) = delete;
    TrackedNotificationQueue& operator=(const TrackedNotificationQueue&) = delete;
    TrackedNotificationQueue(TrackedNotificationQueue&&) = delete;
    TrackedNotificationQueue& operator=(TrackedNotificationQueue&&) = delete;

    TrackedNotificationQueue& operator=(storage_type&& items) noexcept {
      items_ = std::move(items);
      pending_count_.store(static_cast<u32>(items_.size()), std::memory_order_release);
      return *this;
    }

    void push_back(const value_type& value) {
      items_.push_back(value);
      pending_count_.store(static_cast<u32>(items_.size()), std::memory_order_release);
    }

    template <typename... Args>
    value_type& emplace_back(Args&&... args) {
      auto& ref = items_.emplace_back(std::forward<Args>(args)...);
      pending_count_.store(static_cast<u32>(items_.size()), std::memory_order_release);
      return ref;
    }

    iterator erase(const_iterator pos) {
      auto it = items_.erase(pos);
      pending_count_.store(static_cast<u32>(items_.size()), std::memory_order_release);
      return it;
    }

    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }
    [[nodiscard]] size_t size() const noexcept { return items_.size(); }
    [[nodiscard]] const value_type& operator[](size_t index) const noexcept {
      return items_[index];
    }
    [[nodiscard]] value_type& operator[](size_t index) noexcept { return items_[index]; }
    [[nodiscard]] iterator begin() noexcept { return items_.begin(); }
    [[nodiscard]] iterator end() noexcept { return items_.end(); }
    [[nodiscard]] const_iterator begin() const noexcept { return items_.begin(); }
    [[nodiscard]] const_iterator end() const noexcept { return items_.end(); }

    [[nodiscard]] bool HasPending() const noexcept {
      return pending_count_.load(std::memory_order_acquire) != 0;
    }

   private:
    storage_type items_;
    std::atomic<u32> pending_count_{0};
  };

  /**
   * @param mask_in The bit mask of notification areas the listener receives.
   * @param max_version_in The highest notification version the listener receives.
   */
  REX_KERNEL_API NotifyListenerObject(u64 mask_in, u32 max_version_in);

  /** Manual reset event set while notifications is not empty. */
  std::unique_ptr<rex::platform::Event> wait_handle;
  std::mutex notifications_lock;
  /** Queued notifications in arrival order, each with its ID and data. */
  TrackedNotificationQueue notifications;
  u64 mask = 0; /**< Bit mask of notification areas, bit N admits IDs whose mask_index is N. */
  u32 max_version = 0; /**< Highest notification version admitted, a higher version is discarded. */

  /** Lock-free check whether this listener currently has any queued notification. */
  [[nodiscard]] bool HasPending() const noexcept { return notifications.HasPending(); }

  /** Queues a notification when it matches the mask and version of the listener. */
  REX_KERNEL_API void Enqueue(XNotificationID id, u32 data);

  REX_KERNEL_API bool DequeueByID(XNotificationID id, u32* out_data) override;

  REX_KERNEL_API bool Dequeue(XNotificationID* out_id, u32* out_data) override;
};

}  // namespace rex::kernel

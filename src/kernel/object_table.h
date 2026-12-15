/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>
#include <rex/platform/lock_order.h>
#include <rex/kernel/object/xam_object.h>
#include <rex/kernel/object/object_block.h>
#include <rex/kernel/object/kernel_object.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/heap.h>
#include <rex/string/text.h>
#include "kernel/savepoint/state_stream.h"

namespace rex::kernel {

class ObjectTable final : public IObjectTable {
 public:
  /**
   * @param memory The guest memory that owned object blocks are freed from, null in tests.
   */
  explicit ObjectTable(GuestAddressSpace* memory);

  /**
   * Sets the runtime that the files created by the table use for reads and writes.
   *
   * @param owner The runtime, which outlives the table.
   */
  void SetOwner(TitleRuntime& owner) { owner_ = &owner; }
  ~ObjectTable() override;

  /** Closes every handle and destroys every object. */
  void Reset();

  /**
   * Sets the workspace that kWorkspace blocks come from.
   *
   * @param workspace The workspace, which outlives the table.
   */
  void SetWorkspace(WorkspaceHeap* workspace) { workspace_ = workspace; }

  using IObjectTable::Get;
  using IObjectTable::GetAll;

  [[nodiscard]] Result<X_HANDLE> Add(std::unique_ptr<KernelObject> object,
                                     const AddOptions& options) override;
  [[nodiscard]] Result<X_HANDLE> AddWithBlock(std::unique_ptr<KernelObject> object,
                                              u32 attributes_ptr, u32 block_size) override;
  [[nodiscard]] ObjectBlock AllocateObjectBlock(u32 size, ObjectType type,
                                                ObjectBlockHeap heap) override;
  [[nodiscard]] Result<X_HANDLE> AddEvent(bool manual_reset, bool initial_state) override;
  [[nodiscard]] Result<X_HANDLE> AddXAMObject(std::unique_ptr<IXAMObject> body,
                                              const AddOptions& options) override;
  [[nodiscard]] Result<X_HANDLE> AddFile(std::unique_ptr<filesystem::IFile> file,
                                         bool synchronous) override;
  [[nodiscard]] Result<X_HANDLE> Duplicate(X_HANDLE handle) override;
  [[nodiscard]] Result<X_HANDLE> Open(const ObjectPin& object) override;
  [[nodiscard]] Result<void> Close(X_HANDLE handle) override;
  [[nodiscard]] Result<void> Reference(const ObjectPin& object) override;
  [[nodiscard]] Result<void> Dereference(const ObjectPin& object) override;
  ObjectPin GetByAddress(u32 address) override;
  ObjectPin Get(X_HANDLE handle) override;
  std::vector<ObjectPin> GetAll() override;
  [[nodiscard]] Result<void> AddName(std::string_view name, X_HANDLE handle) override;
  [[nodiscard]] Result<X_HANDLE> OpenByName(std::string_view name) override;
  ObjectPin ResolveObject(u32 address, i32 as_type) override;
  void ForgetAddress(u32 address) override;

  /** Save point handlers for the types whose state lives outside the table (threads, modules, files, XAM). */
  struct StateHooks {
    /** Writes the object's state; false when it cannot be saved. */
    std::function<bool(KernelObject& object, savepoint::Writer& out)> save;
    /**
     * Rebuilds an object from what save wrote. Null keeps this process's object at the record's
     * first handle (the boot made it already); clear in.ok to fail the restore.
     */
    std::function<std::unique_ptr<KernelObject>(ObjectType type, savepoint::Reader& in)> restore;
    /** Selects a live object using the saved identity. A null result falls back to the saved handle. */
    std::function<KernelObject*(ObjectType type, savepoint::Reader& in)> keep;
    /** A record restore leaves null and this process has no object for is left out, not an error. */
    std::function<bool(ObjectType type)> drop_missing;
  };

  /**
   * Writes every object, its handles, names and references, and the slot layout. Callers keep
   * guest threads stopped while it runs.
   *
   * @return Empty, or why an object cannot be saved.
   */
  [[nodiscard]] std::string SaveState(savepoint::Writer& out, const StateHooks& hooks = {});

  /** Stops external XAM work while the retiring title's guest memory and object table are live. */
  void RetireXAMObjects(std::span<KernelObject* const> kept = {});

  /**
   * Replaces the table with what SaveState wrote. Objects not kept are retired (pins keep them
   * alive for their users) without freeing their guest blocks: guest memory comes from the save
   * point. Armed timers arm again when the table has an owner. Callers keep guest threads stopped.
   * Set reuse_owned to false when the old threads will never run again. Pass arm_timers to
   * defer arming restored timers until their target threads and queues are installed.
   * Set xam_already_retired when the caller retired XAM objects before replacing guest memory.
   *
   * @return Empty, or why the state did not restore (the table is unchanged then).
   */
  [[nodiscard]] std::string RestoreState(savepoint::Reader& in, const StateHooks& hooks = {},
                                         bool reuse_owned = true,
                                         std::function<std::string()>* arm_timers = nullptr,
                                         bool xam_already_retired = false);

 private:
  struct Slot {
    KernelObject* object = nullptr;
  };

  /** Open-addressed u32 -> KernelObject* map with backward-shift deletion (no tombstones). */
  class BlockMap {
   public:
    [[nodiscard]] KernelObject* Find(u32 key) const noexcept {
      if (key == 0 || entries_.empty()) {
        return nullptr;
      }
      const u32 mask = static_cast<u32>(entries_.size() - 1);
      u32 idx = Hash(key) & mask;
      for (;;) {
        const Entry& e = entries_[idx];
        if (e.key == key) {
          return e.value;
        }
        if (e.key == 0) {
          return nullptr;
        }
        idx = (idx + 1) & mask;
      }
    }

    void InsertOrAssign(u32 key, KernelObject* value) {
      if (key == 0) {
        return;
      }
      if (entries_.empty()) {
        entries_.resize(64);
      } else if ((size_ + 1) * 5 >= entries_.size() * 3) {
        Rehash(entries_.size() * 2);
      }
      const u32 mask = static_cast<u32>(entries_.size() - 1);
      u32 idx = Hash(key) & mask;
      for (;;) {
        Entry& e = entries_[idx];
        if (e.key == key) {
          e.value = value;
          return;
        }
        if (e.key == 0) {
          e.key = key;
          e.value = value;
          ++size_;
          return;
        }
        idx = (idx + 1) & mask;
      }
    }

    void EraseIfMatch(u32 key, KernelObject* expected) noexcept {
      if (key == 0 || entries_.empty()) {
        return;
      }
      const u32 mask = static_cast<u32>(entries_.size() - 1);
      u32 idx = Hash(key) & mask;
      for (;;) {
        const Entry& e = entries_[idx];
        if (e.key == 0) {
          return;
        }
        if (e.key == key) {
          if (e.value != expected) {
            return;
          }
          break;
        }
        idx = (idx + 1) & mask;
      }
      u32 hole = idx;
      u32 cur = (hole + 1) & mask;
      while (entries_[cur].key != 0) {
        const u32 natural = Hash(entries_[cur].key) & mask;
        if (((hole - natural) & mask) < ((cur - natural) & mask)) {
          entries_[hole] = entries_[cur];
          hole = cur;
        }
        cur = (cur + 1) & mask;
      }
      entries_[hole] = Entry{};
      --size_;
    }

    void Clear() noexcept {
      entries_.clear();
      size_ = 0;
    }

    template <typename Fn>
    void ForEach(Fn&& fn) const {
      for (const Entry& e : entries_) {
        if (e.key != 0) {
          fn(e.key, e.value);
        }
      }
    }

   private:
    struct Entry {
      u32 key = 0;
      KernelObject* value = nullptr;
    };

    static constexpr u32 Hash(u32 key) noexcept {
      key ^= key >> 16;
      key *= 0x85EBCA6Bu;
      key ^= key >> 13;
      return key;
    }

    void Rehash(size_t new_capacity) {
      std::vector<Entry> old = std::move(entries_);
      entries_.assign(new_capacity, Entry{});
      const u32 mask = static_cast<u32>(new_capacity - 1);
      for (const Entry& e : old) {
        if (e.key == 0) {
          continue;
        }
        u32 idx = Hash(e.key) & mask;
        while (entries_[idx].key != 0) {
          idx = (idx + 1) & mask;
        }
        entries_[idx] = e;
      }
    }

    std::vector<Entry> entries_;
    u32 size_ = 0;
  };

  struct alignas(64) ReadStripe {
    std::atomic<u32> readers{0};
  };
  static constexpr u32 kReadStripeCount = 64;
  static u32 ThreadReadStripe() noexcept {
    static std::atomic<u32> next_stripe{0};
    thread_local const u32 stripe =
        next_stripe.fetch_add(1, std::memory_order_relaxed) & (kReadStripeCount - 1);
    return stripe;
  }

  class ReadGuard {
   public:
    explicit ReadGuard(ObjectTable& table) noexcept : table_(&table), stripe_(ThreadReadStripe()) {
#ifndef NDEBUG
      rex::platform::PushLockRank(rex::platform::lock_rank::kObjectTable);
#endif
      if (table_->writers_waiting_.load(std::memory_order_relaxed) == 0) {
        table_->read_stripes_[stripe_].readers.fetch_add(1, std::memory_order_seq_cst);
        if (table_->writers_waiting_.load(std::memory_order_seq_cst) == 0) {
          return;
        }
        table_->read_stripes_[stripe_].readers.fetch_sub(1, std::memory_order_release);
      }
      slow_ = true;
#ifndef NDEBUG
      rex::platform::PopLockRank(rex::platform::lock_rank::kObjectTable);
#endif
      table_->mutex_.lock_shared();
    }

    ~ReadGuard() noexcept {
      if (slow_) {
        table_->mutex_.unlock_shared();
      } else {
        table_->read_stripes_[stripe_].readers.fetch_sub(1, std::memory_order_release);
#ifndef NDEBUG
        rex::platform::PopLockRank(rex::platform::lock_rank::kObjectTable);
#endif
      }
    }

    ReadGuard(const ReadGuard&) = delete;
    ReadGuard& operator=(const ReadGuard&) = delete;

   private:
    ObjectTable* table_;
    u32 stripe_;
    bool slow_ = false;
  };

  class WriteGuard {
   public:
    explicit WriteGuard(ObjectTable& table) : table_(&table), lock_(table.mutex_) {
      table_->writers_waiting_.fetch_add(1, std::memory_order_seq_cst);
      for (auto& stripe : table_->read_stripes_) {
        while (stripe.readers.load(std::memory_order_seq_cst) != 0) {
          std::this_thread::yield();
        }
      }
    }

    ~WriteGuard() noexcept {
      table_->writers_waiting_.fetch_sub(1, std::memory_order_release);
    }

    WriteGuard(const WriteGuard&) = delete;
    WriteGuard& operator=(const WriteGuard&) = delete;

   private:
    ObjectTable* table_;
    std::unique_lock<rex::platform::RankedSharedMutex> lock_;
  };

  u32 GetTypeAddress(ObjectType type) const;
  X_HANDLE Translate(X_HANDLE handle) const;
  Slot* FindSlot(X_HANDLE handle);
  u32 AllocSlot();
  X_HANDLE AddSlot(KernelObject* object);
  KernelObject* Register(std::unique_ptr<KernelObject> object, const AddOptions& options);
  KernelObject* Detach(KernelObject* object, X_HANDLE handle);
  KernelObject* Settle(KernelObject* object);
  static void Retire(KernelObject* object);

  static constexpr u32 GetHandleSlot(X_HANDLE handle) { return (handle - kHandleBase) >> 2; }

  GuestAddressSpace* memory_;
  WorkspaceHeap* workspace_ = nullptr;
  TitleRuntime* owner_ = nullptr;
  rex::platform::RankedMutex identity_mutex_{rex::platform::lock_rank::kObjectIdentityMap};
  rex::platform::RankedSharedMutex mutex_{rex::platform::lock_rank::kObjectTable};
  rex::platform::RankedMutex name_mutex_{rex::platform::lock_rank::kObjectNameMap};
  alignas(64) std::atomic<u32> writers_waiting_{0};
  std::array<ReadStripe, kReadStripeCount> read_stripes_{};
  std::vector<Slot> slots_;
  u32 last_free_slot_ = 0;
  std::unordered_map<KernelObject*, std::unique_ptr<KernelObject>> objects_;
  std::unordered_map<string::StringKeyIgnoreCase, X_HANDLE> names_;
  BlockMap block_objects_;
};

}  // namespace rex::kernel

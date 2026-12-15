// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/object_table_state.cpp
 * @brief       Save point state of the kernel object table
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 * @remarks     Object save/restore follows the Xenia object Save/Restore design (Xenia project).
 */

#include <algorithm>
#include <chrono>
#include <mutex>
#include <optional>
#include <queue>
#include <shared_mutex>
#include <unordered_set>
#include <utility>

#include <format>

#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/io_completion_object.h>
#include <rex/kernel/object/mutant_object.h>
#include <rex/kernel/object/notify_listener_object.h>
#include <rex/kernel/object/semaphore_object.h>
#include <rex/kernel/object/symbolic_link_object.h>
#include <rex/kernel/object/timer_object.h>
#include <rex/platform/sync.h>

#include "kernel/object_table.h"

namespace rex::kernel {

namespace {

using savepoint::Reader;
using savepoint::Writer;
using QueueClock = rex::platform::TimerQueueWaitItem::clock;

bool Signaled(rex::platform::WaitHandle* handle) {
  return rex::platform::Wait(handle, false, std::chrono::milliseconds(0)) ==
         rex::platform::WaitResult::kSuccess;
}

/** Writes the state of a type the table owns entirely; false for the hook types. */
bool SaveOwned(KernelObject& object, Writer& out) {
  return std::visit(
      [&](auto& o) -> bool {
        using T = std::decay_t<decltype(o)>;
        if constexpr (std::is_same_v<T, EventObject>) {
          const bool manual = o.manual_reset.load();
          const bool signaled = Signaled(o.event.get());
          if (signaled && !manual) {
            o.event->Set();  // the probe consumed an auto-reset signal
          }
          out.Put<u8>(manual);
          out.Put<u8>(signaled);
        } else if constexpr (std::is_same_v<T, SemaphoreObject>) {
          const auto count = o.semaphore->QueryCount();
          if (!count) {
            return false;
          }
          out.Put<i32>(*count);
          out.Put<u32>(o.maximum_count);
        } else if constexpr (std::is_same_v<T, MutantObject>) {
          std::lock_guard lock(o.state_mutex);
          out.Put<u32>(o.owner_thread_id.load());
          out.Put<i32>(o.hold_count.load());
          out.Put<u8>(o.abandoned.load());
          out.Put<u32>(o.guest_mutant);
        } else if constexpr (std::is_same_v<T, TimerObject>) {
          const bool signaled = Signaled(o.timer.get());
          if (signaled && o.timer_type == 1) {
            o.timer->SetOnceAfter(rex::HundredNanoseconds(0));  // probe consumed it
          }
          const auto next = o.NextExpiry();
          const i64 remaining =
              next ? std::max<i64>(1, std::chrono::duration_cast<rex::HundredNanoseconds>(
                                          *next - QueueClock::now())
                                          .count())
                   : 0;
          out.Put<u32>(o.timer_type);
          out.Put<u8>(signaled);
          out.Put<u32>(o.callback_thread_id);
          out.Put<u32>(o.callback_routine);
          out.Put<u32>(o.callback_routine_arg);
          out.Put<u32>(o.armed.ktimer);
          out.Put<u32>(o.armed.dpc);
          out.Put<u32>(o.armed.period_ms);
          out.Put<i64>(remaining);
        } else if constexpr (std::is_same_v<T, SymbolicLinkObject>) {
          out.Str(o.path);
          out.Str(o.target);
        } else if constexpr (std::is_same_v<T, IOCompletionObject>) {
          std::lock_guard lock(o.notification_lock);
          auto copy = o.notifications;
          out.Put<u32>(static_cast<u32>(copy.size()));
          for (; !copy.empty(); copy.pop()) {
            out.Put(copy.front());
          }
        } else if constexpr (std::is_same_v<T, NotifyListenerObject>) {
          std::lock_guard lock(o.notifications_lock);
          out.Put<u64>(o.mask);
          out.Put<u32>(o.max_version);
          out.Put<u32>(static_cast<u32>(o.notifications.size()));
          for (const auto& [id, data] : o.notifications) {
            out.Put<u32>(id);
            out.Put<u32>(data);
          }
        } else {
          return false;
        }
        return true;
      },
      object.data);
}

struct PendingTimer {
  KernelObject* object;
  i64 remaining;
};

/** Rebuilds an object of a type the table owns entirely; null for the hook types. */
std::unique_ptr<KernelObject> RestoreOwned(ObjectType type, Reader& in,
                                           std::vector<PendingTimer>& timers) {
  switch (type) {
    case ObjectType::kEvent: {
      const bool manual = in.Get<u8>();
      const bool signaled = in.Get<u8>();
      return MakeObject<EventObject>(manual, signaled);
    }
    case ObjectType::kSemaphore: {
      const i32 count = in.Get<i32>();
      const u32 maximum = in.Get<u32>();
      if (count < 0 || maximum > 0x7FFFFFFF || static_cast<u32>(count) > maximum) {
        in.ok = false;
        return nullptr;
      }
      return MakeObject<SemaphoreObject>(count, static_cast<i32>(maximum));
    }
    case ObjectType::kMutant: {
      const u32 owner = in.Get<u32>();
      const i32 holds = in.Get<i32>();
      const bool abandoned = in.Get<u8>();
      const u32 guest_mutant = in.Get<u32>();
      // shortcut: an owned mutant is held by the restoring host thread; the thread slice adopts it
      // onto the owner's own thread before guest threads run.
      auto object = MakeObject<MutantObject>(owner != 0 && holds > 0, guest_mutant);
      auto& mutant = std::get<MutantObject>(object->data);
      mutant.owner_thread_id = owner;
      mutant.hold_count = holds;
      mutant.abandoned = abandoned;
      return object;
    }
    case ObjectType::kTimer: {
      auto object = MakeObject<TimerObject>(in.Get<u32>());
      auto& timer = std::get<TimerObject>(object->data);
      const bool signaled = in.Get<u8>();
      timer.callback_thread_id = in.Get<u32>();
      timer.callback_routine = in.Get<u32>();
      timer.callback_routine_arg = in.Get<u32>();
      timer.armed.ktimer = in.Get<u32>();
      timer.armed.dpc = in.Get<u32>();
      timer.armed.period_ms = in.Get<u32>();
      const i64 remaining = in.Get<i64>();
      if (timer.timer_type > 1) {
        in.ok = false;
        return nullptr;
      }
      if (signaled) {
        timer.timer->SetOnceAfter(rex::HundredNanoseconds(0));
      }
      if (remaining > 0) {
        timers.push_back({object.get(), remaining});
      }
      return object;
    }
    case ObjectType::kSymbolicLink: {
      std::string path = in.Str();
      std::string target = in.Str();
      return MakeObject<SymbolicLinkObject>(path, target);
    }
    case ObjectType::kIOCompletion: {
      auto object = MakeObject<IOCompletionObject>();
      auto& port = std::get<IOCompletionObject>(object->data);
      const u32 count = in.Get<u32>();
      for (u32 i = 0; i < count && in.ok; ++i) {
        port.notifications.push(in.Get<IONotification>());
      }
      if (count) {
        port.notification_semaphore->Release(static_cast<int>(count), nullptr);
      }
      return object;
    }
    case ObjectType::kNotifyListener: {
      const u64 mask = in.Get<u64>();
      const u32 max_version = in.Get<u32>();
      auto object = MakeObject<NotifyListenerObject>(mask, max_version);
      auto& listener = std::get<NotifyListenerObject>(object->data);
      const u32 count = in.Get<u32>();
      for (u32 i = 0; i < count && in.ok; ++i) {
        const u32 id = in.Get<u32>();
        listener.notifications.emplace_back(id, in.Get<u32>());
      }
      if (count) {
        listener.wait_handle->Set();
      }
      return object;
    }
    default:
      return nullptr;
  }
}

/**
 * Sets a live object of a type the table owns to the saved state, so a thread already waiting on
 * its host handle sees the restored state. False when the state does not fit this object (it is
 * then replaced by a fresh one). With apply false only the fit is checked.
 */
bool ApplyOwned(KernelObject& object, Reader in, std::vector<PendingTimer>& timers, bool apply) {
  return std::visit(
      [&](auto& o) -> bool {
        using T = std::decay_t<decltype(o)>;
        if constexpr (std::is_same_v<T, EventObject>) {
          const bool manual = in.Get<u8>();
          const bool signaled = in.Get<u8>();
          if (!in.ok || manual != o.manual_reset.load()) {
            return false;
          }
          if (apply) {
            signaled ? o.event->Set() : o.event->Reset();
            o.SetHostStateKnown(signaled);
          }
        } else if constexpr (std::is_same_v<T, SemaphoreObject>) {
          const i32 count = in.Get<i32>();
          const u32 maximum = in.Get<u32>();
          if (!in.ok || maximum != o.maximum_count || count < 0 || static_cast<u32>(count) > maximum) {
            return false;
          }
          if (apply) {
            while (Signaled(o.semaphore.get())) {
            }
            if (count) {
              o.semaphore->Release(count, nullptr);
            }
            o.SetHostPositiveKnown(count > 0);
          }
        } else if constexpr (std::is_same_v<T, TimerObject>) {
          const u32 type = in.Get<u32>();
          const bool signaled = in.Get<u8>();
          const u32 thread = in.Get<u32>(), routine = in.Get<u32>(), arg = in.Get<u32>();
          const u32 ktimer = in.Get<u32>(), dpc = in.Get<u32>(), period = in.Get<u32>();
          const i64 remaining = in.Get<i64>();
          if (!in.ok || type != o.timer_type) {
            return false;
          }
          if (apply) {
            // shortcut: a manual-reset timer signaled now and unsignaled in the save point stays
            // signaled (the host timer has no reset); replace it if a game waits on that.
            o.Cancel();
            o.callback_thread_id = thread;
            o.callback_routine = routine;
            o.callback_routine_arg = arg;
            o.armed = {ktimer, dpc, period, {}};
            if (signaled) {
              o.timer->SetOnceAfter(rex::HundredNanoseconds(0));
            }
            if (remaining > 0) {
              timers.push_back({&object, remaining});
            }
          }
        } else if constexpr (std::is_same_v<T, IOCompletionObject>) {
          std::queue<IONotification> items;
          for (u32 n = in.Get<u32>(); n && in.ok; --n) {
            items.push(in.Get<IONotification>());
          }
          if (!in.ok) {
            return false;
          }
          if (apply) {
            std::lock_guard lock(o.notification_lock);
            while (Signaled(o.notification_semaphore.get())) {
            }
            const auto count = static_cast<int>(items.size());
            o.notifications = std::move(items);
            if (count) {
              o.notification_semaphore->Release(count, nullptr);
            }
          }
        } else if constexpr (std::is_same_v<T, NotifyListenerObject>) {
          const u64 mask = in.Get<u64>();
          const u32 max_version = in.Get<u32>();
          std::vector<std::pair<XNotificationID, u32>> items;
          for (u32 n = in.Get<u32>(); n && in.ok; --n) {
            const u32 id = in.Get<u32>();
            items.emplace_back(id, in.Get<u32>());
          }
          if (!in.ok) {
            return false;
          }
          if (apply) {
            std::lock_guard lock(o.notifications_lock);
            o.mask = mask;
            o.max_version = max_version;
            o.notifications = std::move(items);
            o.notifications.empty() ? o.wait_handle->Reset() : o.wait_handle->Set();
          }
        } else {
          return false;  // mutants (host ownership) and symbolic links are always made again
        }
        return true;
      },
      object.data);
}

bool OwnedType(ObjectType type) {
  switch (type) {
    case ObjectType::kEvent:
    case ObjectType::kSemaphore:
    case ObjectType::kMutant:
    case ObjectType::kTimer:
    case ObjectType::kSymbolicLink:
    case ObjectType::kIOCompletion:
    case ObjectType::kNotifyListener:
      return true;
    default:
      return false;
  }
}

}  // namespace

std::string ObjectTable::SaveState(Writer& out, const StateHooks& hooks) {
  std::vector<std::pair<std::string, X_HANDLE>> names;
  std::vector<std::pair<u32, KernelObject*>> blocks;
  u32 capacity = 0;
  u32 last_free = 0;
  {
    ReadGuard lock(*this);
    std::lock_guard name_lock(name_mutex_);
    for (const auto& [key, handle] : names_) {
      names.emplace_back(std::string(key.GetView()), handle);
    }
    block_objects_.ForEach([&](u32 address, KernelObject* object) {
      blocks.emplace_back(address, object);
    });
    capacity = static_cast<u32>(slots_.size());
    last_free = last_free_slot_;
  }
  std::vector<ObjectPin> pins = GetAll();
  std::unordered_map<KernelObject*, u32> index;
  for (u32 i = 0; i < pins.size(); ++i) {
    index.emplace(&pins[i].GetKernelObject(), i);
  }

  out.Put<u32>(capacity);
  out.Put<u32>(last_free);
  out.Put<u32>(static_cast<u32>(pins.size()));
  for (const ObjectPin& pin : pins) {
    KernelObject& object = pin.GetKernelObject();
    out.Put<u8>(static_cast<u8>(object.GetType()));
    out.Str(object.name);
    out.Put<u32>(static_cast<u32>(object.handles.size()));
    for (X_HANDLE handle : object.handles) {
      out.Put<u32>(handle);
    }
    out.Put<u8>(object.header_hold);
    out.Put<u32>(object.pointer_refs);
    out.Put<u32>(object.guest_ptr);
    out.Put<u8>(object.owns_guest_block);
    out.Put<u8>(object.workspace != nullptr);
    bool saved = false;
    out.Block([&] {
      saved = OwnedType(object.GetType()) ? SaveOwned(object, out)
                                          : hooks.save && hooks.save(object, out);
    });
    if (!saved) {
      return std::format("object {:08X} type {} cannot be saved", pin.GetHandle(),
                         static_cast<int>(object.GetType()));
    }
  }
  out.Put<u32>(static_cast<u32>(names.size()));
  for (const auto& [name, handle] : names) {
    out.Str(name);
    out.Put<u32>(handle);
  }
  u32 known = 0;
  for (const auto& [address, object] : blocks) {
    known += index.count(object) ? 1 : 0;
  }
  out.Put<u32>(known);
  for (const auto& [address, object] : blocks) {
    if (auto it = index.find(object); it != index.end()) {
      out.Put<u32>(address);
      out.Put<u32>(it->second);
    }
  }
  return {};
}

void ObjectTable::RetireXAMObjects(std::span<KernelObject* const> kept) {
  // A pending socket receive releases its table reference during retirement. Keep each
  // object pinned and release the table lock before invoking its retirement hook.
  for (ObjectPin& pin : GetAll()) {
    if (auto* xam = std::get_if<XAMObject>(&pin.GetData()); xam && xam->body &&
        std::ranges::find(kept, &pin.GetKernelObject()) == kept.end()) {
      xam->body->OnRetire();
    }
  }
}

std::string ObjectTable::RestoreState(Reader& in, const StateHooks& hooks, bool reuse_owned,
                                      std::function<std::string()>* arm_timers,
                                      bool xam_already_retired) {
  struct Record {
    std::unique_ptr<KernelObject> fresh;
    KernelObject* kept = nullptr;
    std::optional<Reader> apply;  // owned type kept in place: its state, applied after the swap
    std::vector<X_HANDLE> handles;
    std::string name;
    bool header_hold;
    u32 pointer_refs;
    u32 guest_ptr;
    bool owns_guest_block;
    bool workspace;
    bool dropped = false;  // not rebuilt, and this process has no such object (drop_missing)
    bool restored = false;
  };
  const u32 capacity = in.Get<u32>();
  const u32 last_free = in.Get<u32>();
  const u32 count = in.Get<u32>();
  if (!in.ok || capacity > (1u << 24) || last_free > capacity || count > capacity + 4096) {
    return "object table header is damaged";
  }
  const auto bad_handle = [&](X_HANDLE handle) {
    return handle < kHandleBase || (handle & 3) || GetHandleSlot(handle) == 0 ||
           GetHandleSlot(handle) >= capacity;
  };

  // A guest object block identifies the object even if its handles have been reused.
  // Callers hold mutex_.
  const auto find_live = [&](const Record& record) -> KernelObject* {
    if (record.guest_ptr) {
      if (KernelObject* found = block_objects_.Find(record.guest_ptr)) {
        return found;
      }
    }
    Slot* slot = record.handles.empty() ? nullptr : FindSlot(record.handles.front());
    return slot ? slot->object : nullptr;
  };
  std::vector<Record> records(count);
  std::vector<PendingTimer> timers;
  std::vector<bool> used(capacity);
  std::unordered_set<KernelObject*> kept_objects;
  for (Record& record : records) {
    const auto type = static_cast<ObjectType>(in.Get<u8>());
    record.name = in.Str();
    const u32 handles = in.Get<u32>();
    if (!in.ok || handles > capacity) {
      return "object record is damaged";
    }
    for (u32 i = 0; i < handles; ++i) {
      const X_HANDLE handle = in.Get<u32>();
      if (bad_handle(handle) || used[GetHandleSlot(handle)]) {
        return std::format("object handle {:08X} is damaged", handle);
      }
      used[GetHandleSlot(handle)] = true;
      record.handles.push_back(handle);
    }
    record.header_hold = in.Get<u8>();
    record.pointer_refs = in.Get<u32>();
    record.guest_ptr = in.Get<u32>();
    record.owns_guest_block = in.Get<u8>();
    record.workspace = in.Get<u8>();
    Reader state = in.Block();
    if (static_cast<u32>(type) > static_cast<u32>(ObjectType::kXAM)) {
      in.ok = false;
    }
    if (!in.ok) {
      return "object record is damaged";
    }
    if (reuse_owned && OwnedType(type)) {
      ReadGuard lock(*this);
      KernelObject* live = find_live(record);
      // Handles that were aliases in the live title can describe separate saved objects.
      if (live && live->GetType() == type && !kept_objects.contains(live) &&
          ApplyOwned(*live, state, timers, false)) {
        kept_objects.insert(live);
        record.kept = live;
        record.apply = state;
        continue;
      }
    }
    record.fresh = OwnedType(type) ? RestoreOwned(type, state, timers)
                   : hooks.restore ? hooks.restore(type, state)
                                   : nullptr;
    if (!record.fresh && !OwnedType(type) && state.ok) {
      KernelObject* live = hooks.keep ? hooks.keep(type, state) : nullptr;
      if (!live && state.ok) {
        // Objects without a saved identity must already exist at the saved handle.
        ReadGuard lock(*this);
        live = find_live(record);
      }
      if (live && live->GetType() == type && kept_objects.insert(live).second) {
        record.kept = live;
      } else if (hooks.drop_missing && hooks.drop_missing(type)) {
        record.dropped = true;
      } else {
        state.ok = false;
      }
    }
    if (!state.ok || (record.fresh && record.fresh->GetType() != type)) {
      return std::format("object type {} at {:08X} did not restore", static_cast<int>(type),
                         record.handles.empty() ? 0u : record.handles.front());
    }
    record.restored = bool(record.fresh);
  }

  std::vector<std::pair<std::string, X_HANDLE>> names(in.Get<u32>());
  if (!in.ok || names.size() > capacity) {
    return "object names are damaged";
  }
  for (auto& [name, handle] : names) {
    name = in.Str();
    handle = in.Get<u32>();
    if (bad_handle(handle)) {
      in.ok = false;
    }
  }
  std::vector<std::pair<u32, u32>> blocks(in.Get<u32>());
  if (!in.ok || blocks.size() > count) {
    return "object blocks are damaged";
  }
  for (auto& [address, record] : blocks) {
    address = in.Get<u32>();
    record = in.Get<u32>();
    if (record >= count) {
      in.ok = false;
    }
  }
  if (!in.ok) {
    return "object table state is damaged";
  }

  // Tear down external state while the old objects are still members of this table. Some XAM
  // objects hold pointer references (for example, a pending socket receive) that must be
  // released through Dereference before the table swap makes those objects unreachable.
  std::vector<KernelObject*> kept_list;
  {
    ReadGuard lock(*this);
    for (const Record& record : records) {
      if (!record.kept) {
        continue;
      }
      if (!objects_.contains(record.kept) ||
          std::find(kept_list.begin(), kept_list.end(), record.kept) != kept_list.end()) {
        return "a kept object is saved twice";
      }
      kept_list.push_back(record.kept);
    }
  }
  if (!xam_already_retired) {
    RetireXAMObjects(kept_list);
  }

  std::vector<KernelObject*> retired;
  std::vector<KernelObject*> restored;
  {
    WriteGuard lock(*this);
    std::lock_guard name_lock(name_mutex_);
    std::unordered_map<KernelObject*, std::unique_ptr<KernelObject>> objects;
    for (const Record& record : records) {
      if (record.kept && (!objects_.contains(record.kept) ||
                          !objects.emplace(record.kept, nullptr).second)) {
        return "a kept object is missing or saved twice";
      }
    }
    std::vector<KernelObject*> by_record(count);
    for (u32 i = 0; i < count; ++i) {
      Record& record = records[i];
      if (record.dropped) {
        continue;
      }
      KernelObject* raw = record.kept;
      if (raw) {
        auto it = objects_.find(raw);
        objects.at(raw) = std::move(it->second);
        objects_.erase(it);
      } else {
        raw = record.fresh.get();
        raw->destroy = [](KernelObject* object) noexcept { delete object; };
        objects.emplace(raw, std::move(record.fresh));
        if (record.restored) {
          restored.push_back(raw);
        }
      }
      raw->memory = memory_;
      raw->name = record.name;
      raw->handles = record.handles;
      raw->header_hold = record.header_hold;
      raw->pointer_refs = record.pointer_refs;
      raw->guest_ptr = record.guest_ptr;
      raw->owns_guest_block = record.owns_guest_block;
      raw->workspace = record.workspace ? workspace_ : nullptr;
      by_record[i] = raw;
    }
    for (auto& [raw, owned] : objects_) {
      raw->owns_guest_block = false;  // guest memory and its heap come from the save point
      raw->handles.clear();
      retired.push_back(owned.release());
    }
    objects_ = std::move(objects);
    slots_.assign(capacity, Slot{});
    for (KernelObject* raw : by_record) {
      if (!raw) {
        continue;
      }
      for (X_HANDLE handle : raw->handles) {
        slots_[GetHandleSlot(handle)].object = raw;
      }
    }
    last_free_slot_ = last_free;
    names_.clear();
    for (auto& [name, handle] : names) {
      if (slots_[GetHandleSlot(handle)].object) {
        names_.insert({string::StringKeyIgnoreCase::Create(name), handle});
      }
    }
    block_objects_.Clear();
    for (const auto& [address, record] : blocks) {
      if (by_record[record]) {
        block_objects_.InsertOrAssign(address, by_record[record]);
      }
    }
  }
  for (KernelObject* object : retired) {
    // A pin can keep a retired timer alive; its expiry must not act on the restored title.
    if (auto* timer = std::get_if<TimerObject>(&object->data)) timer->Cancel();
    Retire(object);
  }
  for (KernelObject* object : restored) {
    if (auto* xam = std::get_if<XAMObject>(&object->data); xam && xam->body) {
      xam->body->OnRestore();
    }
  }
  for (Record& record : records) {
    if (record.apply) {
      ApplyOwned(*record.kept, *record.apply, timers, true);
    }
  }
  auto rearm = [owner = owner_, timers = std::move(timers)]() -> std::string {
    if (owner) {
      for (const PendingTimer& pending : timers) {
        auto& timer = std::get<TimerObject>(pending.object->data);
        if (timer.Rearm(*owner, -pending.remaining) != X_STATUS_SUCCESS) {
          return "a timer did not arm again";
        }
      }
    }
    return {};
  };
  if (arm_timers) {
    *arm_timers = std::move(rearm);
    return {};
  }
  return rearm();
}

}  // namespace rex::kernel

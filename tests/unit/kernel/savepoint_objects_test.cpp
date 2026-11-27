/**
 * @file        tests/unit/kernel/savepoint_objects_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>

#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/io_completion_object.h>
#include <rex/kernel/object/mutant_object.h>
#include <rex/kernel/object/notify_listener_object.h>
#include <rex/kernel/object/semaphore_object.h>
#include <rex/kernel/object/symbolic_link_object.h>
#include <rex/kernel/object/timer_object.h>
#include <rex/kernel/object/xam_object.h>
#include <rex/platform/sync.h>

#include "kernel/object_table.h"

using namespace rex::kernel;
using rex::kernel::savepoint::Reader;
using rex::kernel::savepoint::Writer;

namespace {

bool Signaled(rex::platform::WaitHandle* handle) {
  return rex::platform::Wait(handle, false, std::chrono::milliseconds(0)) ==
         rex::platform::WaitResult::kSuccess;
}

Writer Save(ObjectTable& table) {
  Writer out;
  REQUIRE(table.SaveState(out).empty());
  return out;
}

void Restore(ObjectTable& table, const Writer& saved) {
  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in).empty());
  CHECK(in.AtEnd());
}

}  // namespace

REX_TEST_CASE("Save point state stream reads back and stops at the end",
              "[kernel][savepoint]") {
  Writer out;
  out.Put<u32>(7);
  out.Str("name");
  out.Block([&] { out.Put<u64>(9); });
  Reader in{out.bytes};
  CHECK(in.Get<u32>() == 7);
  CHECK(in.Str() == "name");
  Reader block = in.Block();
  CHECK(block.Get<u64>() == 9);
  CHECK(block.AtEnd());
  CHECK(in.AtEnd());
  CHECK(in.Get<u32>() == 0);
  CHECK_FALSE(in.ok);
}

REX_TEST_CASE("Save point restores every table-owned object type at its handles and names",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE manual = *table.Emplace<EventObject>(AddOptions{"Manual", {}}, true, true);
  const X_HANDLE autoreset = *table.Emplace<EventObject>(AddOptions{}, false, true);
  const X_HANDLE sem = *table.Emplace<SemaphoreObject>(AddOptions{"Sem", {}}, 3, 5);
  const X_HANDLE mutant = *table.Emplace<MutantObject>(AddOptions{}, false, 0x8000'1000u);
  const X_HANDLE timer = *table.Emplace<TimerObject>(AddOptions{}, 0u);
  const X_HANDLE link = *table.Emplace<SymbolicLinkObject>(AddOptions{}, "\\??\\D:", "\\Device\\Cdrom0");
  const X_HANDLE port = *table.Emplace<IOCompletionObject>(AddOptions{});
  const X_HANDLE listener = *table.Emplace<NotifyListenerObject>(AddOptions{}, 0x5ull, 2u);
  std::get<IOCompletionObject>(table.Get(port).GetData()).notifications.push({1, 2, 3, 4});
  table.Get<IOCompletionObject>(port)->notification_semaphore->Release(1, nullptr);
  table.Get<NotifyListenerObject>(listener)->Enqueue(0x11, 0x22);
  table.Get<TimerObject>(timer)->timer->SetOnceAfter(rex::HundredNanoseconds(0));
  // The timer queue fires a due timer on its own thread.
  REQUIRE(rex::platform::Wait(table.Get<TimerObject>(timer)->timer.get(), false,
                              std::chrono::seconds(2)) == rex::platform::WaitResult::kSuccess);
  const X_HANDLE dup = *table.Duplicate(sem);

  const Writer saved = Save(table);
  // Change everything, then restore over it.
  REQUIRE(ToXStatus(table.Close(manual)) == X_STATUS_SUCCESS);
  REQUIRE(Signaled(table.Get<EventObject>(autoreset)->event.get()));
  table.Get<SemaphoreObject>(sem)->semaphore->Release(2, nullptr);
  const X_HANDLE extra = *table.Emplace<EventObject>(AddOptions{"Extra", {}}, true, false);
  Restore(table, saved);

  CHECK(Signaled(table.Get<EventObject>(manual)->event.get()));
  CHECK(Signaled(table.Get<EventObject>(autoreset)->event.get()));
  auto semaphore = table.Get<SemaphoreObject>(sem);
  REQUIRE(semaphore);
  CHECK(&*semaphore == &*table.Get<SemaphoreObject>(dup));
  int previous = -1;
  semaphore->semaphore->Release(1, &previous);
  CHECK(previous == 3);
  CHECK(semaphore->maximum_count == 5);
  CHECK(table.Get<MutantObject>(mutant)->guest_mutant == 0x8000'1000u);
  CHECK(rex::platform::Wait(table.Get<TimerObject>(timer)->timer.get(), false,
                            std::chrono::seconds(2)) == rex::platform::WaitResult::kSuccess);
  CHECK(table.Get<SymbolicLinkObject>(link)->target == "\\Device\\Cdrom0");
  auto io = table.Get<IOCompletionObject>(port);
  REQUIRE(io->notifications.size() == 1);
  CHECK(io->notifications.front().num_bytes == 4);
  CHECK(Signaled(io->notification_semaphore.get()));
  auto notify = table.Get<NotifyListenerObject>(listener);
  CHECK(notify->mask == 0x5);
  REQUIRE(notify->notifications.size() == 1);
  CHECK(notify->notifications[0].second == 0x22);
  CHECK(Signaled(notify->wait_handle.get()));
  CHECK_FALSE(table.Get(extra));
  CHECK(ToXStatus(table.OpenByName("Extra")) == X_STATUS_OBJECT_NAME_NOT_FOUND);
  CHECK(table.OpenByName("manual").has_value());
}

REX_TEST_CASE("Save point restore over a slot holding another object, held pins stay valid",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE handle = *table.Emplace<EventObject>(AddOptions{}, true, false);
  const Writer saved = Save(table);
  REQUIRE(ToXStatus(table.Close(handle)) == X_STATUS_SUCCESS);
  const X_HANDLE reused = *table.Emplace<SemaphoreObject>(AddOptions{}, 1, 1);
  REQUIRE(reused == handle);
  auto held = table.Get<SemaphoreObject>(reused);
  for (int i = 0; i < 3; ++i) {
    Restore(table, saved);
    CHECK(table.Get(handle).GetType() == ObjectType::kEvent);
  }
  // The pin from before the restores still holds the retired semaphore alive.
  CHECK(held->maximum_count == 1);
  CHECK(Signaled(held->semaphore.get()));
}

REX_TEST_CASE("Save point restore sets a live object of the same type in place",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE event = *table.Emplace<EventObject>(AddOptions{}, true, true);
  const X_HANDLE semaphore = *table.Emplace<SemaphoreObject>(AddOptions{}, 2, 4);
  const Writer saved = Save(table);
  // A waiter holds the host handles; the restore must signal those, not a replacement.
  auto held_event = table.Get<EventObject>(event);
  auto held_semaphore = table.Get<SemaphoreObject>(semaphore);
  held_event->event->Reset();
  REQUIRE(Signaled(held_semaphore->semaphore.get()));
  Restore(table, saved);
  CHECK(&*table.Get<EventObject>(event) == &*held_event);
  CHECK(Signaled(held_event->event.get()));
  int count = 0;
  while (Signaled(held_semaphore->semaphore.get())) {
    ++count;
  }
  CHECK(count == 2);
}

REX_TEST_CASE("Save point restore leaves the table unchanged on a damaged state",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE handle = *table.Emplace<EventObject>(AddOptions{"Keep", {}}, true, false);
  Writer saved = Save(table);
  saved.bytes.resize(saved.bytes.size() - 3);
  Reader in{saved.bytes};
  CHECK_FALSE(table.RestoreState(in).empty());
  CHECK(table.Get<EventObject>(handle));
  CHECK(table.OpenByName("Keep").has_value());
}

REX_TEST_CASE("Save point restore keeps a live object whose handles are all closed",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE handle =
      *table.Emplace<XAMObject>(AddOptions{{}, ObjectBlock{0x1000}}, std::unique_ptr<IXAMObject>{});
  auto pin = table.GetByAddress(0x1000);
  REQUIRE(table.Reference(pin));
  REQUIRE(ToXStatus(table.Close(handle)) == X_STATUS_SUCCESS);
  KernelObject* live = &pin.GetKernelObject();
  ObjectTable::StateHooks hooks;
  hooks.save = [](KernelObject&, Writer&) { return true; };
  Writer saved;
  REQUIRE(table.SaveState(saved, hooks).empty());
  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in, hooks).empty());
  CHECK(&table.GetByAddress(0x1000).GetKernelObject() == live);
}

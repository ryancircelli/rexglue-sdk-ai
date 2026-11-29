/**
 * @file        hid/assignment.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>

#include "hid/input_internal.h"

namespace rex::hid::detail {

namespace {

// The pad in `left` a returning pad takes the player of: its serial, or (for pads with no serial,
// such as 360 wireless receiver pads) the oldest one of the same model.
auto FindLeft(std::vector<Device>& left, const rex::hid::PadIdentity& pad) {
  const auto by_serial = std::ranges::find_if(left, [&](const Device& gone) {
    return !pad.serial.empty() && gone.pad.identity.serial == pad.serial &&
           gone.pad.identity.vendor == pad.vendor && gone.pad.identity.product == pad.product;
  });
  if (by_serial != left.end() || !pad.serial.empty())
    return by_serial;
  return std::ranges::find_if(left, [&](const Device& gone) {
    const auto& id = gone.pad.identity;
    return id.serial.empty() && (id.vendor | id.product) != 0 && id.vendor == pad.vendor &&
           id.product == pad.product;
  });
}

}  // namespace

void AssignOrdinals(const std::vector<Device>& previous, std::vector<Device>& seen,
                    std::vector<Device>& left, bool remember) {
  std::vector<bool> fresh(seen.size(), false);
  for (size_t i = 0; i < seen.size(); ++i) {
    const auto existing = std::ranges::find_if(
        previous, [&](const Device& device) { return device.key == seen[i].key; });
    if (existing != previous.end()) {
      seen[i].ordinal = existing->ordinal;
    } else {
      fresh[i] = true;
    }
  }

  auto taken = [&](u32 candidate) {
    for (size_t j = 0; j < seen.size(); ++j) {
      if (!fresh[j] && !seen[j].synthetic && seen[j].ordinal == candidate) {
        return true;
      }
    }
    return false;
  };

  // A pad that has an XInput slot keeps it as its user, whatever order a driver lists it in.
  for (size_t i = 0; i < seen.size(); ++i) {
    const i32 slot = seen[i].pad.identity.xinput_slot;
    if (!fresh[i] || seen[i].synthetic || slot < 0 || slot >= static_cast<i32>(kMaxUsers) ||
        taken(static_cast<u32>(slot))) {
      continue;
    }
    seen[i].ordinal = static_cast<u32>(slot);
    fresh[i] = false;
  }

  // A pad that comes back takes the player it left, when nobody holds it.
  for (size_t i = 0; i < seen.size(); ++i) {
    if (!fresh[i] || seen[i].synthetic)
      continue;
    const auto gone = FindLeft(left, seen[i].pad.identity);
    if (gone == left.end() || taken(gone->ordinal))
      continue;
    seen[i].ordinal = gone->ordinal;
    fresh[i] = false;
    left.erase(gone);
  }

  auto waited_for = [&](u32 candidate) {
    return std::ranges::any_of(left, [&](const Device& gone) { return gone.ordinal == candidate; });
  };
  for (size_t i = 0; i < seen.size(); ++i) {
    if (!fresh[i]) {
      continue;
    }
    if (seen[i].synthetic) {
      seen[i].ordinal = kSyntheticOrdinal;
    } else {
      // The lowest free player no pad that left is waiting for, else the lowest free player.
      u32 ordinal = 0;
      while (taken(ordinal) || (ordinal < kMaxUsers && waited_for(ordinal))) {
        ++ordinal;
      }
      if (ordinal >= kMaxUsers) {
        ordinal = 0;
        while (taken(ordinal)) {
          ++ordinal;
        }
      }
      seen[i].ordinal = ordinal;
    }
    fresh[i] = false;
  }

  for (const Device& old : previous) {
    const auto& id = old.pad.identity;  // a pad with no serial and no model can never be matched
    if (!remember || old.synthetic || old.ordinal >= kMaxUsers ||
        (id.serial.empty() && (id.vendor | id.product) == 0) ||
        std::ranges::any_of(seen, [&](const Device& device) { return device.key == old.key; }))
      continue;
    left.push_back(old);
  }
  // A player held by a pad now present is not waited for any more.
  std::erase_if(left, [&](const Device& gone) { return taken(gone.ordinal); });

  std::ranges::stable_sort(seen,
                           [](const Device& a, const Device& b) { return a.ordinal < b.ordinal; });
}

std::array<std::vector<DeviceKey>, kMaxUsers> AssignUsers(const std::vector<Device>& devices,
                                                          bool shared) {
  std::array<std::vector<DeviceKey>, kMaxUsers> users;
  for (const Device& device : devices) {
    if (shared || device.synthetic) {
      users[0].push_back(device.key);
    } else if (device.ordinal < kMaxUsers) {
      users[device.ordinal].push_back(device.key);
    }
  }
  return users;
}

}  // namespace rex::hid::detail

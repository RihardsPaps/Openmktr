// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_sequence.h"

#include <cassert>
#include <cstddef>
#include <type_traits>
#include <utility>

int main() {
  using Sequence = capsule_arena::Sequence<size_t>;
  static_assert(!std::is_copy_constructible<Sequence::Builder>::value);
  static_assert(!std::is_copy_assignable<Sequence::Builder>::value);
  Sequence::Builder builder;
  for (size_t i = 0; i < 34000; ++i)
    assert(builder.Append(i));
  Sequence original = std::move(builder).Freeze();
  assert(original.size() == 34000);
  assert(!original.OwnedCapacityBound(1));
  const auto capacity = original.OwnedCapacityBound(8 * 1024 * 1024);
  assert(capacity && *capacity >= original.size() * sizeof(size_t));
  assert(builder.Append(99));
  assert(*original.Get(0) == 0);
  assert(!original.Get(34000));
  Sequence changed;
  assert(original.Replace(32768, 42, &changed));
  assert(*original.Get(32768) == 32768);
  assert(*changed.Get(32768) == 42);
  assert(*changed.Get(32767) == 32767);
  assert(*changed.Get(33999) == 33999);
  assert(original.Get(0) == changed.Get(0));  // An untouched leaf is shared.
  assert(!changed.Replace(34000, 9, &original));
  assert(*original.Get(32768) == 32768);
  original = Sequence();
  assert(*changed.Get(32768) == 42);  // New generation owns shared pages.

  using TinySequence = capsule_arena::Sequence<int, 4 * sizeof(int)>;
  TinySequence::Builder limited;
  for (int i = 0; i < 4; ++i)
    assert(limited.Append(i));
  assert(!limited.Append(4));
  const auto bounded = std::move(limited).Freeze();
  assert(bounded.size() == 4 && *bounded.Get(3) == 3);
}

#pragma once

#include "base.h"

// Fixed-capacity ring buffer: the oldest item sits at `head`, `count` items
// are live, and pushes past capacity drop the oldest item. The storage must
// be zero-initialized before first use (arena `push_*`/`mem_zero` already
// provide that); `ring_clear` returns it to the empty state.
template <typename T, u32 Capacity>
struct RingBuffer {
  static_assert(Capacity > 0, "RingBuffer capacity must be nonzero");

  T items[Capacity];
  u32 head;
  u32 count;
};

template <typename T, u32 Capacity>
void ring_clear(RingBuffer<T, Capacity>* ring) {
  DCHECK(ring);
  ring->head = 0;
  ring->count = 0;
}

template <typename T, u32 Capacity>
bool ring_empty(RingBuffer<T, Capacity> const* ring) {
  DCHECK(ring);
  return ring->count == 0;
}

// Pushes `item` as the newest entry. When the ring is full the oldest entry
// is dropped and its slot reused, preserving the order of the survivors.
template <typename T, u32 Capacity>
void ring_push_drop_oldest(RingBuffer<T, Capacity>* ring, T const* item) {
  DCHECK(ring);
  DCHECK(item);
  u32 slot = (ring->head + ring->count) % Capacity;
  if (ring->count >= Capacity) {
    ring->head = (ring->head + 1u) % Capacity;
  } else {
    ring->count++;
  }
  ring->items[slot] = *item;
}

// Removes the oldest entry and returns it, or null when empty. The pointer
// aliases ring storage, so consume the item before the next push.
template <typename T, u32 Capacity>
T const* ring_pop_oldest(RingBuffer<T, Capacity>* ring) {
  DCHECK(ring);
  if (ring->count == 0) {
    return nullptr;
  }
  T const* item = &ring->items[ring->head];
  ring->head = (ring->head + 1u) % Capacity;
  ring->count--;
  return item;
}

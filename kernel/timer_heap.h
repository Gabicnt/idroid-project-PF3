// SPDX-License-Identifier: GPL-3.0-or-later

// Min-heap of item ids (here: knote indices) ordered by deadline, for the
// kevent timer thread (#10). deadline_of(id) is the caller's deadline for an
// item (Knote.deadline in kevent.cpp; a plain array in the host test), so
// there is a single source of truth and no stale copy in the heap.
// Positions are tracked inside the heap (pos[id]), so removing or updating
// an arbitrary item is O(log n); every swap updates both items' positions.
// All operations assume the caller holds the kevent lock (g_lock): the heap
// itself has no lock.
#pragma once

#include <cstdint>

namespace idroid::timer_heap {

struct MinHeap {
  using DeadlineOf = uint64_t (*)(int id);
  static constexpr int kMax = 16384;  // ids are knote indices (kMaxKnotes)
  int heap[kMax];                     // heap[p] = id at position p
  int pos[kMax];  // pos[id] = position of id in heap, or -1 when not in the heap
  int n = 0;      // items in the heap
  DeadlineOf deadline_of;

  explicit MinHeap(DeadlineOf d) : deadline_of(d) {
    for (int i = 0; i < kMax; ++i) pos[i] = -1;
  }

  bool contains(int id) const { return id >= 0 && id < kMax && pos[id] >= 0; }
  int peek() const { return n > 0 ? heap[0] : -1; }
  uint64_t peek_deadline() const { return n > 0 ? deadline_of(heap[0]) : UINT64_MAX; }

  // Inserts id. If it is already in the heap, restores the heap property for
  // its (possibly changed) deadline instead.
  void push(int id) {
    if (id < 0 || id >= kMax) return;
    if (contains(id)) { update(id); return; }
    heap[n] = id;
    pos[id] = n;
    ++n;
    sift_up(n - 1);
  }

  // Removes id. A no-op when id is not in the heap.
  void remove(int id) {
    if (!contains(id)) return;
    int p = pos[id];
    int last = heap[n - 1];
    --n;
    pos[id] = -1;
    if (p == n) return;  // it was the last item
    heap[p] = last;
    pos[last] = p;
    sift_up(p);
    sift_down(p);
  }

  // Removes and returns the item with the smallest deadline, or -1.
  int pop() {
    if (n <= 0) return -1;
    int top = heap[0];
    remove(top);
    return top;
  }

  // The deadline of id changed: restore the heap property around it.
  void update(int id) {
    if (!contains(id)) return;
    int p = pos[id];
    sift_up(p);
    sift_down(p);
  }

 private:
  void swap_at(int a, int b) {
    if (a == b) return;
    int ia = heap[a], ib = heap[b];
    heap[a] = ib;
    heap[b] = ia;
    pos[ia] = b;
    pos[ib] = a;
  }
  void sift_up(int p) {
    while (p > 0) {
      int parent = (p - 1) / 2;
      if (deadline_of(heap[p]) >= deadline_of(heap[parent])) break;
      swap_at(p, parent);
      p = parent;
    }
  }
  void sift_down(int p) {
    while (true) {
      int left = 2 * p + 1, right = 2 * p + 2, smallest = p;
      if (left < n && deadline_of(heap[left]) < deadline_of(heap[smallest])) smallest = left;
      if (right < n && deadline_of(heap[right]) < deadline_of(heap[smallest])) smallest = right;
      if (smallest == p) break;
      swap_at(p, smallest);
      p = smallest;
    }
  }
};

}  // namespace idroid::timer_heap

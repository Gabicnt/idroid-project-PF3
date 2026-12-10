// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/timer_heap.h (min-heap of timer deadlines, #10):
// push/pop order, remove of an arbitrary item, deadline update, and a
// randomized stress that checks the heap property and the pos[] index after
// every operation. Pure header, runs on the build machine with the system
// compiler (x86_64); the aarch64 path is proven by the ikernel build
// (scripts/build.sh) and the NDK build below.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/timer_heap.h"

using namespace idroid::timer_heap;

static uint64_t g_deadlines[MinHeap::kMax];
static uint64_t test_deadline(int id) { return g_deadlines[id]; }

static int failures = 0;
#define CHECK(cond, ...) do { \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// The heap property holds and pos[] matches the heap contents.
static void check_invariants(MinHeap& h) {
  for (int p = 0; p < h.n; ++p) {
    int id = h.heap[p];
    CHECK(h.pos[id] == p, "pos[%d] is %d, should be %d", id, h.pos[id], p);
    int left = 2 * p + 1, right = 2 * p + 2;
    if (left < h.n) CHECK(g_deadlines[h.heap[left]] >= g_deadlines[id],
                          "heap property broken at %d (child %d smaller)", p, left);
    if (right < h.n) CHECK(g_deadlines[h.heap[right]] >= g_deadlines[id],
                           "heap property broken at %d (child %d smaller)", p, right);
  }
}

int main() {
  std::memset(g_deadlines, 0, sizeof g_deadlines);
  MinHeap h(test_deadline);

  CHECK(h.peek() == -1, "empty heap peek should be -1");
  CHECK(h.pop() == -1, "empty heap pop should be -1");

  // Push in decreasing deadline order; the top is always the smallest.
  for (int i = 0; i < 10; ++i) {
    g_deadlines[i] = static_cast<uint64_t>(100 - i * 10);
    h.push(i);
    CHECK(h.peek() == i, "after pushing id %d (deadline %llu), top should be %d, got %d",
          i, (unsigned long long)g_deadlines[i], i, h.peek());
  }
  CHECK(h.n == 10, "heap should have 10 items, has %d", h.n);
  check_invariants(h);

  // Pop returns ids in non-decreasing deadline order.
  uint64_t prev = 0;
  for (int i = 0; i < 10; ++i) {
    int id = h.pop();
    CHECK(id == 9 - i, "pop %d should return id %d, got %d", i, 9 - i, id);
    CHECK(g_deadlines[id] >= prev, "pop order not non-decreasing");
    prev = g_deadlines[id];
    check_invariants(h);
  }
  CHECK(h.n == 0, "heap should be empty after 10 pops, has %d", h.n);

  // Remove an arbitrary (middle) item, then a leaf, then the top.
  for (int i = 0; i < 8; ++i) { g_deadlines[i] = static_cast<uint64_t>(i * 5 + 3); h.push(i); }
  h.remove(3);
  CHECK(!h.contains(3), "id 3 should not be in the heap after remove");
  CHECK(h.n == 7, "heap should have 7 items after remove, has %d", h.n);
  CHECK(h.pos[3] == -1, "pos[3] should be -1 after remove, is %d", h.pos[3]);
  check_invariants(h);
  h.remove(7);
  CHECK(h.n == 6, "heap should have 6 items after removing 7, has %d", h.n);
  check_invariants(h);
  int top = h.peek();
  h.remove(top);
  CHECK(!h.contains(top), "top id %d should not be in the heap after remove", top);
  check_invariants(h);
  h.remove(3);  // removing an id that is not there is a no-op
  CHECK(h.n == 5, "removing an absent id changed the heap size to %d", h.n);

  // Update: move a deadline earlier (sifts up) and later (sifts down).
  // Heap now holds ids {1,2,4,5,6} with deadlines {8,13,23,28,33}
  // (0 was removed as the top, 3 and 7 were removed above).
  g_deadlines[5] = 1;
  h.update(5);
  CHECK(h.peek() == 5, "after moving id 5 to deadline 1, top should be 5, got %d", h.peek());
  check_invariants(h);
  g_deadlines[5] = 100;
  h.update(5);
  CHECK(h.peek() == 1, "after moving id 5 to deadline 100, top should be 1, got %d", h.peek());
  check_invariants(h);
  // Pushing an id that is already in the heap updates it instead of duplicating.
  g_deadlines[4] = 2;
  h.push(4);
  CHECK(h.n == 5, "push of a contained id duplicated it (n=%d)", h.n);
  CHECK(h.peek() == 4, "after pushing id 4 with deadline 2, top should be 4, got %d", h.peek());
  check_invariants(h);

  // Randomized stress: push/remove/update/pop, checking invariants each step
  // and that pops come out in non-decreasing deadline order.
  {
    MinHeap s(test_deadline);
    uint64_t rng = 0x12345678abcdefull;
    auto next_rand = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    bool in_heap[64] = {};
    for (int step = 0; step < 20000; ++step) {
      int op = static_cast<int>(next_rand() % 4);
      int id = static_cast<int>(next_rand() % 64);
      if (op == 0) {
        g_deadlines[id] = next_rand() % 1000;
        s.push(id);
        in_heap[id] = true;
      } else if (op == 1) {
        s.remove(id);
        in_heap[id] = false;
      } else if (op == 2) {
        g_deadlines[id] = next_rand() % 1000;
        s.update(id);
      } else {
        int t = s.peek();
        if (t >= 0) {
          int p = s.pop();
          CHECK(p == t, "pop returned %d, peek said %d", p, t);
          in_heap[p] = false;
        }
      }
      for (int i = 0; i < 64; ++i) CHECK(s.contains(i) == in_heap[i],
                                          "contains(%d) is %d, expected %d (step %d)",
                                          i, (int)s.contains(i), (int)in_heap[i], step);
      check_invariants(s);
      if (failures > 20) { std::printf("too many failures, stopping stress early\n"); break; }
    }
    // Drain: pops come out in non-decreasing deadline order.
    uint64_t last = 0;
    while (s.n > 0) {
      int id = s.pop();
      CHECK(g_deadlines[id] >= last, "drain pop out of order (id %d deadline %llu < %llu)",
            id, (unsigned long long)g_deadlines[id], (unsigned long long)last);
      last = g_deadlines[id];
    }
  }

  if (failures) {
    std::printf("timerheaptest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("timerheaptest: all ok\n");
  return 0;
}

/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dxmt {

/**
 * A per-frame ledger for the D3D12 backend, off unless DXMT_D3D12_PROFILE is
 * set to anything but "0".
 *
 * Why this exists: the only way to tell where a frame's time goes is to count
 * the work the backend actually encodes and time the parts that run on the CPU.
 * A frame that shows 1.5 FPS with 200 draws and 8 passes is a GPU problem; the
 * same frame with 2000 passes or 12 ms of encoding is a backend problem. Both
 * numbers come out of here, and neither needs a profiler attached.
 *
 * Counters are atomic because command lists are recorded from several threads;
 * they are reset on every frame boundary so one line describes one frame.
 */
namespace profile {

struct Counters {
  std::atomic<uint64_t> render_passes{0};
  std::atomic<uint64_t> compute_passes{0};
  std::atomic<uint64_t> blit_passes{0};
  std::atomic<uint64_t> draws{0};
  std::atomic<uint64_t> dispatches{0};
  std::atomic<uint64_t> barriers{0};
  std::atomic<uint64_t> copies{0};
  std::atomic<uint64_t> clears{0};
  std::atomic<uint64_t> resolves{0};
  std::atomic<uint64_t> bundles{0};
  std::atomic<uint64_t> cmd_lists{0};
  std::atomic<uint64_t> shader_compiles{0};
  std::atomic<uint64_t> pso_created{0};
  std::atomic<uint64_t> submit_ns{0};
  std::atomic<uint64_t> compile_ns{0};

  void reset() {
    render_passes = 0;
    compute_passes = 0;
    blit_passes = 0;
    draws = 0;
    dispatches = 0;
    barriers = 0;
    copies = 0;
    clears = 0;
    resolves = 0;
    bundles = 0;
    cmd_lists = 0;
    shader_compiles = 0;
    pso_created = 0;
    submit_ns = 0;
    compile_ns = 0;
  }

  uint64_t passes() const {
    return render_passes.load(std::memory_order_relaxed) + compute_passes.load(std::memory_order_relaxed) +
           blit_passes.load(std::memory_order_relaxed);
  }
};

inline bool
enabled() {
  static const bool value = []() {
    const char *env = getenv("DXMT_D3D12_PROFILE");
    return env && *env && strcmp(env, "0") != 0;
  }();
  return value;
}

/**
 * Verbose mode also prints a line per ExecuteCommandLists batch, which is what
 * a headless test (no swapchain, so no Present) has to use to see anything.
 */
inline bool
verbose() {
  static const bool value = []() {
    const char *env = getenv("DXMT_D3D12_PROFILE");
    return env && (strcmp(env, "2") == 0 || strcmp(env, "verbose") == 0);
  }();
  return value;
}

inline Counters &
counters() {
  static Counters instance;
  return instance;
}

struct Timer {
  std::chrono::steady_clock::time_point start;
  Timer() : start(std::chrono::steady_clock::now()) {}
  uint64_t
  elapsed_ns() const {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now() - start
    )
        .count();
  }
};

/**
 * Times a scope into one of the nanosecond slots, but only when the switch is
 * on, so the default path costs a predictable branch and nothing else.
 */
struct ScopedTime {
  std::atomic<uint64_t> *slot;
  std::chrono::steady_clock::time_point start;
  explicit ScopedTime(std::atomic<uint64_t> &target)
      : slot(enabled() ? &target : nullptr) {
    if (slot)
      start = std::chrono::steady_clock::now();
  }
  ~ScopedTime() {
    if (!slot)
      return;
    slot->fetch_add(
        (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start
        )
            .count(),
        std::memory_order_relaxed
    );
  }
};

inline void
bump(std::atomic<uint64_t> &slot, uint64_t by = 1) {
  if (enabled())
    slot.fetch_add(by, std::memory_order_relaxed);
}

/**
 * Called once per presented frame. Prints the accumulated ledger and the frame
 * interval, then resets the counters so the next line is the next frame.
 */
inline void
dump(const char *tag) {
  if (!enabled())
    return;
  static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
  static uint64_t frame = 0;
  auto now = std::chrono::steady_clock::now();
  auto dt_ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count();
  last = now;
  auto &c = counters();
  double dt_ms = dt_ns / 1e6;
  double fps = dt_ns ? 1e9 / (double)dt_ns : 0.0;
  fprintf(
      stderr,
      "D3D12 %s=%llu dt=%.2fms fps=%.2f | pass r=%llu c=%llu b=%llu | draw=%llu dispatch=%llu "
      "copy=%llu clear=%llu resolve=%llu bundle=%llu bar=%llu | lists=%llu submit=%.2fms | "
      "pso=%llu shader=%llu compile=%.2fms\n",
      tag, (unsigned long long)frame++, dt_ms, fps, (unsigned long long)c.render_passes.load(),
      (unsigned long long)c.compute_passes.load(), (unsigned long long)c.blit_passes.load(),
      (unsigned long long)c.draws.load(), (unsigned long long)c.dispatches.load(),
      (unsigned long long)c.copies.load(), (unsigned long long)c.clears.load(),
      (unsigned long long)c.resolves.load(), (unsigned long long)c.bundles.load(),
      (unsigned long long)c.barriers.load(), (unsigned long long)c.cmd_lists.load(),
      c.submit_ns.load() / 1e6, (unsigned long long)c.pso_created.load(),
      (unsigned long long)c.shader_compiles.load(), c.compile_ns.load() / 1e6
  );
  fflush(stderr);
  c.reset();
}

inline void
frame_boundary() {
  dump("frame");
}

inline void
batch_boundary() {
  if (!verbose())
    return;
  dump("batch");
}

} // namespace profile
} // namespace dxmt

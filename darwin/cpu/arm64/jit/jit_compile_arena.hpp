// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

namespace uml::cpu::arm64::jit {

/*
 * Storage for the working containers of one compilation: the emitter's
 * words, labels and patches, and the compilers' cold-path lists. An executor
 * owns one, empties it before each compilation, and so a compilation that
 * fits allocates nothing from the heap; the containers it outgrows the arena
 * with take heap storage for the rest of that compilation, as they would
 * without one.
 *
 * Memory is handed out in order and never returned one piece at a time:
 * reset() takes all of it back, and no container may be used across one. A
 * compilation's Result spans point into its compiler's containers: they are
 * valid while the compiler lives (a container that spilled to the heap frees
 * that buffer when the compiler is destroyed) and never past a reset(). A
 * second compiler made while the first is alive does not reset the arena; it
 * takes what is left and the heap beyond that. The capacity is fixed when the
 * arena is made and is part of the executor's accounted cache budget
 * (jit_cache_geometry.hpp). The arena is not thread safe; one executor, and
 * so one thread at a time, compiles with it.
 */
class CompileArena final {
public:
  /* An arena of no capacity allocates nothing: every request is the heap's. */
  explicit CompileArena(std::size_t capacity)
      : storage_{capacity == 0
                     ? nullptr
                     : std::make_unique_for_overwrite<std::byte[]>(capacity)},
        capacity_{capacity} {}

  CompileArena(const CompileArena &) = delete;
  CompileArena &operator=(const CompileArena &) = delete;

  /* The bytes the arena holds, as total_bytes() charges them. */
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::size_t used() const noexcept { return used_; }

  void reset() noexcept { used_ = 0; }

  /* Takes back what was handed out since mark(), for a scratch compilation
   * whose containers are gone. */
  [[nodiscard]] std::size_t mark() const noexcept { return used_; }
  void rewind(std::size_t mark) noexcept { used_ = mark; }

  /* Null when the request does not fit. */
  [[nodiscard]] void *allocate(std::size_t bytes,
                               std::size_t alignment) noexcept {
    if (capacity_ == 0)
      return nullptr;
    const auto base = reinterpret_cast<std::uintptr_t>(storage_.get());
    const auto start =
        (base + used_ + alignment - 1U) & ~(std::uintptr_t{alignment} - 1U);
    const auto offset = start - base;
    if (offset > capacity_ || bytes > capacity_ - offset)
      return nullptr;
    used_ = offset + bytes;
    return reinterpret_cast<void *>(start);
  }

  [[nodiscard]] bool owns(const void *pointer) const noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(pointer);
    const auto base = reinterpret_cast<std::uintptr_t>(storage_.get());
    return address >= base && address < base + capacity_;
  }

private:
  std::unique_ptr<std::byte[]> storage_;
  std::size_t capacity_{};
  std::size_t used_{};
};

/* The allocator of a compilation's containers: the arena while it has room,
 * the heap otherwise, and the heap alone when it names no arena (the tests'
 * compilers). Containers that share an arena compare equal. */
template <typename T> class ArenaAllocator final {
public:
  using value_type = T;

  ArenaAllocator() noexcept = default;
  explicit ArenaAllocator(CompileArena *arena) noexcept : arena_{arena} {}
  template <typename U>
  ArenaAllocator(const ArenaAllocator<U> &other) noexcept
      : arena_{other.arena()} {}

  [[nodiscard]] T *allocate(std::size_t count) {
    if (arena_ != nullptr)
      if (void *storage = arena_->allocate(count * sizeof(T), alignof(T)))
        return static_cast<T *>(storage);
    return std::allocator<T>{}.allocate(count);
  }

  void deallocate(T *pointer, std::size_t count) noexcept {
    if (arena_ != nullptr && arena_->owns(pointer))
      return;
    std::allocator<T>{}.deallocate(pointer, count);
  }

  [[nodiscard]] CompileArena *arena() const noexcept { return arena_; }

  template <typename U>
  [[nodiscard]] bool operator==(const ArenaAllocator<U> &other) const noexcept {
    return arena_ == other.arena();
  }

private:
  CompileArena *arena_{};
};

template <typename T> using ArenaVector = std::vector<T, ArenaAllocator<T>>;

} // namespace uml::cpu::arm64::jit

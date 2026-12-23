#pragma once

// The allocator behind Lesma's small objects, strings and list buffers.
//
// Blocks of up to SLAB_MAX_BYTES come from 64 KiB pages of one size class each (multiples of 16
// bytes). A page keeps its own free list, so allocating and freeing are a handful of
// instructions, and a page whose blocks are all free goes back to a pool every class draws from.
// All pages live in one reserved range of addresses, which is how `slabFree` tells a block of
// its own from one of malloc's: anything larger (and everything, when the range cannot be
// reserved, under LESMA_RT_MALLOC=1, or in an AddressSanitizer build) is malloc's.
//
// Threads: until `__lesma_rt_enable_mt` there is one heap, reached without thread-local storage.
// Afterwards each thread has its own; a block freed by a thread that does not own its page is
// pushed onto the owner's `remote` list, which the owner takes back when a page runs out. A heap
// outlives its thread: the next new thread takes it over.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace lesma::rt {

constexpr size_t SLAB_MAX_BYTES = 512U;
constexpr size_t SLAB_GRANULE = 16U;
constexpr size_t SLAB_CLASSES = SLAB_MAX_BYTES / SLAB_GRANULE + 1U;
constexpr size_t SLAB_PAGE_BYTES = size_t{64U} * 1024U;
constexpr size_t SLAB_RANGE_BYTES = size_t{64U} << 30U;

struct SlabHeap;

struct SlabPage {
  void* free;         // blocks of this page ready to be handed out
  int32_t used;       // blocks handed out (remote frees count once the owner takes them)
  int32_t notify;     // `used` at or below this after a free needs __lesma_slab_after_free
  uint32_t blockSize; // bytes
  uint32_t bump;      // offset of the first block never handed out
  SlabHeap* heap;     // its owner
  SlabPage* prev;     // the owner's pages of this class that have free blocks
  SlabPage* next;
};

struct SlabHeap {
  // The page each class allocates from (null at first).
  SlabPage* current[SLAB_CLASSES];
  SlabPage* partial[SLAB_CLASSES];
  std::atomic<void*> remote;
  SlabHeap* nextIdle;
};

// C names: programs do not link the C++ runtime, and the archive is checked for C++ symbols.
extern "C" {
extern uintptr_t __lesma_slab_base;          // the range's start; no address while there is none
extern std::atomic<uint8_t> __lesma_slab_mt; // several threads may be running
extern SlabHeap __lesma_slab_main_heap;
extern __thread SlabHeap* __lesma_slab_heap;

auto __lesma_slab_alloc_slow(SlabHeap* heap, size_t sizeClass) noexcept -> void*;
auto __lesma_slab_thread_heap() noexcept -> SlabHeap*;
void __lesma_slab_after_free(SlabPage* page) noexcept;
void __lesma_slab_free_remote(SlabPage* page, void* block) noexcept;
void __lesma_slab_enable_threads() noexcept;
/// The bytes that fit in `block`, which may be more than were asked for (0: unknown).
auto __lesma_slab_capacity(void* block) noexcept -> size_t;
auto __lesma_slab_realloc(void* block, size_t bytes) noexcept -> void*;
}

inline auto slabOwns(const void* block) noexcept -> bool {
  return reinterpret_cast<uintptr_t>(block) - __lesma_slab_base < SLAB_RANGE_BYTES;
}

inline auto slabPageOf(const void* block) noexcept -> SlabPage* {
  return reinterpret_cast<SlabPage*>(reinterpret_cast<uintptr_t>(block) &
                                     ~(static_cast<uintptr_t>(SLAB_PAGE_BYTES) - 1U));
}

inline auto slabAlloc(size_t bytes) noexcept -> void* {
  if (__builtin_expect(bytes > SLAB_MAX_BYTES, 0)) {
    return std::malloc(bytes);
  }
  const size_t sizeClass = (bytes + SLAB_GRANULE - 1U) / SLAB_GRANULE;
  SlabHeap* heap = &__lesma_slab_main_heap;
  if (__builtin_expect(__lesma_slab_mt.load(std::memory_order_relaxed) != 0U, 0)) {
    heap = __lesma_slab_heap;
    if (__builtin_expect(heap == nullptr, 0)) {
      heap = __lesma_slab_thread_heap();
    }
  }
  SlabPage* page = heap->current[sizeClass];
  if (__builtin_expect(page != nullptr, 1)) {
    if (void* block = page->free; __builtin_expect(block != nullptr, 1)) {
      page->free = *static_cast<void**>(block);
      ++page->used;
      return block;
    }
  }
  return __lesma_slab_alloc_slow(heap, sizeClass);
}

inline void slabFree(void* block) noexcept {
  if (__builtin_expect(!slabOwns(block), 0)) {
    std::free(block);
    return;
  }
  SlabPage* page = slabPageOf(block);
  if (__builtin_expect(__lesma_slab_mt.load(std::memory_order_relaxed) != 0U, 0) &&
      page->heap != __lesma_slab_heap) {
    __lesma_slab_free_remote(page, block);
    return;
  }
  *static_cast<void**>(block) = page->free;
  page->free = block;
  if (__builtin_expect(--page->used <= page->notify, 0)) {
    __lesma_slab_after_free(page);
  }
}

} // namespace lesma::rt

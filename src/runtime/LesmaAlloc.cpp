#include "LesmaAlloc.h"

#include <cstring>

#include "LesmaRuntime.h"
#include <pthread.h>
#include <sys/mman.h>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

#if defined(__linux__)
// Before glibc 2.34 these are not in the libc.so.6 a program links. A program that starts threads
// has them; without them a finished thread's heap is not taken over.
#pragma weak pthread_key_create
#pragma weak pthread_setspecific
#endif

namespace lesma::rt {

// While nothing is reserved the "range" starts at the top of the address space, where no block is.
constexpr uintptr_t NO_RANGE = ~static_cast<uintptr_t>(0) - SLAB_RANGE_BYTES + 1U;
constexpr uint32_t PAGE_HEADER_BYTES = 2U * SLAB_LINE_BYTES;
// When a free is more than a push: never for the page its class allocates from, when it empties one
// that waits with free blocks, and always for a page that had none.
constexpr int32_t NOTIFY_NEVER = -1;
constexpr int32_t NOTIFY_EMPTY = 0;
constexpr int32_t NOTIFY_ALWAYS = INT32_MAX;
constexpr uint32_t EXTEND_BYTES = 4096U; // blocks are made ready this much at a time
// Empty pages kept with their memory; the memory of further ones is given back to the system.
constexpr size_t WARM_POOL_PAGES = 512U;

static_assert(sizeof(SlabPage) <= PAGE_HEADER_BYTES);

uintptr_t __lesma_slab_base = NO_RANGE;
std::atomic<uint8_t> __lesma_slab_mt{0U};
SlabHeap __lesma_slab_main_heap{};
__thread SlabHeap* __lesma_slab_heap = nullptr;

namespace {

// Shared by all heaps, under g_lock: pages never used yet, pages given back, heaps without a
// thread.
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
bool g_rangeTried = false;
uintptr_t g_rangeNext = 0U;
uintptr_t g_rangeEnd = 0U;
SlabPage* g_pool = nullptr;
size_t g_poolPages = 0U;
SlabHeap* g_idleHeaps = nullptr;
pthread_key_t g_heapKey;
bool g_heapKeyMade = false;

void reserveRange() noexcept {
  g_rangeTried = true;
#if !defined(LESMA_RT_PLAIN_MALLOC)
  const char* plain = std::getenv("LESMA_RT_MALLOC");
  if (plain != nullptr && plain[0] == '1') {
    return;
  }
  int flags = MAP_PRIVATE | MAP_ANON;
#if defined(MAP_NORESERVE)
  flags |= MAP_NORESERVE;
#endif
  void* mapped = mmap(nullptr, SLAB_RANGE_BYTES, PROT_READ | PROT_WRITE, flags, -1, 0);
  if (mapped == MAP_FAILED) {
    return; // a limit on address space: malloc serves everything
  }
  __lesma_slab_base = reinterpret_cast<uintptr_t>(mapped);
  g_rangeNext =
      (__lesma_slab_base + SLAB_PAGE_BYTES - 1U) & ~(static_cast<uintptr_t>(SLAB_PAGE_BYTES) - 1U);
  g_rangeEnd = __lesma_slab_base + SLAB_RANGE_BYTES;
#endif
}

auto takePage() noexcept -> SlabPage* {
  pthread_mutex_lock(&g_lock);
  if (!g_rangeTried) {
    reserveRange();
  }
  SlabPage* page = g_pool;
  if (page != nullptr) {
    g_pool = page->next;
    --g_poolPages;
  } else if (g_rangeNext + SLAB_PAGE_BYTES <= g_rangeEnd) {
    page = reinterpret_cast<SlabPage*>(g_rangeNext);
    g_rangeNext += SLAB_PAGE_BYTES;
  }
  pthread_mutex_unlock(&g_lock);
  return page;
}

void givePageBack(SlabPage* page) noexcept {
  pthread_mutex_lock(&g_lock);
  const bool cold = g_poolPages >= WARM_POOL_PAGES;
  if (cold) {
    // All but the first system page, which holds the link (system pages are at most 16 KiB on
    // the platforms Lesma runs on; one that is larger makes this a no-op error).
    constexpr size_t KEPT_BYTES = size_t{16U} * 1024U;
#if defined(MADV_FREE)
    madvise(reinterpret_cast<char*>(page) + KEPT_BYTES, SLAB_PAGE_BYTES - KEPT_BYTES, MADV_FREE);
#else
    madvise(reinterpret_cast<char*>(page) + KEPT_BYTES, SLAB_PAGE_BYTES - KEPT_BYTES,
            MADV_DONTNEED);
#endif
  }
  page->next = g_pool;
  g_pool = page;
  ++g_poolPages;
  pthread_mutex_unlock(&g_lock);
}

inline auto classOf(const SlabPage* page) noexcept -> size_t {
  return page->blockSize / SLAB_GRANULE;
}

// Makes the next few untouched blocks of a page ready, in address order.
auto extendPage(SlabPage* page) noexcept -> bool {
  char* const base = reinterpret_cast<char*>(page);
  const uint32_t size = page->blockSize;
  const auto left = static_cast<uint32_t>((SLAB_PAGE_BYTES - page->bump) / size);
  if (left == 0U) {
    return false;
  }
  uint32_t count = EXTEND_BYTES / size;
  count = count > left ? left : count;
  char* block = base + page->bump;
  page->bump += count * size;
  page->free = block;
  for (uint32_t i = 1U; i < count; ++i) {
    *reinterpret_cast<void**>(block) = block + size;
    block += size;
  }
  *reinterpret_cast<void**>(block) = nullptr;
  return true;
}

void linkPartial(SlabHeap* heap, SlabPage* page) noexcept {
  const size_t sizeClass = classOf(page);
  page->notify = NOTIFY_EMPTY;
  page->prev = nullptr;
  page->next = heap->partial[sizeClass];
  if (page->next != nullptr) {
    page->next->prev = page;
  }
  heap->partial[sizeClass] = page;
}

void unlinkPartial(SlabHeap* heap, SlabPage* page) noexcept {
  if (page->prev != nullptr) {
    page->prev->next = page->next;
  } else {
    heap->partial[classOf(page)] = page->next;
  }
  if (page->next != nullptr) {
    page->next->prev = page->prev;
  }
}

// Frees what other threads freed for this heap. True if there was anything.
auto takeRemote(SlabHeap* heap) noexcept -> bool {
  void* block = heap->remote.exchange(nullptr, std::memory_order_acquire);
  if (block == nullptr) {
    return false;
  }
  while (block != nullptr) {
    void* const next = *static_cast<void**>(block);
    SlabPage* page = slabPageOf(block);
    *static_cast<void**>(block) = page->free;
    page->free = block;
    if (--page->used <= page->notify) {
      __lesma_slab_after_free(page);
    }
    block = next;
  }
  return true;
}

// Puts a chain of blocks on the list their owner takes back.
void pushRemote(SlabHeap* owner, void* first, void* last) noexcept {
  void* head = owner->remote.load(std::memory_order_relaxed);
  do {
    *static_cast<void**>(last) = head;
  } while (!owner->remote.compare_exchange_weak(head, first, std::memory_order_release,
                                                std::memory_order_relaxed));
}

void flushOutgoing(SlabHeap* heap) noexcept {
  if (heap->outgoingCount != 0U) {
    pushRemote(heap->outgoingTo, heap->outgoing, heap->outgoingLast);
    heap->outgoingCount = 0U;
  }
}

void retireThreadHeap(void* heapPtr) noexcept {
  auto* heap = static_cast<SlabHeap*>(heapPtr);
  flushOutgoing(heap);
  __lesma_slab_heap = nullptr;
  pthread_mutex_lock(&g_lock);
  heap->nextIdle = g_idleHeaps;
  g_idleHeaps = heap;
  pthread_mutex_unlock(&g_lock);
}

inline auto pop(SlabPage* page) noexcept -> void* {
  void* block = page->free;
  page->free = *static_cast<void**>(block);
  ++page->used;
  return block;
}

} // namespace

auto __lesma_slab_alloc_slow(SlabHeap* heap, size_t sizeClass) noexcept -> void* {
  if (sizeClass == 0U) {
    sizeClass = 1U;
  }
  SlabPage* page = heap->current[sizeClass];
  if (heap->remote.load(std::memory_order_relaxed) != nullptr) {
    takeRemote(heap);
  }
  if (page != nullptr) {
    if (page->free != nullptr || extendPage(page)) {
      return pop(page);
    }
    // Every block is in use: the page waits, in no list, for its next free.
    page->notify = NOTIFY_ALWAYS;
    heap->current[sizeClass] = nullptr;
  }
  page = heap->partial[sizeClass];
  if (page != nullptr) {
    unlinkPartial(heap, page);
    page->notify = NOTIFY_NEVER;
    heap->current[sizeClass] = page;
    if (page->free != nullptr || extendPage(page)) {
      return pop(page);
    }
  }
  page = takePage();
  if (page == nullptr) {
    return std::malloc(sizeClass * SLAB_GRANULE);
  }
  page->free = nullptr;
  page->used = 0;
  page->notify = NOTIFY_NEVER;
  page->blockSize = static_cast<uint32_t>(sizeClass * SLAB_GRANULE);
  page->bump = PAGE_HEADER_BYTES;
  page->heap = heap;
  page->prev = nullptr;
  page->next = nullptr;
  heap->current[sizeClass] = page;
  extendPage(page);
  return pop(page);
}

auto __lesma_slab_thread_heap() noexcept -> SlabHeap* {
  pthread_mutex_lock(&g_lock);
  SlabHeap* heap = g_idleHeaps;
  if (heap != nullptr) {
    g_idleHeaps = heap->nextIdle;
  }
  pthread_mutex_unlock(&g_lock);
  if (heap == nullptr) {
    void* memory = nullptr;
    if (posix_memalign(&memory, SLAB_LINE_BYTES, sizeof(SlabHeap)) != 0) {
      std::abort();
    }
    heap = static_cast<SlabHeap*>(std::memset(memory, 0, sizeof(SlabHeap)));
  }
  __lesma_slab_heap = heap;
  if (g_heapKeyMade) {
    pthread_setspecific(g_heapKey, heap);
  }
  return heap;
}

void __lesma_slab_after_free(SlabPage* page) noexcept {
  SlabHeap* heap = page->heap;
  if (page->notify == NOTIFY_ALWAYS) {
    linkPartial(heap, page);
  }
  if (page->used == 0) {
    unlinkPartial(heap, page);
    givePageBack(page);
  }
}

void __lesma_slab_free_remote(SlabPage* page, void* block) noexcept {
  SlabHeap* const owner = page->heap;
  SlabHeap* const heap = __lesma_slab_heap;
  if (heap == nullptr) { // a thread that has allocated nothing
    pushRemote(owner, block, block);
    return;
  }
  if (heap->outgoingTo != owner) {
    flushOutgoing(heap);
    heap->outgoingTo = owner;
  }
  if (heap->outgoingCount == 0U) {
    heap->outgoingLast = block;
  } else {
    *static_cast<void**>(block) = heap->outgoing;
  }
  heap->outgoing = block;
  if (++heap->outgoingCount == SLAB_REMOTE_BATCH) {
    flushOutgoing(heap);
  }
}

void __lesma_slab_enable_threads() noexcept {
  if (__lesma_slab_mt.load(std::memory_order_relaxed) != 0U) {
    return;
  }
  // The only thread so far keeps the heap it has been using.
  __lesma_slab_heap = &__lesma_slab_main_heap;
#if defined(__linux__)
  if (pthread_key_create == nullptr) {
    __lesma_slab_mt.store(1U, std::memory_order_seq_cst);
    return;
  }
#endif
  g_heapKeyMade = pthread_key_create(&g_heapKey, &retireThreadHeap) == 0;
  __lesma_slab_mt.store(1U, std::memory_order_seq_cst);
}

auto __lesma_slab_capacity(void* block) noexcept -> size_t {
  if (slabOwns(block)) {
    return slabPageOf(block)->blockSize;
  }
#if defined(__APPLE__)
  return malloc_size(block);
#elif defined(__linux__)
  return malloc_usable_size(block);
#else
  return 0U;
#endif
}

auto __lesma_slab_realloc(void* block, size_t bytes) noexcept -> void* {
  if (block == nullptr) {
    return slabAlloc(bytes);
  }
  if (!slabOwns(block)) {
    return std::realloc(block, bytes);
  }
  const size_t had = slabPageOf(block)->blockSize;
  if (bytes <= had) {
    return block;
  }
  void* moved = slabAlloc(bytes);
  std::memcpy(moved, block, had);
  slabFree(block);
  return moved;
}

} // namespace lesma::rt

extern "C" {

auto __lesma_rt_alloc(int64_t bytes) noexcept -> void* {
  return lesma::rt::slabAlloc(static_cast<size_t>(bytes));
}

void __lesma_rt_free(void* block) noexcept { lesma::rt::slabFree(block); }

auto __lesma_rt_realloc(void* block, int64_t bytes) noexcept -> void* {
  return lesma::rt::__lesma_slab_realloc(block, static_cast<size_t>(bytes));
}

} // extern "C"

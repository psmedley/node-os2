// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#define INCL_BASE
#define INCL_EXAPIS
#include <os2.h>

// TODO: Use map/unmap for the moment (port to native later).
#include <sys/mman.h>
#include <unistd.h>

#include <optional>

#include "src/base/macros.h"
#include "src/base/platform/mutex.h"
#include "src/base/platform/platform-posix-time.h"
#include "src/base/platform/platform-posix.h"
#include "src/base/platform/platform.h"

namespace v8 {
namespace base {

namespace {

ULONG GetProtectionFromMemoryPermission(OS::MemoryPermission access) {
  switch (access) {
    case OS::MemoryPermission::kNoAccess:
    case OS::MemoryPermission::kNoAccessWillJitLater:
      return 0;  // no permissions
    case OS::MemoryPermission::kRead:
      return PAG_READ;
    case OS::MemoryPermission::kReadWrite:
      return PAG_READ | PAG_WRITE;
    case OS::MemoryPermission::kReadWriteExecute:
      return PAG_READ | PAG_WRITE | PAG_EXECUTE;
    case OS::MemoryPermission::kReadExecute:
      return PAG_READ | PAG_EXECUTE;
  }
  UNREACHABLE();
}

// mmap() based helpers (AllocateShared) need POSIX PROT_* flags rather than
// the native PAG_* ones returned above.
int GetPosixProtectionFromMemoryPermission(OS::MemoryPermission access) {
  switch (access) {
    case OS::MemoryPermission::kNoAccess:
    case OS::MemoryPermission::kNoAccessWillJitLater:
      return PROT_NONE;
    case OS::MemoryPermission::kRead:
      return PROT_READ;
    case OS::MemoryPermission::kReadWrite:
      return PROT_READ | PROT_WRITE;
    case OS::MemoryPermission::kReadWriteExecute:
      return PROT_READ | PROT_WRITE | PROT_EXEC;
    case OS::MemoryPermission::kReadExecute:
      return PROT_READ | PROT_EXEC;
  }
  UNREACHABLE();
}

// Serializes OS::Allocate(): aligning an allocation frees a padded block and
// re-allocates at an aligned address inside it, and other V8 threads
// allocating in that window would otherwise steal the range.
LazyMutex allocate_mutex = LAZY_MUTEX_INITIALIZER;

}  // namespace

TimezoneCache* OS::CreateTimezoneCache() {
  return new PosixDefaultTimezoneCache();
}

// static
void* OS::Allocate(void* address, size_t size, size_t alignment,
                   OS::MemoryPermission access) {
  size_t page_size = OS::AllocatePageSize();
  DCHECK_EQ(0, size % page_size);
  DCHECK_EQ(0, alignment % page_size);
  address = AlignedAddress(address, alignment);

  MutexGuard guard(allocate_mutex.Pointer());

  ULONG flags = GetProtectionFromMemoryPermission(access);
  if (flags == 0) // kNoAccess
    flags = PAG_READ; // OS/2 requires at least one permission bit.
  else
    flags |= PAG_COMMIT;
  if (address)
    flags |= OBJ_LOCATION;
  else
    flags |= OBJ_ANY;

  // Since this method is relaxed and must return at least something, we try
  // things in the following order:
  // 1. Allocate with OBJ_LOCATION if address is not nullptr.
  // 2. Fall back to any address with OBJ_ANY if OBJ_LOCATION fails.
  // 3. Fall back to low mem if OBJ_ANY (high mem) fails.

  void* base = address;
  APIRET arc = DosAllocMemEx(&base, size, flags);
  if (arc != NO_ERROR && (flags & (OBJ_LOCATION | OBJ_ANY))) {
    if (flags & OBJ_LOCATION) {
      flags &= ~OBJ_LOCATION;
      flags |= OBJ_ANY;
      arc = DosAllocMemEx(&base, size, flags);
    }
    if (arc != NO_ERROR) {
      flags &= ~OBJ_ANY;
      arc = DosAllocMemEx(&base, size, flags);
    }
  }
  if (arc != NO_ERROR) return nullptr;  // Can't allocate, we're OOM.

  // If address is suitably aligned, we're done.
  void* aligned_base = reinterpret_cast<void*>(
      RoundUp(reinterpret_cast<uintptr_t>(base), alignment));
  if (base == aligned_base) return base;

  // Otherwise, free it and try a larger allocation.
  CHECK_EQ(NO_ERROR, DosFreeMem(base));

  // Clear the hint. It's unlikely we can allocate at this address.
  address = nullptr;
  flags &= ~OBJ_ANY;

  // Add the maximum misalignment so we are guaranteed an aligned base address
  // in the allocated region.
  size_t padded_size = size + (alignment - page_size);
  const int kMaxAttempts = 8;
  aligned_base = nullptr;
  for (int i = 0; i < kMaxAttempts; ++i) {
    arc = DosAllocMemEx(&base, padded_size, flags | OBJ_ANY);
    if (arc != NO_ERROR)
      arc = DosAllocMemEx(&base, padded_size, flags);
    if (arc != NO_ERROR) return nullptr;  // Can't allocate, we're OOM.

    // Try to trim the allocation by freeing the padded allocation and then
    // calling VirtualAlloc at the aligned base.
    CHECK_EQ(NO_ERROR, DosFreeMem(base));
    aligned_base = reinterpret_cast<void*>(
        RoundUp(reinterpret_cast<uintptr_t>(base), alignment));
    base = aligned_base;
    arc = DosAllocMemEx(&base, size, flags | OBJ_LOCATION | OBJ_ANY);
    if (arc != NO_ERROR)
      arc = DosAllocMemEx(&base, padded_size, flags | OBJ_LOCATION);
    // We might not get the reduced allocation due to a race. In that case,
    // arc will be set to some error.
    if (arc == NO_ERROR) break;
  }
  // All attempts lost the race for the aligned range: report failure instead
  // of returning the (unallocated) aligned address.
  if (arc != NO_ERROR) return nullptr;
  DCHECK_IMPLIES(base, base == aligned_base);
  return base;
}

// static
void* OS::AllocateShared(size_t size, MemoryPermission access) {
  // TODO: Use map/unmap for the moment (port to native later).
  DCHECK_EQ(0, size % AllocatePageSize());
  int prot = GetPosixProtectionFromMemoryPermission(access);
  void* result =
      mmap(nullptr, size, prot, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (result == MAP_FAILED) return nullptr;
  return result;
}

// static
void* OS::AllocateShared(void* hint, size_t size, MemoryPermission access,
                         PlatformSharedMemoryHandle handle, uint64_t offset) {
  // TODO: Use map/unmap for the moment (port to native later).
  DCHECK_EQ(0, size % AllocatePageSize());
  int prot = GetPosixProtectionFromMemoryPermission(access);
  int fd = FileDescriptorFromSharedMemoryHandle(handle);
  void* result = mmap(hint, size, prot, MAP_SHARED, fd, offset);
  if (result == MAP_FAILED) return nullptr;
  return result;
}

// static
void OS::FreeShared(void* address, size_t size) {
  // TODO: Use map/unmap for the moment (port to native later).
  DCHECK_EQ(0, size % AllocatePageSize());
  CHECK_EQ(0, munmap(address, size));
}

// static
void OS::Free(void* address, const size_t size) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % AllocatePageSize());
  DCHECK_EQ(0, size % AllocatePageSize());
  USE(size);
  CHECK_EQ(NO_ERROR, DosFreeMemEx(address));
}

// static
void OS::Release(void* address, size_t size) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % CommitPageSize());
  DCHECK_EQ(0, size % CommitPageSize());
  CHECK(SetPermissions(address, size, MemoryPermission::kNoAccess));
}

// static
bool OS::SetPermissions(void* address, size_t size, MemoryPermission access) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % CommitPageSize());
  DCHECK_EQ(0, size % CommitPageSize());
  const ULONG flags = GetProtectionFromMemoryPermission(access);
  // OS/2 doesn't let committing committed pages or decommitting decommitted
  // ones, and a range can mix both (e.g. Wasm code space freed piecemeal).
  // DosQueryMem() only describes the run of pages with the same state that
  // starts at the given address, so handle the range one run at a time.
  char* addr = static_cast<char*>(address);
  char* const end = addr + size;
  while (addr < end) {
    ULONG run = static_cast<ULONG>(end - addr), state = 0;
    if (DosQueryMem(addr, &run, &state) != NO_ERROR || run == 0 ||
        (state & PAG_FREE))
      return false;
    if (run > static_cast<ULONG>(end - addr)) run = end - addr;
    APIRET arc = NO_ERROR;
    if (flags == 0) {  // kNoAccess
      if (state & PAG_COMMIT) arc = DosSetMem(addr, run, PAG_DECOMMIT);
    } else {
      arc = DosSetMem(addr, run,
                      flags | ((state & PAG_COMMIT) ? 0 : PAG_COMMIT));
    }
    if (arc != NO_ERROR) return false;
    addr += run;
  }
  return true;
}

// static
void OS::SetDataReadOnly(void* address, size_t size) {
  CHECK(SetPermissions(address, size, MemoryPermission::kRead));
}

// static
bool OS::RecommitPages(void* address, size_t size, MemoryPermission access) {
  return SetPermissions(address, size, access);
}

bool OS::DiscardSystemPages(void* address, size_t size) {
  // OS/2 does not seem to support this function.
  return true;
}

// static
bool OS::DecommitPages(void* address, size_t size) {
  return SetPermissions(address, size, MemoryPermission::kNoAccess);
}

// static
bool OS::SealPages(void* address, size_t size) { return false; }

// static
bool OS::CanReserveAddressSpace() {
  // TODO: Implement on OS/2.
  return false;
}

// static
std::optional<AddressSpaceReservation> OS::CreateAddressSpaceReservation(
    void* hint, size_t size, size_t alignment,
    MemoryPermission max_permission) {
  CHECK(CanReserveAddressSpace());
  UNREACHABLE();  // TODO: Port to OS/2.
  return {};
}

// static
void OS::FreeAddressSpaceReservation(AddressSpaceReservation reservation) {
  UNREACHABLE();  // TODO: Port to OS/2.
}

// static
PlatformSharedMemoryHandle OS::CreateSharedMemoryHandleForTesting(size_t size) {
  return kInvalidSharedMemoryHandle;
}

// static
void OS::DestroySharedMemoryHandle(PlatformSharedMemoryHandle handle) {
  DCHECK_NE(kInvalidSharedMemoryHandle, handle);
  int fd = FileDescriptorFromSharedMemoryHandle(handle);
  CHECK_EQ(0, close(fd));
}

// static
bool OS::HasLazyCommits() {
  // TODO: OS/2 doen't seem to have lazy commits.
  return false;
}

std::vector<OS::SharedLibraryAddress> OS::GetSharedLibraryAddresses() {
  // TODO: Port to OS/2 (only used for profiler logging).
  return {};
}

void OS::SignalCodeMovingGC() {
  // Nothing to do on OS/2.
}

void OS::AdjustSchedulingParams() {}

// static
std::optional<OS::MemoryRange> OS::GetFirstFreeMemoryRangeWithin(
    OS::Address boundary_start, OS::Address boundary_end, size_t minimum_size,
    size_t alignment) {
  // TODO: Port to OS/2.
  return std::nullopt;
}

// static
Stack::StackSlot Stack::ObtainCurrentThreadStackStart() {
  // V8 wants the highest address of the current thread's stack (the stack
  // grows down). On OS/2 that is tib_pstacklimit; tib_pstack is the lowest
  // address of the stack.
  PTIB ptib;
  if (DosGetInfoBlocks(&ptib, NULL))
    return nullptr;
  return ptib->tib_pstacklimit;
}

}  // namespace base
}  // namespace v8

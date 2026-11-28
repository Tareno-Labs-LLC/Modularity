// Replacement for Common-cpp's Allocate.o (Linux/GCC-style toolchains only).
//
// Included exactly once, by PhotonBackend.cpp, and by the CMake Photon ABI probe.
// Not a header: it defines out-of-line functions.
//
// Why: the prebuilt Linux Common-cpp library of the vendored Photon SDK was built
// by GCC 4.9, which treats a pointer as non-null after it has been passed to
// memcpy and deletes later null checks. REALLOCATE_ARRAY copies the old buffer
// (memcpy with count 0 when the buffer is still null) and then runs
// DEALLOCATE_ARRAY, whose "if(p)" was optimised away, so it calls
// EG_FREE(nullptr - sizeof(EG_SIZE_T)). Every JString built from an empty string
// (JString(const char*), JString(const wchar_t*), ...) takes that path and
// segfaults inside Interface::free.
//
// Allocate.o only contains these seven forwarders into Internal::Interface.
// Defining all of them here keeps the linker from pulling Allocate.o out of the
// archive, so the whole SDK routes through this EG_FREE, which ignores the bogus
// pointer and forwards everything else unchanged. The Photon allocator itself is
// untouched. With a correctly built SDK this is a harmless pass-through.

#if !defined(_MSC_VER) && !defined(_WIN32)

#include "Common-cpp/inc/MemoryManagement/Allocate.h"
#include "Common-cpp/inc/MemoryManagement/Internal/Interface.h"

#include <cstdint>

namespace ExitGames {
namespace Common {
namespace MemoryManagement {

void setMaxAllocSize(size_t maxAllocSize) {
    Internal::Interface::setMaxAllocSize(maxAllocSize);
}

void setMaxSizeForAllocatorUsage(size_t maxSizeForAllocatorUsage) {
    Internal::Interface::setMaxSizeForAllocatorUsage(maxSizeForAllocatorUsage);
}

void setAllocator(AllocatorInterface& allocator) {
    Internal::Interface::setAllocator(allocator);
}

void setAllocatorToDefault(void) {
    Internal::Interface::setAllocatorToDefault();
}

void* EG_MALLOC(size_t size) {
    return Internal::Interface::malloc(size);
}

void EG_FREE(void* p) {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(p);
    const std::uintptr_t nullArrayHeader =
        static_cast<std::uintptr_t>(0) - static_cast<std::uintptr_t>(sizeof(EG_SIZE_T));
    if (address == 0 || address == nullArrayHeader) return;
    Internal::Interface::free(p);
}

void* EG_REALLOC(void* p, size_t size) {
    return Internal::Interface::realloc(p, size);
}

void* EG_CALLOC(size_t num, size_t size) {
    return Internal::Interface::calloc(num, size);
}

}  // namespace MemoryManagement
}  // namespace Common
}  // namespace ExitGames

#endif  // !_MSC_VER && !_WIN32

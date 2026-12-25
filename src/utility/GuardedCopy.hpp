#pragma once

#include <windows.h>
#include <cstdint>
#include <cstring>

namespace utility {
// Copies memory that may be gone: false instead of a crash. For what is asked every frame, where ReadProcessMemory's system call for
// each field adds up. Not for scanning unknown memory (a guard page would be used up).
inline bool guarded_copy(void* output, uintptr_t address, size_t size) {
    if (address < 0x10000 || address > UINTPTR_MAX - size) { return false; }
    __try {
        std::memcpy(output, reinterpret_cast<const void*>(address), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}

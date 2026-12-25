#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

// The memory of one script state. The scripts ask for some hundred small blocks a frame, for a call, a vector or a handed over object,
// and the clean-up gives them all back: small ones come from lists of their own here, one for each size, instead of the system's heap.
// Used by one thread at a time, as the state itself. Lua always says how big a block it gives back is.
class ScriptMemory {
public:
    static constexpr size_t STEP = 16, LARGEST = 256, CHUNK = 64 * 1024;

    ScriptMemory() = default;
    ScriptMemory(const ScriptMemory&) = delete;
    ScriptMemory& operator=(const ScriptMemory&) = delete;
    ~ScriptMemory() { for (auto* chunk : m_chunks) { std::free(chunk); } }

    // lua_Alloc
    static void* allocate(void* self, void* block, size_t old_size, size_t new_size) {
        auto& memory = *static_cast<ScriptMemory*>(self);
        if (block == nullptr) { return new_size == 0 ? nullptr : memory.take(new_size); }
        if (new_size == 0) { memory.give(block, old_size); return nullptr; }
        const bool from_list = old_size <= LARGEST, to_list = new_size <= LARGEST;
        if (from_list && to_list && list_of(old_size) == list_of(new_size)) { return block; }
        if (!from_list && !to_list) { return std::realloc(block, new_size); }
        auto* moved = memory.take(new_size);
        if (moved == nullptr) { return new_size <= old_size ? block : nullptr; } // Lua counts on it that making smaller works.
        std::memcpy(moved, block, old_size < new_size ? old_size : new_size);
        memory.give(block, old_size);
        return moved;
    }
    size_t chunks() const { return m_chunks.size(); }

private:
    struct Free { Free* next; };
    static size_t list_of(size_t size) { return (size - 1) / STEP; }

    void* take(size_t size) {
        if (size > LARGEST) { return std::malloc(size); }
        const auto list = list_of(size);
        if (auto* first = m_free[list]; first != nullptr) { m_free[list] = first->next; return first; }
        const auto bytes = (list + 1) * STEP;
        if (m_left < bytes) {
            auto* chunk = static_cast<uint8_t*>(std::malloc(CHUNK));
            if (chunk == nullptr) { return nullptr; }
            m_chunks.push_back(chunk);
            while (m_left >= STEP) { // What is left of the last one goes to the lists.
                const auto rest = m_left < LARGEST ? m_left : LARGEST;
                give(m_next, rest);
                m_next += rest; m_left -= rest;
            }
            m_next = chunk; m_left = CHUNK;
        }
        auto* block = m_next;
        m_next += bytes; m_left -= bytes;
        return block;
    }
    void give(void* block, size_t size) {
        if (size > LARGEST) { std::free(block); return; }
        auto* freed = static_cast<Free*>(block);
        freed->next = m_free[list_of(size)];
        m_free[list_of(size)] = freed;
    }

    std::array<Free*, LARGEST / STEP> m_free{};
    std::vector<void*> m_chunks{};
    uint8_t* m_next{};
    size_t m_left{};
};

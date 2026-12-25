#pragma once
// Copies out of upload memory. The processor does not cache that memory, so ordinary reads fetch it a few bytes at a time;
// the streaming load fetches 64 at once. The engine's camera buffers live there.
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <smmintrin.h>

namespace uevr::quad_views {
inline void copy_from_upload(void* to, const void* from, size_t size) {
    auto* out = static_cast<uint8_t*>(to);
    const auto* in = static_cast<const uint8_t*>(from);
    if (reinterpret_cast<uintptr_t>(in) % 16 != 0) { std::memcpy(out, in, size); return; }
    _mm_mfence(); // Streaming loads may otherwise pass earlier writes to this memory.
    size_t at{};
    for (; at + 64 <= size; at += 64) {
        auto* const line = reinterpret_cast<__m128i*>(const_cast<uint8_t*>(in + at));
        const auto a = _mm_stream_load_si128(line), b = _mm_stream_load_si128(line + 1), c = _mm_stream_load_si128(line + 2), d = _mm_stream_load_si128(line + 3);
        auto* const target = reinterpret_cast<__m128i*>(out + at);
        _mm_storeu_si128(target, a); _mm_storeu_si128(target + 1, b); _mm_storeu_si128(target + 2, c); _mm_storeu_si128(target + 3, d);
    }
    std::memcpy(out + at, in + at, size - at);
}
} // namespace uevr::quad_views

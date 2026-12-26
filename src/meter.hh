#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

// Peak level of interleaved little-endian integer PCM, samples left-aligned in
// their subslot (the layout the USB capture path delivers). Returns the largest
// |sample| as a fraction of full scale, 0..1. No allocation, no locking.
namespace rec {

inline float peakOf(const uint8_t* pcm, int bytes, int subslot) {
    if (subslot < 2 || subslot > 4 || bytes < subslot) return 0.f;
    const int n = bytes / subslot;
    const int top = (4 - subslot) * 8;
    uint32_t peak = 0;
    for (int i = 0; i < n; ++i) {
        const uint8_t* p = pcm + (size_t)i * subslot;
        uint32_t v = 0;
        for (int b = 0; b < subslot; ++b) v |= (uint32_t)p[b] << (8 * b);
        int32_t s = (int32_t)(v << top);   // left-aligned to 32 bits, sign kept
        uint32_t a = s < 0 ? (uint32_t)(-(int64_t)s) : (uint32_t)s;
        if (a > peak) peak = a;
    }
    return peak >= 0x80000000u ? 1.f : (float)((double)peak / 2147483648.0);
}

// Peak since the last read. The audio thread records, the UI thread reads.
class PeakMeter {
public:
    void record(float f) {
        int32_t q = (int32_t)(f * 1000000.f);
        int32_t cur = peak_.load(std::memory_order_relaxed);
        while (q > cur && !peak_.compare_exchange_weak(cur, q, std::memory_order_relaxed)) {}
    }
    float take() { return (float)peak_.exchange(0, std::memory_order_relaxed) / 1000000.f; }

private:
    std::atomic<int32_t> peak_{0};
};

// dBFS for display; floor at -90.
inline float toDb(float linear) {
    return linear <= 0.0000316f ? -90.f : 20.f * std::log10(linear);
}

}  // namespace rec

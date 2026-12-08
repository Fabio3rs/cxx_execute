#include "sha256.hpp"
#include <algorithm>
#include <cstring>
#include <utility>

#if defined(__x86_64__) || defined(__i386__)
#define CXX_SHA256_X86 1
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace cxx::sha256 {
namespace {
constexpr std::array<std::uint32_t, 64> K = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr std::array<std::uint32_t, 8> initial = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

constexpr std::uint32_t rotr(std::uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

void blocks_portable(std::uint32_t *state, const std::uint8_t *data,
                     std::size_t count) {
    for (; count != 0; --count, data += 64) {
        std::array<std::uint32_t, 64> w{};
        for (unsigned i = 0; i < 16; ++i) {
            w[i] = (std::uint32_t{data[4 * i]} << 24) |
                   (std::uint32_t{data[(4 * i) + 1]} << 16) |
                   (std::uint32_t{data[(4 * i) + 2]} << 8) |
                   std::uint32_t{data[(4 * i) + 3]};
        }
        for (unsigned i = 16; i < 64; ++i) {
            auto s0 =
                rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            auto s1 =
                rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        auto a = state[0], b = state[1], c = state[2], d = state[3];
        auto e = state[4], f = state[5], g = state[6], h = state[7];
        for (unsigned i = 0; i < 64; ++i) {
            auto t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) +
                      ((e & f) ^ (~e & g)) + K[i] + w[i];
            auto t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) +
                      ((a & b) ^ (a & c) ^ (b & c));
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
}

#ifdef CXX_SHA256_X86
// Four rounds per step; the message schedule for later groups is computed
// with SHA256MSG1/SHA256MSG2 while earlier groups are processed. The register
// layout follows Intel's published SHA extensions reference.
// Message schedule registers. A plain array: std::array<__m128i, N> drops
// the vector type's alignment attribute (GCC -Wignored-attributes).
struct Schedule {
    __m128i w[4]; // NOLINT(cppcoreguidelines-avoid-c-arrays)
};

template <unsigned G>
__attribute__((target("sha,sse4.1"), always_inline)) inline void
four_rounds(__m128i &state0, __m128i &state1, Schedule &schedule,
            const std::uint8_t *data) {
    auto &m = schedule.w;
    const __m128i mask =
        _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);
    if constexpr (G < 4) {
        m[G] = _mm_shuffle_epi8(
            _mm_loadu_si128(reinterpret_cast<const __m128i *>(data + (16 * G))),
            mask);
    }
    __m128i msg = _mm_add_epi32(
        m[G % 4],
        _mm_loadu_si128(reinterpret_cast<const __m128i *>(&K[4 * G])));
    state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
    if constexpr (G >= 3 && G <= 14) {
        __m128i tmp = _mm_alignr_epi8(m[G % 4], m[(G + 3) % 4], 4);
        m[(G + 1) % 4] =
            _mm_sha256msg2_epu32(_mm_add_epi32(m[(G + 1) % 4], tmp), m[G % 4]);
    }
    msg = _mm_shuffle_epi32(msg, 0x0E);
    state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
    if constexpr (G >= 1 && G <= 12) {
        m[(G + 3) % 4] = _mm_sha256msg1_epu32(m[(G + 3) % 4], m[G % 4]);
    }
}

template <unsigned... G>
__attribute__((target("sha,sse4.1"), always_inline)) inline void
all_rounds(__m128i &state0, __m128i &state1, const std::uint8_t *data,
           std::integer_sequence<unsigned, G...> /*unused*/) {
    Schedule m{};
    (four_rounds<G>(state0, state1, m, data), ...);
}

__attribute__((target("sha,sse4.1"))) void
blocks_shani(std::uint32_t *state, const std::uint8_t *data,
             std::size_t count) {
    // state[] is A..H; the instructions use the ABEF/CDGH arrangement.
    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i *>(state));
    __m128i state1 =
        _mm_loadu_si128(reinterpret_cast<const __m128i *>(state + 4));
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

    for (; count != 0; --count, data += 64) {
        const __m128i abef = state0;
        const __m128i cdgh = state1;
        all_rounds(state0, state1, data,
                   std::make_integer_sequence<unsigned, 16>{});
        state0 = _mm_add_epi32(state0, abef);
        state1 = _mm_add_epi32(state1, cdgh);
    }

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    state0 = _mm_blend_epi16(tmp, state1, 0xF0);
    state1 = _mm_alignr_epi8(state1, tmp, 8);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(state), state0);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(state + 4), state1);
}

bool cpu_has_shani() {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (__get_cpuid(1, &a, &b, &c, &d) == 0) {
        return false;
    }
    const bool ssse3 = (c & bit_SSSE3) != 0;
    const bool sse41 = (c & bit_SSE4_1) != 0;
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d) == 0) {
        return false;
    }
    return ssse3 && sse41 && (b & bit_SHA) != 0;
}
#endif
} // namespace

Backend Hasher::preferred() {
    static const Backend backend =
        supported(Backend::ShaNi) ? Backend::ShaNi : Backend::Portable;
    return backend;
}

bool Hasher::supported(Backend backend) {
#ifdef CXX_SHA256_X86
    static const bool shani = cpu_has_shani();
    return backend == Backend::Portable || shani;
#else
    return backend == Backend::Portable;
#endif
}

Hasher::Hasher(Backend backend) : state_(initial), blocks_(blocks_portable) {
#ifdef CXX_SHA256_X86
    if (backend == Backend::ShaNi && supported(backend)) {
        blocks_ = blocks_shani;
    }
#else
    (void)backend;
#endif
}

void Hasher::update(const void *data, std::size_t size) {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    length_ += size;
    if (buffered_ != 0) {
        const std::size_t take = std::min(size, buffer_.size() - buffered_);
        std::memcpy(buffer_.data() + buffered_, bytes, take);
        buffered_ += take;
        bytes += take;
        size -= take;
        if (buffered_ < buffer_.size()) {
            return;
        }
        blocks_(state_.data(), buffer_.data(), 1);
        buffered_ = 0;
    }
    if (size >= 64) {
        blocks_(state_.data(), bytes, size / 64);
        bytes += size & ~std::size_t{63};
        size &= 63;
    }
    if (size != 0) {
        std::memcpy(buffer_.data(), bytes, size);
        buffered_ = size;
    }
}

Digest Hasher::finish() {
    const std::uint64_t bits = length_ * 8;
    std::array<std::uint8_t, 72> tail{};
    tail[0] = 0x80;
    const std::size_t padding =
        (buffered_ < 56 ? 56 - buffered_ : 120 - buffered_);
    for (unsigned i = 0; i < 8; ++i) {
        tail[padding + i] = static_cast<std::uint8_t>(bits >> (56 - (8 * i)));
    }
    update(tail.data(), padding + 8);

    Digest out{};
    for (unsigned i = 0; i < 8; ++i) {
        for (unsigned j = 0; j < 4; ++j) {
            out[(4 * i) + j] =
                static_cast<std::uint8_t>(state_[i] >> (24 - (8 * j)));
        }
    }
    *this =
        Hasher(blocks_ == blocks_portable ? Backend::Portable : Backend::ShaNi);
    return out;
}

std::string hex(const Digest &digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(digest.size() * 2, '\0');
    for (std::size_t i = 0; i < digest.size(); ++i) {
        out[2 * i] = digits[digest[i] >> 4];
        out[(2 * i) + 1] = digits[digest[i] & 15];
    }
    return out;
}
} // namespace cxx::sha256

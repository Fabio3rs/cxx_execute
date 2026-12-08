#pragma once
// SHA-256 (FIPS 180-4) with a runtime-selected x86 SHA-NI implementation and a
// portable fallback. Both produce identical digests; the selection only
// changes throughput.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace cxx::sha256 {
using Digest = std::array<std::uint8_t, 32>;

enum class Backend { Portable, ShaNi };

class Hasher {
  public:
    explicit Hasher(Backend backend = preferred());

    void update(const void *data, std::size_t size);
    void update(std::string_view data) { update(data.data(), data.size()); }
    Digest finish();

    static Backend preferred();
    static bool supported(Backend backend);

  private:
    using Blocks = void (*)(std::uint32_t *, const std::uint8_t *, std::size_t);

    std::array<std::uint32_t, 8> state_;
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffered_ = 0;
    std::uint64_t length_ = 0;
    Blocks blocks_;
};

std::string hex(const Digest &digest);
} // namespace cxx::sha256

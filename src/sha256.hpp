#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace oldbox {
// Small, dependency-free SHA-256 used by the library database to fingerprint
// dumps.  It is deliberately a plain implementation: fingerprints only have to
// be stable, not fast enough for bulk hashing (only sampled windows are hashed).
class Sha256 {
public:
    Sha256();
    void update(const void* data, std::size_t size);
    void update(std::string_view text) { update(text.data(), text.size()); }
    [[nodiscard]] std::array<std::uint8_t, 32> finish();
    static std::string hex(const std::array<std::uint8_t, 32>& digest);
    static std::string of(const void* data, std::size_t size);
    static std::string of(std::string_view text) { return of(text.data(), text.size()); }

private:
    void transform(const std::uint8_t* block);
    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffered_ = 0;
    std::uint64_t total_ = 0;
};
} // namespace oldbox

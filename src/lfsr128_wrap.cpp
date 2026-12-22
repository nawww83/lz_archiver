#include "lfsr128_wrap.h"

#include "lfsr128sum/lfsr_hash.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <vector>

namespace lza {
namespace {

// Храним пару 64-битных слов подряд в little-endian, как и остальные
// многобайтовые поля формата архива.
ArchiveHash hash_to_bytes(const lfsr_hash::u128& value)
{
    ArchiveHash out{};
    const std::uint64_t words[2] = {value.first, value.second};
    for (std::size_t w = 0; w < 2; ++w) {
        for (std::size_t b = 0; b < 8; ++b) {
            out[w * 8 + b] =
                static_cast<std::uint8_t>(words[w] >> (8u * static_cast<unsigned>(b)));
        }
    }
    return out;
}

} // namespace

ArchiveHash lfsr128_hash(std::span<const std::uint8_t> data)
{
    return hash_to_bytes(lfsr_hash::hash128(std::as_bytes(data)));
}

bool lfsr128_hash_file_prefix(const std::filesystem::path& path,
                              std::uint64_t length,
                              ArchiveHash& hash,
                              std::string& error)
{
    try {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            error = "cannot open file for LFSR hashing";
            return false;
        }

        constexpr std::size_t kChunk = 1u << 20;
        std::vector<std::uint8_t> buffer(kChunk);
        lfsr_hash::hasher hasher;
        std::uint64_t remaining = length;
        while (remaining > 0) {
            const std::size_t want = static_cast<std::size_t>(
                std::min<std::uint64_t>(remaining, buffer.size()));
            in.read(reinterpret_cast<char*>(buffer.data()),
                    static_cast<std::streamsize>(want));
            if (!in || in.gcount() != static_cast<std::streamsize>(want)) {
                error = "file is shorter than expected while hashing";
                return false;
            }
            hasher.update(std::as_bytes(
                std::span<const std::uint8_t>(buffer.data(), want)));
            remaining -= want;
        }
        hash = hash_to_bytes(hasher.finish());
        error.clear();
        return true;
    } catch (const std::exception& e) {
        error = std::string("LFSR hashing failed: ") + e.what();
        return false;
    } catch (...) {
        error = "LFSR hashing failed";
        return false;
    }
}

} // namespace lza

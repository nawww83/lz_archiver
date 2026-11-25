#include "entropy.h"

#include "tuned_model.hpp"

#include "counter.hpp"
#include "quantizer.hpp"
#include "rans.hpp"
#include "huffman/huffman.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace lza {
namespace {

using Histogram = std::array<std::uint32_t, 256>;

Histogram histogram4(std::span<const std::uint8_t> data) noexcept
{
    Histogram f0{};
    Histogram f1{};
    Histogram f2{};
    Histogram f3{};
    std::size_t i = 0;
    const std::size_t n = data.size();
    for (; i + 4 <= n; i += 4) {
        ++f0[data[i + 0]];
        ++f1[data[i + 1]];
        ++f2[data[i + 2]];
        ++f3[data[i + 3]];
    }
    for (; i < n; ++i) {
        ++f0[data[i]];
    }
    for (std::size_t k = 0; k < 256; ++k) {
        f0[k] += f1[k] + f2[k] + f3[k];
    }
    return f0;
}

std::uint32_t symbol_count(const Histogram& h) noexcept
{
    std::uint32_t n = 0;
    for (const std::uint32_t v : h) {
        n += v != 0 ? 1u : 0u;
    }
    return n;
}

double shannon_bits(const Histogram& h, std::uint64_t total) noexcept
{
    double bits = 0.0;
    for (const std::uint32_t f : h) {
        if (f != 0) {
            bits += static_cast<double>(f) * std::log2(static_cast<double>(total) /
                                                       static_cast<double>(f));
        }
    }
    return bits;
}

std::uint64_t huffman_size(const Histogram& h) noexcept
{
    huffman::histogram hf{};
    for (std::size_t k = 0; k < 256; ++k) {
        hf[k] = h[k];
    }
    const huffman::code_table table = huffman::build_code_table(hf);
    const std::uint64_t bits = huffman::encoded_bits(table, hf);
    return (bits + 7) / 8 + 16 + 2 * static_cast<std::uint64_t>(table.symbols);
}

int rans_payload_bits(std::uint8_t mode) noexcept
{
    switch (static_cast<qnt::Mode>(mode)) {
    case qnt::Mode::Precise: return 16;
    case qnt::Mode::Pow2: return 5;
    case qnt::Mode::Pow23: return 9;
    case qnt::Mode::Pow235: return 12;
    }
    return 16;
}

std::uint64_t rans_size(const Histogram& h, std::uint32_t symbols, std::uint8_t mode) noexcept
{
    std::uint32_t L = cnt::Counter<65536>::choose_L(h);
    if (L < 256) {
        L = 256;
    }
    std::array<std::uint32_t, 256> quantized{};
    qnt::quantize(h, L, static_cast<qnt::Mode>(mode), quantized);

    double bits = 0.0;
    for (std::size_t k = 0; k < 256; ++k) {
        if (quantized[k] != 0) {
            bits += static_cast<double>(quantized[k]) *
                    std::log2(static_cast<double>(L) / static_cast<double>(quantized[k]));
        }
    }
    const std::uint64_t payload = static_cast<std::uint64_t>(std::ceil(bits / 8.0)) + 8;
    const std::uint64_t table_bytes =
        (static_cast<std::uint64_t>(symbols) * (8 + rans_payload_bits(mode)) + 7) / 8;
    return payload + 22 + table_bytes;
}

std::vector<std::uint8_t> huffman_encode(std::span<const std::uint8_t> data)
{
    return huffman::compress(data);
}

std::vector<std::uint8_t> rans_encode(std::span<const std::uint8_t> data, std::uint8_t mode)
{
    rans::Rans coder;
    std::vector<std::uint8_t> out(coder.required_bytes(static_cast<std::uint32_t>(data.size())));
    std::uint32_t out_size = 0;
    coder.encode(data.data(),
                 static_cast<std::uint32_t>(data.size()),
                 out.data(),
                 out_size,
                 static_cast<qnt::Mode>(mode));
    if (out_size == 0) {
        return {};
    }
    out.resize(out_size);
    return out;
}

void store_copy(EncodedStream& stream, std::span<const std::uint8_t> data)
{
    stream.codec = EntropyCodec::Store;
    stream.rans_mode = 0;
    stream.raw_size = static_cast<std::uint32_t>(data.size());
    stream.data.assign(data.begin(), data.end());
}

EncodedStream choose_smallest(std::span<const std::uint8_t> data,
                              std::vector<std::uint8_t> huffman_blob,
                              std::vector<std::uint8_t> rans_blob,
                              std::uint8_t rans_mode)
{
    EncodedStream stream;
    stream.raw_size = static_cast<std::uint32_t>(data.size());

    const std::uint64_t hsize = huffman_blob.empty() ? UINT64_MAX : huffman_blob.size();
    const std::uint64_t rsize = rans_blob.empty() ? UINT64_MAX : rans_blob.size();
    const std::uint64_t ssize = data.size();

    if (hsize <= rsize && hsize < ssize) {
        stream.codec = EntropyCodec::Huffman;
        stream.data = std::move(huffman_blob);
    } else if (rsize < hsize && rsize < ssize) {
        stream.codec = EntropyCodec::Rans;
        stream.rans_mode = rans_mode;
        stream.data = std::move(rans_blob);
    } else {
        store_copy(stream, data);
    }
    return stream;
}

} // namespace

std::uint8_t rans_mode_for(Level level) noexcept
{
    switch (level) {
    case Level::Store:
    case Level::Fast:
        // Путь кодера только со сдвигами: самый быстрый вариант rANS.
        return static_cast<std::uint8_t>(qnt::Mode::Pow2);
    case Level::Balanced:
        // Сжатие почти как у Precise, короче заголовок и нет затрат
        // на точную нормализацию.
        return static_cast<std::uint8_t>(qnt::Mode::Pow235);
    case Level::Maximum:
        return static_cast<std::uint8_t>(qnt::Mode::Precise);
    }
    return static_cast<std::uint8_t>(qnt::Mode::Precise);
}

const char* rans_mode_name(std::uint8_t mode) noexcept
{
    switch (static_cast<qnt::Mode>(mode)) {
    case qnt::Mode::Precise: return "Precise";
    case qnt::Mode::Pow2: return "Pow2";
    case qnt::Mode::Pow23: return "Pow{2,3}";
    case qnt::Mode::Pow235: return "Pow{2,3,5}";
    }
    return "?";
}

StreamEstimate estimate_stream(std::span<const std::uint8_t> data,
                               Level level,
                               CodecPolicy policy)
{
    StreamEstimate est;
    est.store_bytes = data.size();
    if (data.empty()) {
        est.chosen = EntropyCodec::Store;
        return est;
    }

    const Histogram hist = histogram4(data);
    const std::uint32_t symbols = symbol_count(hist);
    const std::uint8_t rans_mode = rans_mode_for(level);

    est.symbols = symbols;
    est.rans_mode = rans_mode;
    est.entropy_bits = shannon_bits(hist, data.size());
    est.huffman_bytes = huffman_size(hist);
    est.rans_bytes = rans_size(hist, symbols, rans_mode);

    if (policy == CodecPolicy::Store) {
        est.chosen = EntropyCodec::Store;
        return est;
    }
    if (policy == CodecPolicy::Huffman) {
        est.chosen = est.huffman_bytes < data.size() ? EntropyCodec::Huffman
                                                     : EntropyCodec::Store;
        return est;
    }
    if (policy == CodecPolicy::Rans) {
        est.chosen = est.rans_bytes < data.size() ? EntropyCodec::Rans
                                                  : EntropyCodec::Store;
        return est;
    }

    double hscore = static_cast<double>(est.huffman_bytes);
    double rscore = static_cast<double>(est.rans_bytes);
    if (level == Level::Fast) {
        rscore *= tuned::kFastRansPenalty;
    } else if (level == Level::Balanced) {
        rscore *= tuned::kBalancedRansPenalty;
    } else {
        hscore *= tuned::kMaxHuffmanPenalty;
    }
    if (data.size() < tuned::kRansMinBytes) {
        rscore *= 1.04;
    }

    if (rscore < hscore && rscore < static_cast<double>(data.size())) {
        est.chosen = EntropyCodec::Rans;
    } else if (hscore < static_cast<double>(data.size())) {
        est.chosen = EntropyCodec::Huffman;
    } else {
        est.chosen = EntropyCodec::Store;
    }
    return est;
}

EncodedStream encode_stream(std::span<const std::uint8_t> data,
                            Level level,
                            CodecPolicy policy)
{
    EncodedStream stream;
    stream.raw_size = static_cast<std::uint32_t>(data.size());
    if (data.empty()) {
        return stream;
    }
    if (policy == CodecPolicy::Store) {
        store_copy(stream, data);
        return stream;
    }

    const std::uint8_t mode = rans_mode_for(level);

    // На малых потоках доминируют заголовки, поэтому замер обоих кодеков
    // дешевле и точнее, чем доверять модели.
    if (policy == CodecPolicy::Auto && data.size() <= tuned::kExactTrialLimit) {
        return choose_smallest(data,
                               huffman_encode(data),
                               rans_encode(data, mode),
                               mode);
    }

    const StreamEstimate est = estimate_stream(data, level, policy);
    switch (est.chosen) {
    case EntropyCodec::Huffman: {
        try {
            std::vector<std::uint8_t> blob = huffman_encode(data);
            if (!blob.empty() && blob.size() < data.size()) {
                stream.codec = EntropyCodec::Huffman;
                stream.data = std::move(blob);
                return stream;
            }
        } catch (const std::exception&) {
            // Откат к Store: канонический кодер Huffman не должен бросать
            // исключения на корректных байтах, но раздувать архив незачем.
        }
        break;
    }
    case EntropyCodec::Rans: {
        std::vector<std::uint8_t> blob = rans_encode(data, est.rans_mode);
        if (!blob.empty() && blob.size() < data.size()) {
            stream.codec = EntropyCodec::Rans;
            stream.rans_mode = est.rans_mode;
            stream.data = std::move(blob);
            return stream;
        }
        break;
    }
    case EntropyCodec::Store:
    case EntropyCodec::None:
        break;
    }

    store_copy(stream, data);
    return stream;
}

bool decode_stream(const EncodedStream& stream,
                   std::vector<std::uint8_t>& out,
                   std::string& error)
{
    switch (stream.codec) {
    case EntropyCodec::None:
        if (stream.raw_size != 0) {
            error = "stream marked None but has a non-zero size";
            return false;
        }
        out.clear();
        return true;

    case EntropyCodec::Store:
        if (stream.data.size() != stream.raw_size) {
            error = "stored stream size mismatch";
            return false;
        }
        out.assign(stream.data.begin(), stream.data.end());
        return true;

    case EntropyCodec::Huffman:
        try {
            // raw_size — ожидаемый размер потока: он ограничивает размер из
            // заголовка HF1, чтобы повреждённое поле не вызвало аллокацию на
            // гигабайты до проверки.
            out = huffman::decompress(stream.data, stream.raw_size);
        } catch (const std::exception& e) {
            error = std::string("huffman: ") + e.what();
            return false;
        }
        if (out.size() != stream.raw_size) {
            error = "huffman: decoded size mismatch";
            return false;
        }
        return true;

    case EntropyCodec::Rans:
        if (stream.data.size() < 2 || stream.raw_size > 0x7FFFFFFFu) {
            error = "rans: invalid stream size";
            return false;
        }
        out.resize(stream.raw_size);
        try {
            rans::Rans coder;
            if (!coder.decode(stream.data.data(),
                              static_cast<std::uint32_t>(stream.data.size()),
                              out.data(),
                              stream.raw_size)) {
                error = "rans: corrupted stream";
                return false;
            }
        } catch (const std::exception& e) {
            error = std::string("rans: ") + e.what();
            return false;
        }
        return true;
    }
    error = "unknown entropy codec";
    return false;
}

} // namespace lza

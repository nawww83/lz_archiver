#include "lz.h"

#include "simd.h"
#include "util.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace lza::lz {
namespace {

// 32-битный хеш четырёх байт.  Xor-сдвиг после умножения размазывает
// низкоэнтропийные байтовые шаблоны, преобладающие в тексте и бинарниках.
inline std::uint32_t hash4(const std::uint8_t* p, unsigned shift) noexcept
{
    std::uint32_t v = load_u32(p);
    v *= 2654435761u;
    v ^= v >> 15;
    return v >> shift;
}

inline int bit_width(std::uint32_t v) noexcept
{
    return v == 0 ? 0 : 32 - std::countl_zero(v);
}

constexpr std::uint32_t kByteMasks[5] = {
    0u, 0xFFu, 0xFFFFu, 0xFFFFFFu, 0xFFFFFFFFu,
};

struct Match {
    std::uint32_t len = 0;
    std::uint32_t dist = 0;
    int rep = -1;
};

inline std::int64_t match_price(const Match& m) noexcept
{
    const int dist_bits = m.rep >= 0 ? 2 : bit_width(m.dist);
    const int token_cost = 7 + dist_bits + (m.rep >= 0 ? 2 : 0);
    return static_cast<std::int64_t>(m.len) * 8 - token_cost;
}

class Parser {
public:
    Parser(const std::uint8_t* src,
           std::size_t size,
           const Params& params,
           BlockStreams& out,
           unsigned hash_bits,
           Scratchpad& scratch)
        : src_(src)
        , n_(size)
        , p_(params)
        , out_(out)
        , scratch_(scratch)
        , shift_(32u - hash_bits)
        , min_dist_(params.level == Level::Fast ? (1u << 20) : (1u << 21))
        , max_match_(std::min<std::uint32_t>(params.max_match, 0x7FFFFFFFu))
    {
        // Таблицы берутся из контекста: resize сохраняет ёмкость, поэтому
        // повторный блок не выделяет память и не разогревает страницы заново.
        const std::size_t head_size = std::size_t{1} << hash_bits;
        scratch_.head.resize(head_size);
        std::memset(scratch_.head.data(), 0xFF, head_size * sizeof(std::uint32_t));
        scratch_.prev.resize(n_ == 0 ? 1 : n_);
        reps_[0] = 1;
        reps_[1] = 1;
        reps_[2] = 1;
        reps_[3] = 1;
    }

    void run()
    {
        std::size_t i = 0;
        while (i < n_) {
            Match best = find(i);
            std::size_t emit_at = i;

            if (p_.lazy != 0 && best.len >= 3 && best.len < p_.nice_len) {
                std::int64_t best_price = match_price(best);
                for (std::uint32_t k = 1; k <= p_.lazy; ++k) {
                    const std::size_t pos = i + k;
                    if (pos + 3 > n_) {
                        break;
                    }
                    Match candidate = find(pos);
                    if (candidate.len < 3) {
                        continue;
                    }
                    const std::int64_t gain =
                        match_price(candidate) - best_price -
                        static_cast<std::int64_t>(pos - emit_at) * 8;
                    if (gain > 0) {
                        best = candidate;
                        emit_at = pos;
                        best_price = match_price(candidate);
                    }
                }
            }

            if (best.len >= 3) {
                for (std::size_t pos = i; pos < emit_at; ++pos) {
                    emit_literal(pos);
                }
                emit_match(emit_at, best);
                const std::size_t end = emit_at + best.len;
                // Внутри длинного совпадения промежуточные позиции редко
                // пригодятся как начало следующего: пропускаем их хеширование,
                // оставляя только несколько последних позиций.  Порог 64 и
                // хвост 16 подобраны на заголовках Qt и Qt6Core: это убирает
                // заметную долю вставок в хеш-таблицу, а размер потоков на
                // тексте даже немного уменьшается.
                constexpr std::size_t kSkipInsertAbove = 64;
                constexpr std::size_t kKeepInsertTail = 16;
                if (best.len > kSkipInsertAbove) {
                    const std::size_t tail =
                        end > kKeepInsertTail ? end - kKeepInsertTail : 0;
                    if (next_insert_ < tail) {
                        next_insert_ = tail;
                    }
                }
                i = end;
            } else {
                emit_literal(i);
                ++i;
            }
        }
        flush_literals();
        flush_dist_bits();
    }

private:
    // Упаковка младших bits-1 бит новых расстояний в общий битовый поток.
    // Старший бит восстанавливается декодером из dslot, поэтому в dbytes
    // остаются только информативные биты, а не выровненные по байту значения
    // с фиксированным старшим битом и нулевой добивкой.
    void append_dist_bits(std::uint32_t value, int nbits)
    {
        if (nbits == 0) {
            return;
        }
        dist_bits_ |= static_cast<std::uint64_t>(value) << dist_bit_count_;
        dist_bit_count_ += static_cast<unsigned>(nbits);
        while (dist_bit_count_ >= 8) {
            out_.dbytes.push_back(static_cast<std::uint8_t>(dist_bits_));
            dist_bits_ >>= 8;
            dist_bit_count_ -= 8;
        }
    }

    void flush_dist_bits()
    {
        if (dist_bit_count_ != 0) {
            out_.dbytes.push_back(static_cast<std::uint8_t>(dist_bits_));
            dist_bits_ = 0;
            dist_bit_count_ = 0;
        }
    }
    // Вставляет в хеш-таблицу все позиции строго до `pos`.  Саму позицию `pos`
    // вставляет find() — так её хеш считается один раз, а поиск начинается
    // сразу с предыдущего кандидата, без лишнего шага по собственному узлу.
    void insert_before(std::size_t pos)
    {
        if (pos > n_) {
            pos = n_;
        }
        while (next_insert_ < pos) {
            if (next_insert_ + 4 <= n_) {
                const std::uint32_t h = hash4(src_ + next_insert_, shift_);
                scratch_.prev[next_insert_] = scratch_.head[h];
                scratch_.head[h] = static_cast<std::uint32_t>(next_insert_);
            }
            ++next_insert_;
        }
    }

    [[nodiscard]] int min_match_for(std::uint32_t dist) const noexcept
    {
        // Кандидаты из цепочки hash4 уже совпали по четырём байтам, поэтому
        // трёхбайтовый порог для новых расстояний недостижим: близкие
        // допускают 4 байта, дальние — 5.
        return dist < min_dist_ ? 4 : 5;
    }

    [[nodiscard]] Match find(std::size_t i) noexcept
    {
        Match best;     // лучшее совпадение с новым расстоянием
        Match best_rep; // лучшее из совпадений с повторным расстоянием

        insert_before(i);

        const std::size_t max_len = n_ - i;
        const int rep_limit = std::min<int>(p_.rep_limit, 4);
        const std::uint32_t* const head = scratch_.head.data();
        const std::uint32_t* const prev = scratch_.prev.data();
        const std::uint32_t max_match = max_match_;
        const std::uint32_t nice_len = p_.nice_len;

        for (int r = 0; r < rep_limit; ++r) {
            const std::uint32_t dist = reps_[r];
            if (dist == 0 || dist > i || dist > max_match) {
                continue;
            }
            if (src_[i] != src_[i - dist]) {
                continue;
            }
            const std::size_t len = simd::match_len(src_ + i, src_ + (i - dist), max_len);
            if (len >= 3 && len > best_rep.len) {
                best_rep.len = static_cast<std::uint32_t>(len);
                best_rep.dist = dist;
                best_rep.rep = r;
            }
        }

        if (i + 4 <= n_) {
            const std::uint32_t h = hash4(src_ + i, shift_);
            std::uint32_t cand = head[h];
            if (next_insert_ == i) {
                scratch_.prev[i] = cand;
                scratch_.head[h] = static_cast<std::uint32_t>(i);
                next_insert_ = i + 1;
            }
            std::uint32_t depth = p_.max_depth;
            while (cand != kNoPosition && depth-- != 0) {
                if (cand >= i) {
                    cand = prev[cand];
                    continue;
                }
                const std::uint32_t dist = static_cast<std::uint32_t>(i) - cand;
                if (dist > max_match) {
                    break;
                }
                // Коллизию хеша дешевле отбросить до обращения к SIMD.
                if (load_u32(src_ + i) != load_u32(src_ + cand)) {
                    cand = prev[cand];
                    continue;
                }
                const int min_len = min_match_for(dist);
                // Стандартный фильтр «может ли кандидат побить текущий
                // лучший?»: сравнение байта сразу за текущей лучшей длиной.
                if (best.len >= static_cast<std::uint32_t>(min_len)) {
                    const std::size_t probe = best.len;
                    if (i + probe < n_ && src_[i + probe] != src_[cand + probe]) {
                        cand = prev[cand];
                        continue;
                    }
                }
                const std::size_t len = simd::match_len(src_ + i, src_ + cand, max_len);
                if (len >= static_cast<std::size_t>(min_len) &&
                    (len > best.len || (len == best.len && dist < best.dist))) {
                    best.len = static_cast<std::uint32_t>(len);
                    best.dist = dist;
                    best.rep = -1;
                }
                if (best.len >= nice_len) {
                    break;
                }
                cand = prev[cand];
            }
        } else if (next_insert_ == i) {
            next_insert_ = i + 1;
        }

        // Повторное расстояние дешевле: нужен один байт индекса вместо слота
        // и младших бит.  Принимаем его, если он не хуже лучшего совпадения с
        // новым расстоянием более чем на один байт.
        if (best_rep.len >= 3 &&
            (best.len == 0 || best_rep.len + 1 >= best.len)) {
            return best_rep;
        }
        if (best.len < 3) {
            best.len = 0;
        }
        return best;
    }

    void flush_literals()
    {
        if (run_ != 0) {
            out_.ctrl.push_back(static_cast<std::uint8_t>(run_ - 1));
            run_ = 0;
        }
    }

    void emit_literal(std::size_t pos)
    {
        const std::uint8_t previous = pos == 0 ? 0 : src_[pos - 1];
        const std::uint8_t ctx = out_.ctx_bits == 0
                                     ? 0
                                     : static_cast<std::uint8_t>(previous >> (8 - out_.ctx_bits));
        out_.literals[ctx].push_back(src_[pos]);
        ++out_.literal_count;
        ++run_;
        if (run_ == 128) {
            flush_literals();
        }
    }

    void emit_match(std::size_t pos, const Match& m)
    {
        flush_literals();

        const std::uint32_t len = m.len;
        const std::uint32_t len_minus = len - 3;
        const std::uint32_t slot = std::min<std::uint32_t>(len_minus, 63);
        const std::uint8_t ctrl = static_cast<std::uint8_t>(
            (m.rep >= 0 ? 0xC0u : 0x80u) | slot);
        out_.ctrl.push_back(ctrl);
        if (slot == 63) {
            append_varint(out_.len, len_minus - 63);
        }

        if (m.rep >= 0) {
            out_.rep.push_back(static_cast<std::uint8_t>(m.rep));
            if (m.rep > 0) {
                const std::uint32_t d = reps_[m.rep];
                for (int k = m.rep; k > 0; --k) {
                    reps_[k] = reps_[k - 1];
                }
                reps_[0] = d;
            }
            ++out_.rep_count;
        } else {
            const int bits = bit_width(m.dist);
            out_.dslot.push_back(static_cast<std::uint8_t>(bits));
            const int nbits = bits - 1;
            append_dist_bits(m.dist - (1u << nbits), nbits);
            reps_[3] = reps_[2];
            reps_[2] = reps_[1];
            reps_[1] = reps_[0];
            reps_[0] = m.dist;
        }

        ++out_.match_count;
        out_.match_bytes += len;
        (void)pos;
    }

    const std::uint8_t* src_;
    std::size_t n_;
    const Params& p_;
    BlockStreams& out_;
    Scratchpad& scratch_;
    unsigned shift_;
    std::uint32_t min_dist_;
    std::uint32_t max_match_;
    std::uint32_t reps_[4]{};
    std::size_t next_insert_ = 0;
    std::uint32_t run_ = 0;
    std::uint64_t dist_bits_ = 0;
    unsigned dist_bit_count_ = 0;
};

} // namespace

Params params_for(Level level) noexcept
{
    Params p;
    p.level = level;
    switch (level) {
    case Level::Store:
        p.hash_bits = 16;
        p.max_depth = 1;
        p.nice_len = 4;
        p.lazy = 0;
        p.ctx_bits = 0;
        p.rep_limit = 0;
        break;
    case Level::Fast:
        p.hash_bits = 18;
        p.max_depth = 6;
        p.nice_len = 24;
        p.lazy = 0;
        p.ctx_bits = 2;
        p.rep_limit = 1;
        break;
    case Level::Balanced:
        p.hash_bits = 18;
        p.max_depth = 16;
        p.nice_len = 64;
        p.lazy = 1;
        p.ctx_bits = 3;
        p.rep_limit = 2;
        break;
    case Level::Maximum:
        p.hash_bits = 20;
        p.max_depth = 128;
        p.nice_len = 128;
        p.lazy = 2;
        p.ctx_bits = 4;
        p.rep_limit = 4;
        break;
    }
    return p;
}

void BlockStreams::clear()
{
    ctx_bits = 0;
    packed_distances = false;
    literals.clear();
    ctrl.clear();
    len.clear();
    dslot.clear();
    dbytes.clear();
    rep.clear();
    literal_count = 0;
    match_count = 0;
    rep_count = 0;
    match_bytes = 0;
}

void compress(const std::uint8_t* src, std::size_t size, const Params& params,
              Scratchpad& scratch, BlockStreams& out)
{
    if (size > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("LZ block is larger than 4 GiB");
    }
    out.clear();
    out.ctx_bits = 0;
    out.packed_distances = true;
    out.literals.resize(1);
    if (size == 0) {
        return;
    }

    std::uint8_t ctx_bits = std::min<std::uint8_t>(params.ctx_bits, 8);
    // Разделение по контекстам окупает заголовки каждого потока только на
    // достаточно больших блоках.
    if (size < (64u << 10)) {
        ctx_bits = 0;
    } else if (size < (512u << 10) && ctx_bits > 2) {
        ctx_bits = 2;
    }
    out.ctx_bits = ctx_bits;
    out.literals.resize(std::size_t{1} << ctx_bits);

    const std::size_t literal_reserve = size / out.literals.size() + 64;
    for (auto& stream : out.literals) {
        stream.reserve(literal_reserve);
    }
    out.ctrl.reserve(size / 16 + 64);
    out.len.reserve(size / 256 + 64);
    out.dslot.reserve(size / 32 + 64);
    out.dbytes.reserve(size / 16 + 64);
    out.rep.reserve(size / 32 + 64);

    unsigned hash_bits = std::clamp<unsigned>(params.hash_bits, 1u, 24u);
    while (hash_bits > 11 && (std::size_t{1} << hash_bits) > (size / 2 + 1)) {
        --hash_bits;
    }

    Parser parser(src, size, params, out, hash_bits, scratch);
    parser.run();
}

void compress(const std::uint8_t* src, std::size_t size, const Params& params,
              BlockStreams& out)
{
    Scratchpad scratch;
    compress(src, size, params, scratch, out);
}

namespace {

template <bool PackedDistances>
bool decompress_body(const BlockStreams& streams,
                     std::size_t size,
                     std::uint8_t* dst) noexcept
{
    const std::size_t ctx_count = std::size_t{1} << streams.ctx_bits;

    const std::uint8_t* ctrl_p = streams.ctrl.data();
    const std::uint8_t* const ctrl_end = ctrl_p + streams.ctrl.size();
    const std::uint8_t* len_p = streams.len.data();
    const std::uint8_t* const len_end = len_p + streams.len.size();
    const std::uint8_t* dslot_p = streams.dslot.data();
    const std::uint8_t* const dslot_end = dslot_p + streams.dslot.size();
    const std::uint8_t* dbytes_p = streams.dbytes.data();
    const std::uint8_t* const dbytes_end = dbytes_p + streams.dbytes.size();
    const std::uint8_t* rep_p = streams.rep.data();
    const std::uint8_t* const rep_end = rep_p + streams.rep.size();

    const std::uint8_t* lit_p[256];
    const std::uint8_t* lit_end[256];
    for (std::size_t k = 0; k < ctx_count; ++k) {
        lit_p[k] = streams.literals[k].data();
        lit_end[k] = lit_p[k] + streams.literals[k].size();
    }

    const auto copy_match = simd::copy_match_overcopy_fn();
    const std::uint8_t ctx_bits = streams.ctx_bits;

    [[maybe_unused]] std::uint64_t dist_bitbuf = 0;
    [[maybe_unused]] unsigned dist_bit_count = 0;

    std::uint32_t reps[4] = {1, 1, 1, 1};
    std::size_t pos = 0;
    std::uint8_t previous = 0;

    while (pos < size) {
        if (ctrl_p == ctrl_end) {
            return false;
        }
        const std::uint8_t token = *ctrl_p++;

        if ((token & 0x80u) == 0) {
            const std::size_t run = static_cast<std::size_t>(token) + 1;
            if (run > size - pos) {
                return false;
            }
            if (ctx_bits == 0) {
                const std::uint8_t* const p = lit_p[0];
                if (static_cast<std::size_t>(lit_end[0] - p) < run) {
                    return false;
                }
                std::memcpy(dst + pos, p, run);
                lit_p[0] = p + run;
                previous = dst[pos + run - 1];
                pos += run;
            } else {
                const unsigned shift = 8u - ctx_bits;
                for (std::size_t k = 0; k < run; ++k) {
                    // Контекст литерала выводится из байта, предшествующего
                    // каждому литералу, поэтому он может меняться внутри одной
                    // серии.  Кодер распределяет литералы по байтам, а не сериям.
                    const std::size_t ctx = static_cast<std::size_t>(previous >> shift);
                    const std::uint8_t* const p = lit_p[ctx];
                    if (p == lit_end[ctx]) {
                        return false;
                    }
                    const std::uint8_t value = *p;
                    lit_p[ctx] = p + 1;
                    dst[pos++] = value;
                    previous = value;
                }
            }
        } else {
            std::uint32_t len_value = 3 + (token & 0x3Fu);
            if ((token & 0x3Fu) == 0x3Fu) {
                std::uint64_t extra = 0;
                if (!read_varint(len_p, len_end, extra)) {
                    return false;
                }
                // Длина хранится 32-битной, поэтому расширение LEB128 сначала
                // проверяется на влезание в остаток блока: повреждённый varint
                // иначе усекся бы до uint32_t и дал бы ложное совпадение длины.
                if (len_value > size - pos) {
                    return false;
                }
                if (extra > size - pos - len_value ||
                    extra > std::numeric_limits<std::uint32_t>::max() -
                                len_value) {
                    return false;
                }
                len_value += static_cast<std::uint32_t>(extra);
            }
            if (len_value > size - pos) {
                return false;
            }

            std::uint32_t dist;
            if ((token & 0x40u) != 0) {
                if (rep_p == rep_end) {
                    return false;
                }
                const std::uint8_t index = *rep_p++;
                if (index > 3) {
                    return false;
                }
                dist = reps[index];
                if (index > 0) {
                    const std::uint32_t d = reps[index];
                    for (int k = index; k > 0; --k) {
                        reps[k] = reps[k - 1];
                    }
                    reps[0] = d;
                }
            } else {
                if (dslot_p == dslot_end) {
                    return false;
                }
                const std::uint8_t bits = *dslot_p++;
                if (bits == 0 || bits > 31) {
                    return false;
                }
                std::uint32_t value = 0;
                if constexpr (PackedDistances) {
                    const int nbits = static_cast<int>(bits) - 1;
                    if (nbits != 0) {
                        while (dist_bit_count < static_cast<unsigned>(nbits)) {
                            if (dbytes_p == dbytes_end) {
                                return false;
                            }
                            if (dbytes_end - dbytes_p >= 4) {
                                dist_bitbuf |= static_cast<std::uint64_t>(
                                                   load_u32(dbytes_p))
                                               << dist_bit_count;
                                dbytes_p += 4;
                                dist_bit_count += 32;
                            } else {
                                dist_bitbuf |=
                                    static_cast<std::uint64_t>(*dbytes_p++)
                                    << dist_bit_count;
                                dist_bit_count += 8;
                            }
                        }
                        value = static_cast<std::uint32_t>(dist_bitbuf) &
                                ((1u << nbits) - 1u);
                        dist_bitbuf >>= nbits;
                        dist_bit_count -= static_cast<unsigned>(nbits);
                    }
                    dist = value + (1u << nbits);
                } else {
                    const int bytes = (bits + 7) >> 3;
                    if constexpr (std::endian::native == std::endian::little) {
                        if (static_cast<std::size_t>(dbytes_end - dbytes_p) >= 4) {
                            // dbytes почти всегда длиннее четырёх байт, поэтому
                            // читаем слово целиком и отбрасываем лишние байты:
                            // ветвление по длине расстояния уходит из горячего цикла.
                            value = load_u32(dbytes_p) & kByteMasks[bytes];
                            dbytes_p += bytes;
                        } else {
                            if (static_cast<std::size_t>(dbytes_end - dbytes_p) <
                                static_cast<std::size_t>(bytes)) {
                                return false;
                            }
                            const std::uint8_t* const db = dbytes_p;
                            value = db[0];
                            if (bytes >= 2) {
                                value |= static_cast<std::uint32_t>(db[1]) << 8;
                            }
                            if (bytes >= 3) {
                                value |= static_cast<std::uint32_t>(db[2]) << 16;
                            }
                            if (bytes == 4) {
                                value |= static_cast<std::uint32_t>(db[3]) << 24;
                            }
                            dbytes_p = db + bytes;
                        }
                    } else {
                        if (static_cast<std::size_t>(dbytes_end - dbytes_p) <
                            static_cast<std::size_t>(bytes)) {
                            return false;
                        }
                        const std::uint8_t* const db = dbytes_p;
                        value = db[0];
                        if (bytes >= 2) {
                            value |= static_cast<std::uint32_t>(db[1]) << 8;
                        }
                        if (bytes >= 3) {
                            value |= static_cast<std::uint32_t>(db[2]) << 16;
                        }
                        if (bytes == 4) {
                            value |= static_cast<std::uint32_t>(db[3]) << 24;
                        }
                        dbytes_p = db + bytes;
                    }
                    dist = value;
                }
                reps[3] = reps[2];
                reps[2] = reps[1];
                reps[1] = reps[0];
                reps[0] = dist;
            }

            if (dist == 0 || dist > pos) {
                return false;
            }

            copy_match(dst + pos, dist, len_value, size - pos);
            previous = dst[pos + len_value - 1];
            pos += len_value;
        }
    }

    if (ctrl_p != ctrl_end || len_p != len_end || dslot_p != dslot_end ||
        rep_p != rep_end || dbytes_p != dbytes_end) {
        return false;
    }
    if constexpr (PackedDistances) {
        // В последнем байте упакованного потока могут остаться только
        // нулевые добивочные биты (до 7).
        if (dist_bit_count >= 8) {
            return false;
        }
        if (dist_bit_count != 0 &&
            (dist_bitbuf & ((std::uint64_t{1} << dist_bit_count) - 1)) != 0) {
            return false;
        }
    }
    for (std::size_t k = 0; k < ctx_count; ++k) {
        if (lit_p[k] != lit_end[k]) {
            return false;
        }
    }
    return true;
}

} // namespace

bool decompress(const BlockStreams& streams, std::size_t size, std::uint8_t* dst) noexcept
{
    if (streams.ctx_bits > 8) {
        return false;
    }
    const std::size_t ctx_count = std::size_t{1} << streams.ctx_bits;
    if (streams.literals.size() != ctx_count) {
        return false;
    }
    if (size == 0) {
        // У пустого блока не может быть ни одного токена или литерала:
        // проверяем это так же строго, как исчерпание потоков ниже.
        if (!streams.ctrl.empty() || !streams.len.empty() ||
            !streams.dslot.empty() || !streams.dbytes.empty() ||
            !streams.rep.empty()) {
            return false;
        }
        for (const auto& literal : streams.literals) {
            if (!literal.empty()) {
                return false;
            }
        }
        return true;
    }
    if (streams.packed_distances) {
        return decompress_body<true>(streams, size, dst);
    }
    return decompress_body<false>(streams, size, dst);
}

} // namespace lza::lz

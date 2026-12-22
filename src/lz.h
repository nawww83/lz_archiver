#pragma once

// Стадия предобработки LZ77.
//
// Парсер выдаёт пять независимых байтовых потоков и по одному потоку литералов
// на группу контекста.  Именно разделение потоков позволяет энтропийной стадии
// моделировать токены, длины, расстояния и литералы с разными распределениями.
// Формат токенов намеренно байтовый, поэтому каждый поток можно подать в кодер
// Huffman или rANS без побитовой обвязки.
//
// Поток токенов (один управляющий байт на токен):
//   0x00..0x7F  серия литералов длиной (ctrl + 1) байт
//   0x80..0xBF  совпадение с новым расстоянием; младшие 6 бит — слот длины
//   0xC0..0xFF  совпадение с одним из последних четырёх расстояний
//
// Длина равна 3 + slot, а после slot 63 в потоке "len" идёт расширение LEB128.
// Новое расстояние хранится как байт числа бит в "dslot" и ceil(bits / 8)
// байт в порядке little-endian в "dbytes", что держит малые расстояния
// в одном байте плюс хорошо сжимаемый слот.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "format.h"

namespace lza::lz {

inline constexpr std::uint32_t kNoPosition = 0xFFFFFFFFu;
inline constexpr std::uint32_t kMaxMatchSearch = 1u << 22; // окно 4 MiB

struct Params {
    Level level = Level::Balanced;
    std::uint32_t hash_bits = 18;
    std::uint32_t max_depth = 32;
    std::uint32_t nice_len = 64;
    std::uint32_t lazy = 1;
    std::uint8_t ctx_bits = 3;
    std::uint8_t rep_limit = 2;
    // Формат кодирует расстояние слотом до 31 бита, поэтому значения выше
    // 0x7FFFFFFF при разборе ограничиваются.
    std::uint32_t max_match = kMaxMatchSearch;
};

[[nodiscard]] Params params_for(Level level) noexcept;

struct BlockStreams {
    std::uint8_t ctx_bits = 0;
    // Новый формат dbytes: расстояние кодируется только младшими bits-1
    // битами (старший бит известен из dslot), упакованными подряд.  Старый
    // формат (false) нужен для чтения прежних архивов.
    bool packed_distances = false;
    std::vector<std::vector<std::uint8_t>> literals; // потоков 1 << ctx_bits
    std::vector<std::uint8_t> ctrl;
    std::vector<std::uint8_t> len;   // дополнительные байты длины
    std::vector<std::uint8_t> dslot; // разрядность нового расстояния
    std::vector<std::uint8_t> dbytes;
    std::vector<std::uint8_t> rep;   // индекс rep-совпадения

    // Статистика.
    std::uint64_t literal_count = 0;
    std::uint64_t match_count = 0;
    std::uint64_t rep_count = 0;
    std::uint64_t match_bytes = 0;

    [[nodiscard]] std::uint64_t token_count() const noexcept { return ctrl.size(); }
    [[nodiscard]] std::size_t stream_count() const noexcept { return 1 + literals.size() + 4; }
    void clear();
};

// Переиспользуемые рабочие таблицы парсера.  `head` — цепочки хеша (2^hash_bits
// ячеек), `prev` — предыдущая позиция для каждой позиции блока.  На блок в
// несколько МиБ это до 20 МиБ, поэтому таблицы живут в контексте потока: иначе
// каждый блок платил бы за выделение и разогрев страниц заново.
struct Scratchpad {
    std::vector<std::uint32_t> head;
    std::vector<std::uint32_t> prev;
};

// Разбирает `src` в потоки токенов.  `out` полностью заменяется.  `scratch`
// переиспользуется между вызовами и после возврата не хранит ссылок на `src`.
void compress(const std::uint8_t* src, std::size_t size, const Params& params,
              Scratchpad& scratch, BlockStreams& out);

// Удобная обёртка для одиночного вызова, когда переиспользовать таблицы негде.
void compress(const std::uint8_t* src, std::size_t size, const Params& params,
              BlockStreams& out);

// Восстанавливает ровно `size` байт в `dst`.  Возвращает false при
// повреждённых потоках (неверное расстояние, обрыв потока, выход за буфер).
[[nodiscard]] bool decompress(const BlockStreams& streams, std::size_t size, std::uint8_t* dst) noexcept;

} // namespace lza::lz

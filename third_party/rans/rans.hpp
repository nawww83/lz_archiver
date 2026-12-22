#pragma once

#include "counter.hpp"
#include "io_utils.hpp"
#include "quantizer.hpp"

#include <algorithm>
#include <vector>

#if defined(_MSC_VER)
    // MSVC
    #define RESTRICT __restrict
#elif defined(__GNUC__) || defined(__clang__)
    // GCC и Clang
    #define RESTRICT __restrict__
#else
    // Остальные (или если не поддерживается)
    #define RESTRICT
#endif


namespace rans {

using u8 = cnt::u8;
using u16 = cnt::u16;
using u32 = cnt::u32;
using u64 = cnt::u64;

constexpr u32 Lmax = 65536;   // Doesn't change it!
constexpr u32 Bflush = 65536; // Doesn't change it!

// Максимальный размер заголовка и служебных полей, кроме сжатого тела.
constexpr u32 HeaderOverhead =
    static_cast<u32>(sizeof(u32) * 5 + sizeof(u8) * 2 + cnt::M * 3);
// Максимальный вход, для которого required_bytes() и out_size помещаются в u32.
constexpr u32 MaxInputSize = (0xFFFFFFFFu - HeaderOverhead) / 2;

struct DecoderInfo {
    // u32, а не u16: частота может быть равна L == 65536 и не влезает в u16.
    u32 f;        // Частота
    u16 cum_f;    // Накопленная частота (всегда < L <= 65536)
    u8 symbol;    // Символ-байт
};

struct FreqPair {
    u8 symbol;
    u32 count;
};

class Rans{
    public:
        explicit Rans() {}
        void encode(const u8* RESTRICT input, u32 in_size, u8* RESTRICT output, u32& out_size,
                    qnt::Mode mode = qnt::Mode::Precise);
        [[nodiscard]] bool decode(const u8* RESTRICT input, u32 in_size, u8* RESTRICT output, u32 out_size);
        u32 required_bytes(u32 in_size) const {
            // 0 означает некорректный размер (пустой вход или переполнение u32).
            if (in_size == 0 || in_size > MaxInputSize) [[unlikely]] return 0;
            // 2 байта (M-1, mode|logL) + 5*u32 (4 состояния + размер) +
            // максимум 3 байта на символ (режим Precise).
            return static_cast<u32>(static_cast<u64>(in_size) * 2 + HeaderOverhead);
        }
    private:
        io_u::io_utils io;
        cnt::Counter<Lmax> mCounter;
        std::array<u8, Lmax> mLut;
        std::array<DecoderInfo, cnt::M> dec_table;
};

inline void Rans::encode(const u8* RESTRICT input, u32 in_size, u8* RESTRICT output, u32& out_size,
                         qnt::Mode mode) {
    // Пустой/слишком большой вход или неизвестный режим: out_size == 0 —
    // сигнал ошибки. Пустой вход иначе дал бы Ms == 0 и переполнение при
    // записи Ms - 1; слишком большой не помещается в out_size/required_bytes.
    if (in_size == 0 || in_size > MaxInputSize ||
        static_cast<u32>(mode) > static_cast<u32>(qnt::Mode::Pow235)) [[unlikely]] {
        out_size = 0;
        return;
    }

    // 1. Считаем частоты и приводим их к выбранному режиму квантования.
    std::array<u32, cnt::M> freq{};
    u32 L;
    if (mode == qnt::Mode::Precise) {
        // Точная нормализация (аналог арифметического кодирования).
        auto res = mCounter.count(input, in_size);
        freq = res.frequencies;
        L = res.Lscale;
    } else {
        const auto raw = cnt::Counter<Lmax>::histogram(input, in_size);
        L = cnt::Counter<Lmax>::choose_L(raw);
        qnt::quantize(raw, L, mode, freq);
    }
    const int logL = cnt::int_log(L);

    // 2. Таблицы индексируются непосредственно символом: сортировка по
    //    частоте не нужна (mLut декодера и так строится по диапазонам
    //    состояний, а dec_table целиком помещается в L1).
    std::array<u32, cnt::M> fr{}; // Частоты по символам
    std::array<u32, cnt::M> cs{}; // Накопленные частоты
    std::array<u8,  cnt::M> sh{}; // Степень двойки в частоте
    std::array<u64, cnt::M> magic{}; // ceil(2^48 / odd): точное деление без коррекции
    std::array<u64, cnt::M> thr{}; // fr[i] * Bflush (порог ренормализации)
    std::array<u32, cnt::M> lmf{}; // L - fr[i]
    u32 Ms = 0;
    u32 cumulative = 0;
    for (u32 sym = 0; sym < cnt::M; ++sym) {
        const u32 f = freq[sym];
        if (f == 0) continue;
        ++Ms;
        fr[sym] = f;
        cs[sym] = cumulative;
        cumulative += f;

        int tz = 0;
        while (((f >> tz) & 1u) == 0) ++tz;
        sh[sym] = static_cast<u8>(tz);
        const u32 odd = f >> tz;
        // y < odd * Bflush <= 2^32, поэтому (y * ceil(2^48/odd)) >> 48
        // равно floor(y / odd) без корректирующего умножения.
        magic[sym] = ((u64(1) << 48) + odd - 1) / odd;
        thr[sym] = static_cast<u64>(f) * Bflush;
        lmf[sym] = L - f;
    }
    assert(cumulative == L);
    // В Release проверяем явно: некорректные частоты дали бы битый поток.
    if (cumulative != L) [[unlikely]] { out_size = 0; return; }

    // 4. Записываем заголовок.
    //    Байт режима/масштаба: mode (2 бита) | logL (5 бит).
    //    Частоты квантованных режимов пишем экспонентами в битовом потоке:
    //      Precise: sym:8, f-1:16
    //      Pow2:    sym:8, a:5
    //      Pow23:   sym:8, a:5, b:4
    //      Pow235:  sym:8, a:5, b:4, c:3
    u8* out_ptr = output;
    *(out_ptr++) = static_cast<u8>(Ms - 1);
    *(out_ptr++) = static_cast<u8>((static_cast<u32>(mode) << 5) | static_cast<u32>(logL));
    {
        qnt::BitWriter bw(out_ptr);
        for (u32 sym = 0; sym < cnt::M; ++sym) {
            if (fr[sym] == 0) continue;
            bw.put(sym, 8);
            if (mode == qnt::Mode::Precise) {
                bw.put(fr[sym] - 1, 16);
            } else {
                u32 a, b, c;
                qnt::pow_exponents(fr[sym], a, b, c);
                bw.put(a, 5);
                if (mode != qnt::Mode::Pow2) bw.put(b, 4);
                if (mode == qnt::Mode::Pow235) bw.put(c, 3);
            }
        }
        out_ptr += bw.bytes();
    }

    // Резервируем место под финальные состояния и размер
    u8* const x_ptr = out_ptr; out_ptr += sizeof(u32);
    u8* const y_ptr = out_ptr; out_ptr += sizeof(u32);
    u8* const z_ptr = out_ptr; out_ptr += sizeof(u32);
    u8* const w_ptr = out_ptr; out_ptr += sizeof(u32);
    io.copy_to_mem<u32>(in_size, out_ptr);
    out_ptr += sizeof(u32);

    const u32 mask = Bflush - 1;

    // 5. Кодирование (Quad-Interleaved rANS). PATH выбирает способ деления на частоту:
    //    0 - сдвиг (Pow2), 1 - обратное умножение (Precise/Pow23/Pow235).
    auto run = [&]<int PATH>() {
        auto divf = [&](u32 v, u32 idx) -> u32 {
            if constexpr (PATH == 0) {
                return v >> sh[idx];
            } else {
                const u32 y = v >> sh[idx];
                // Точное floor(y / odd): ошибка ceil-реципрока меньше 1/odd
                // на всём диапазоне y < odd * Bflush, коррекция не нужна.
                return static_cast<u32>((static_cast<u64>(y) * magic[idx]) >> 48);
            }
        };

        u32 x = L, y = L, z = L, w = L;

        u32 i = 0;
        for (; i + 3 < in_size; i += 4) {
            const u32 idx_x = input[i];
            const u32 idx_y = input[i+1];
            const u32 idx_z = input[i+2];
            const u32 idx_w = input[i+3];

            // Нормализация для всех четырех (выталкиваем в out_ptr).
            // thr[] = fr[] * Bflush и lmf[] = L - fr[] посчитаны заранее.
            if (x >= thr[idx_x]) { io.copy_to_mem<u16>(static_cast<u16>(x & mask), out_ptr); out_ptr += 2; x >>= 16; }
            if (y >= thr[idx_y]) { io.copy_to_mem<u16>(static_cast<u16>(y & mask), out_ptr); out_ptr += 2; y >>= 16; }
            if (z >= thr[idx_z]) { io.copy_to_mem<u16>(static_cast<u16>(z & mask), out_ptr); out_ptr += 2; z >>= 16; }
            if (w >= thr[idx_w]) { io.copy_to_mem<u16>(static_cast<u16>(w & mask), out_ptr); out_ptr += 2; w >>= 16; }

            // Непосредственно rANS кодирование
            x += divf(x, idx_x) * lmf[idx_x] + cs[idx_x];
            y += divf(y, idx_y) * lmf[idx_y] + cs[idx_y];
            z += divf(z, idx_z) * lmf[idx_z] + cs[idx_z];
            w += divf(w, idx_w) * lmf[idx_w] + cs[idx_w];
        }

        if (i < in_size) {
            const u32 idx_x = input[i];
            if (x >= thr[idx_x]) { io.copy_to_mem<u16>(static_cast<u16>(x & mask), out_ptr); out_ptr += 2; x >>= 16; }
            x += divf(x, idx_x) * lmf[idx_x] + cs[idx_x];
            i++;
        }
        if (i < in_size) {
            const u32 idx_y = input[i];
            if (y >= thr[idx_y]) { io.copy_to_mem<u16>(static_cast<u16>(y & mask), out_ptr); out_ptr += 2; y >>= 16; }
            y += divf(y, idx_y) * lmf[idx_y] + cs[idx_y];
            i++;
        }
        if (i < in_size) {
            const u32 idx_z = input[i];
            if (z >= thr[idx_z]) { io.copy_to_mem<u16>(static_cast<u16>(z & mask), out_ptr); out_ptr += 2; z >>= 16; }
            z += divf(z, idx_z) * lmf[idx_z] + cs[idx_z];
            i++;
        }

        // Сохраняем финальные состояния в заголовок
        io.copy_to_mem<u32>(x, x_ptr);
        io.copy_to_mem<u32>(y, y_ptr);
        io.copy_to_mem<u32>(z, z_ptr);
        io.copy_to_mem<u32>(w, w_ptr);

        out_size = static_cast<u32>(out_ptr - output);
    };

    switch (mode) {
        case qnt::Mode::Pow2:    run.template operator()<0>(); break;
        case qnt::Mode::Precise:
        case qnt::Mode::Pow23:
        case qnt::Mode::Pow235:  run.template operator()<1>(); break;
        default:
            out_size = 0; // недостижимо: mode проверен выше
            break;
    }
}

inline bool Rans::decode(const u8* RESTRICT input, u32 in_size, u8* RESTRICT output, u32 out_size) {
    if (in_size < 2) [[unlikely]] return false; // заголовок не помещается
    const u8* in_ptr = input;
    // header: mode | logL, затем упакованная таблица частот
    const int M = static_cast<int>(*in_ptr) + 1;
    in_ptr += sizeof(u8);
    const u8 mode_logL = *(in_ptr++);
    const u32 mode = mode_logL >> 5;   // 0=Precise, 1=Pow2, 2=Pow23, 3=Pow235
    const int logL = mode_logL & 0x1F;
    // В Release проверяем заголовок явно: logL <= 16 (Lmax), M <= 256,
    // mode кодируется двумя битами. Иначе mLut/dec_table вышли бы за границы.
    if (M > cnt::M || logL > 16 || mode > 3) [[unlikely]] return false;
    const u32 L = (1u << logL);
    if (L < 2) [[unlikely]] return false; // logL == 0 не даёт рабочего диапазона

    // Всё, что после двухбайтного заголовка, читается только в этих границах.
    const size_t avail = static_cast<size_t>(in_size) - 2;
    qnt::BitReader br(in_ptr, avail);
    std::array<bool, cnt::M> seen{};
    u32 current_cum = 0;
    for (int i = 0; i < M; ++i) {
        if (!br.ok()) [[unlikely]] return false; // обрыв в битовой таблице
        const u32 sym = br.get(8);
        if (sym >= cnt::M) [[unlikely]] return false;
        if (seen[sym]) [[unlikely]] return false; // символ задан дважды
        seen[sym] = true;

        u32 f;
        if (mode == 0) {
            f = br.get(16) + 1;
        } else {
            const u32 a = br.get(5);
            u32 b = 0, c = 0;
            if (mode >= 2) b = br.get(4);
            if (mode == 3) c = br.get(3);
            if (!br.ok()) [[unlikely]] return false;
            // Границы экспонент проверяем до вычисления частоты: иначе
            // 2^a * 3^b * 5^c переполнило бы u32. Сама частота считается в u64.
            if (a > static_cast<u32>(logL) || b > 10 || c > 6) [[unlikely]] return false;
            u64 f64 = u64(1) << a;
            for (u32 t = 0; t < b; ++t) f64 *= 3;
            for (u32 t = 0; t < c; ++t) f64 *= 5;
            if (f64 == 0 || f64 > L) [[unlikely]] return false;
            f = static_cast<u32>(f64);
        }
        if (!br.ok()) [[unlikely]] return false;

        // Заполняем таблицу
        if (f == 0 || f > L - current_cum) [[unlikely]] return false; // битые частоты
        dec_table[sym] = { f, static_cast<u16>(current_cum), static_cast<u8>(sym) };

        // LUT указывает непосредственно на символ: он же пишется в выход,
        // а частота и cum берутся из таблицы по символу.
        for (u32 j = current_cum; j < current_cum + f; ++j) {
            mLut[j] = static_cast<u8>(sym);
        }
        current_cum += f;
    }
    // После таблицы частот чтение обязано остаться в границах буфера.
    if (!br.ok()) [[unlikely]] return false;
    // Сумма частот должна покрыть весь диапазон L, иначе в mLut останутся
    // неинициализированные ячейки.
    if (current_cum != L) [[unlikely]] return false;

    const size_t table_bytes = br.bytes();
    if (table_bytes > avail) [[unlikely]] return false;
    const size_t header_bytes = 2 + table_bytes;
    // Перед чтением 4 финальных состояний и decompressed_size должно
    // остаться не менее 5 * sizeof(u32).
    if (in_size < header_bytes || in_size - header_bytes < 5 * sizeof(u32)) [[unlikely]] {
        return false;
    }
    in_ptr = input + header_bytes;

    u32 x; u32 y; u32 z; u32 w;
    io.read_mem<u32>(x, in_ptr);
    in_ptr += sizeof(u32);
    io.read_mem<u32>(y, in_ptr);
    in_ptr += sizeof(u32);
    io.read_mem<u32>(z, in_ptr);
    in_ptr += sizeof(u32);
    io.read_mem<u32>(w, in_ptr);
    in_ptr += sizeof(u32);

    u32 decompressed_size;
    io.read_mem<u32>(decompressed_size, in_ptr);
    in_ptr += sizeof(u32);
    if (decompressed_size != out_size) [[unlikely]] return false;

    // Начало сжатых данных (сразу после 20-байтного заголовка состояний).
    // Левее этой границы читать нельзя.
    const u8* const stream_begin = in_ptr;
    in_ptr = input + in_size;
    u8* out = output + decompressed_size;

    const u32 mask = L - 1;
    // Обработка остатка от деления на 4 (если есть)
    if ((size_t)(out - output) % 4 == 3) {
        if (z < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; z = (z << 16) | io.read_val<u16>(in_ptr);
        }
        const u8 sz = mLut[z & mask];
        const auto& inf_z = dec_table[sz];
        out--;
        out[0] = sz;
        z = (z >> logL) * inf_z.f + (z & mask) - inf_z.cum_f;
    }
    if ((size_t)(out - output) % 4 == 2) {
        if (y < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; y = (y << 16) | io.read_val<u16>(in_ptr);
        }
        const u8 sy = mLut[y & mask];
        const auto& inf_y = dec_table[sy];
        out--;
        out[0] = sy;
        y = (y >> logL) * inf_y.f + (y & mask) - inf_y.cum_f;
    }
    if ((size_t)(out - output) % 4 == 1) {
        if (x < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; x = (x << 16) | io.read_val<u16>(in_ptr);
        }
        const u8 sx = mLut[x & mask];
        const auto& inf_x = dec_table[sx];
        out--;
        out[0] = sx;
        x = (x >> logL) * inf_x.f + (x & mask) - inf_x.cum_f;
    }
    while (out > output) {
        // 1. Нормализация всех четырех (Branchless-style)
        if (w < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; w = (w << 16) | io.read_val<u16>(in_ptr);
        }
        if (z < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; z = (z << 16) | io.read_val<u16>(in_ptr);
        }
        if (y < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; y = (y << 16) | io.read_val<u16>(in_ptr);
        }
        if (x < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2; x = (x << 16) | io.read_val<u16>(in_ptr);
        }

        // 2. Получаем символы из LUT (Процессор может делать это параллельно)
        const u8 sx = mLut[x & mask];
        const u8 sy = mLut[y & mask];
        const u8 sz = mLut[z & mask];
        const u8 sw = mLut[w & mask];

        const auto& inf_x = dec_table[sx];
        const auto& inf_y = dec_table[sy];
        const auto& inf_z = dec_table[sz];
        const auto& inf_w = dec_table[sw];

        // 3. Запись 4 байт (LIFO порядок!). Четыре byte-store дешевле
        //    ручной сборки u32: компилятор и так держит символы в байтах,
        //    а shifts+or добавляют ~5 инструкций на итерацию.
        out -= 4;
        out[3] = sw;
        out[2] = sz;
        out[1] = sy;
        out[0] = sx;

        // 4. Шаги rANS (выполняются в суперскалярном режиме)
        w = (w >> logL) * inf_w.f + (w & mask) - inf_w.cum_f;
        z = (z >> logL) * inf_z.f + (z & mask) - inf_z.cum_f;
        y = (y >> logL) * inf_y.f + (y & mask) - inf_y.cum_f;
        x = (x >> logL) * inf_x.f + (x & mask) - inf_x.cum_f;
    }

    // Финальная нормализация: кодировщик выталкивает 16 бит перед самой
    // первой операцией для каждого состояния. Эти слова (при logL == 16 и
    // частоте 1) лежат в начале тела и ещё не прочитаны: после декодирования
    // состояние равно L >> 16. Дотягиваем его до L в порядке, обратном
    // первоначальному выталкиванию x, y, z, w.
    auto finish = [&](u32& s) -> bool {
        if (s < L) [[unlikely]] {
            if (in_ptr - stream_begin < 2) [[unlikely]] return false;
            in_ptr -= 2;
            s = (s << 16) | io.read_val<u16>(in_ptr);
        }
        return s == L;
    };
    if (!finish(w) || !finish(z) || !finish(y) || !finish(x)) [[unlikely]] return false;

    // Поток должен быть израсходован целиком, а состояния - вернуться к L.
    if (in_ptr != stream_begin) [[unlikely]] return false;
    if (x != L || y != L || z != L || w != L) [[unlikely]] return false;
    return true;
}

} // namespace rans

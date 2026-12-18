// Защита всего файла кодом Рида–Соломона: кадрирование, выживание заголовка и
// восстановление.
//
// Раскладка контейнера (все целые — little-endian):
//
//   +---------------------------------------------+
//   | блок заголовка: 512 байт (занято 32)         |  <- копия 1, по границе сектора
//   +---------------------------------------------+
//   | кадр 0: m пачек по (k + 2t) * 32 байт        |  <- m*k*32 защищённых байт
//   | кадр 1 ...                                   |
//   +---------------------------------------------+
//   | блок трейлера: те же 512 байт                |  <- копия 2, по границе сектора
//   +---------------------------------------------+
//
// Защищённая полезная нагрузка кадра — это
// [u64 chunk_size][u64 xxh64(chunk)][chunk][нули], разложенная на m пачек по 32
// перемежённых кодовых слова.  Внутри пачки сначала идут k срезов полезной
// нагрузки, затем 2t срезов чётности, поэтому открытый текст кадра — это
// конкатенация областей нагрузки, а не первые байты закодированного кадра;
// recover_file() собирает их обратно.  Длина куска и его контрольная сумма лежат
// внутри защищённых данных, так что повреждённый заголовок кадра исправляется
// вместе с данными, а кадр, раскодировавшийся в *другое* корректное кодовое
// слово (повреждение за пределами t), всё равно отбраковывается по контрольной
// сумме, а не записывается молча.
//
// Пачки кадра не лежат на диске подряд: закодированный кадр раскладывается
// полосами по 32 байта, и полоса q берётся из пачки (q mod m) по смещению
// 32 * (q div m).  Это удваивает перемежение на уровне раскладки и, главное,
// меняет форму повреждения: сплошная дыра длиной L попадает в каждую пачку
// порциями по 32 * ceil(L / (32 m)) байт, то есть тратит примерно один байт
// чётности на байт дыры.  Без этого 512-байтный сектор давал 16 ошибок в одном
// кодовом слове, а 4096-байтный (4Kn) — 128, что не покрывал ни один уровень.
//
// Поэтому гарантия уровня выражается в байтах сплошной дыры, а не в секторах:
// доступный запас — 32 * m * t байт (см. contiguous_burst_bytes), и одиночный
// сектор 4Kn переживает даже самый дешёвый уровень.  Выравнивание при этом не
// важно: полосы режут дыру независимо от того, где она началась.

#include "redundancy.h"

#include "fileio.h"
#include "rs_kernel.h"
#include "simd.h"
#include "util.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>

namespace lza::rs {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kBlockBytes = 512; // один сектор в 512 байт
// Версия 2 пишет кадр полосами по 32 байта; версия 1 (пачки подряд) читается
// ради архивов, созданных до перемежения, но больше не создаётся.
constexpr std::uint8_t kContainerVersion = 2;
constexpr std::uint8_t kLegacyVersion = 1;
// Ширина полосы равна ширине среза кодового слова (32 байта), поэтому полоса
// всегда лежит внутри одной пачки и целиком принадлежит одному срезу.
constexpr std::uint64_t kStripeBytes = 32;
constexpr std::uint64_t kFrameHeaderBytes = 16; // длина куска + XXH64
constexpr std::uint64_t kFrameTarget = 1u << 20;
constexpr std::uint32_t kMaxFrameBatches = 1u << 16;

double seconds_since(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

bool cancelled(std::atomic_bool* cancel) noexcept
{
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

void emit_progress(const ProgressFn& fn, const Progress& progress)
{
    if (fn) {
        fn(progress);
    }
}

// Пачек на кадр: достаточно много, чтобы заголовок кадра утонул в шуме, и
// достаточно мало, чтобы повреждённый кадр терял не больше примерно одного МиБ.
std::uint32_t frame_batches_for(std::uint8_t k) noexcept
{
    const std::uint64_t batch_plain = static_cast<std::uint64_t>(k) * 32;
    const std::uint64_t batches = (kFrameTarget + batch_plain - 1) / batch_plain;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(batches, kMaxFrameBatches));
}

// Минимум пачек в кадре.  Запас кадра в байтах сплошной дыры равен 32 * m * t,
// поэтому хвостовой кадр из нескольких пачек защищал бы слишком мало: дыра в
// сектор 4Kn (4096 байт) требует m >= 4096 / (32 t) пачек.  Такой минимум
// добивается нулями, и тогда обещание «один сектор 4Kn переживает любой уровень»
// выполняется для архива любого размера, а не только для полного кадра.
constexpr std::uint64_t kUnalignedSector = 4096;

std::uint32_t minimum_batches(const RedundancySpec& spec) noexcept
{
    if (spec.t == 0) {
        return 0;
    }
    const std::uint64_t per_batch =
        kStripeBytes * static_cast<std::uint64_t>(spec.t);
    return static_cast<std::uint32_t>((kUnalignedSector + per_batch - 1) / per_batch);
}

struct Geometry {
    std::uint8_t t = 0;
    std::uint8_t k = 0;
    std::uint32_t batches = 0;        // пачек Рида–Соломона в кадре
    std::uint64_t frame_capacity = 0; // защищённых байт на кадр
    std::uint64_t chunk_capacity = 0; // байт архива на кадр
    std::uint64_t coded_frame = 0;    // закодированных байт на кадр

    [[nodiscard]] bool valid() const noexcept
    {
        return t != 0 && k != 0 && batches != 0 && chunk_capacity != 0 &&
               coded_frame != 0;
    }
};

Geometry geometry_for(const RedundancySpec& spec, std::uint32_t batches = 0) noexcept
{
    Geometry geometry;
    geometry.t = spec.t;
    geometry.k = spec.k;
    if (spec.t == 0 || spec.k == 0) {
        return geometry;
    }
    // Число пачек в кадре хранится в заголовке контейнера, и читатель обязан
    // уважать его, а не пересчитывать по уровню: иначе контейнер, записанный с
    // другим размером кадра, перестал бы читаться.  Ноль означает «взять
    // стандартную геометрию», которую пишет protect_file().
    geometry.batches = batches != 0 ? batches : frame_batches_for(spec.k);
    if (geometry.batches == 0 || geometry.batches > kMaxFrameBatches) {
        return Geometry{};
    }
    geometry.frame_capacity =
        static_cast<std::uint64_t>(geometry.batches) * spec.k * 32;
    if (geometry.frame_capacity <= kFrameHeaderBytes) {
        return Geometry{};
    }
    geometry.chunk_capacity = geometry.frame_capacity - kFrameHeaderBytes;
    geometry.coded_frame = static_cast<std::uint64_t>(geometry.batches) *
                           (static_cast<std::uint64_t>(spec.k) + 2ull * spec.t) * 32;
    return geometry;
}

// ------------------------------------------------------------ блок заголовка

// Разворачивает закодированный кадр в полосы по 32 байта: полоса q берётся из
// пачки (q mod m) по смещению 32 * (q div m).  Читаем целыми плитками по
// несколько полос сразу, чтобы не гонять по одной строке кэша, а писать
// подряд по возрастанию q.
void stripe_interleave(const std::uint8_t* coded,
                       std::size_t batches,
                       std::size_t batch_bytes,
                       std::uint8_t* out) noexcept
{
    const std::size_t stripes_per_batch = batch_bytes / kStripeBytes;
    constexpr std::size_t kTile = 8; // 8 полос = 256 байт подряд из одной пачки
    for (std::size_t s0 = 0; s0 < stripes_per_batch; s0 += kTile) {
        const std::size_t count = std::min(kTile, stripes_per_batch - s0);
        for (std::size_t b = 0; b < batches; ++b) {
            const std::uint8_t* src = coded + b * batch_bytes + s0 * kStripeBytes;
            std::uint8_t* dst = out + (s0 * batches + b) * kStripeBytes;
            for (std::size_t k = 0; k < count; ++k) {
                std::memcpy(dst + k * batches * kStripeBytes, src + k * kStripeBytes,
                            kStripeBytes);
            }
        }
    }
}

// Обратная операция к stripe_interleave().
void stripe_deinterleave(const std::uint8_t* in,
                         std::size_t batches,
                         std::size_t batch_bytes,
                         std::uint8_t* coded) noexcept
{
    const std::size_t stripes_per_batch = batch_bytes / kStripeBytes;
    constexpr std::size_t kTile = 8;
    for (std::size_t s0 = 0; s0 < stripes_per_batch; s0 += kTile) {
        const std::size_t count = std::min(kTile, stripes_per_batch - s0);
        for (std::size_t b = 0; b < batches; ++b) {
            std::uint8_t* dst = coded + b * batch_bytes + s0 * kStripeBytes;
            const std::uint8_t* src = in + (s0 * batches + b) * kStripeBytes;
            for (std::size_t k = 0; k < count; ++k) {
                std::memcpy(dst + k * kStripeBytes,
                            src + k * batches * kStripeBytes, kStripeBytes);
            }
        }
    }
}

void build_header_block(std::uint8_t* block,
                        Redundancy level,
                        const RedundancySpec& spec,
                        const Geometry& geometry,
                        std::uint64_t plain_bytes) noexcept
{
    std::memset(block, 0, kBlockBytes);
    std::memcpy(block, kRecoveryMagic, sizeof(kRecoveryMagic));
    block[8] = kContainerVersion;
    block[9] = static_cast<std::uint8_t>(level);
    block[10] = spec.t;
    block[11] = spec.k;
    store_u32(block + 12, geometry.batches);
    store_u64(block + 16, plain_bytes);
    // Зарезервированное слово по смещению 28 остаётся нулевым, поэтому
    // контрольная сумма покрывает только байты 0..23.
    store_u32(block + 24, static_cast<std::uint32_t>(xxh64(block, 24)));
}

// Разбирает одну 512-байтную копию заголовка.  Возвращает ложь, когда это вовсе
// не заголовок (не та магия, плохая контрольная сумма, невозможная геометрия).
bool parse_header_block(const std::uint8_t* block, ProtectedInfo& info) noexcept
{
    if (std::memcmp(block, kRecoveryMagic, sizeof(kRecoveryMagic)) != 0) {
        return false;
    }
    if (block[8] != kLegacyVersion && block[8] != kContainerVersion) {
        return false;
    }
    const std::uint32_t stored = load_u32(block + 24);
    if (stored != static_cast<std::uint32_t>(xxh64(block, 24))) {
        return false;
    }
    const auto level = static_cast<Redundancy>(block[9]);
    if (static_cast<std::uint8_t>(level) < static_cast<std::uint8_t>(Redundancy::Low) ||
        static_cast<std::uint8_t>(level) > static_cast<std::uint8_t>(Redundancy::Maximum)) {
        return false;
    }
    const RedundancySpec spec = redundancy_spec(level);
    if (block[10] != spec.t || block[11] != spec.k) {
        return false;
    }
    const std::uint32_t batches = load_u32(block + 12);
    if (batches == 0 || batches > kMaxFrameBatches) {
        return false;
    }
    const std::uint64_t plain_bytes = load_u64(block + 16);
    if (plain_bytes > (1ull << 48)) {
        return false;
    }
    if (load_u32(block + 28) != 0) {
        return false;
    }
    info.protected_file = true;
    info.striped = block[8] >= kContainerVersion;
    info.level = level;
    info.t = spec.t;
    info.k = spec.k;
    info.frame_batches = batches;
    info.plain_bytes = plain_bytes;
    return true;
}

bool write_all(std::ofstream& out, const void* data, std::size_t size)
{
    if (size == 0) {
        return true;
    }
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return out.good();
}

// Находит и проверяет заголовок.  Побеждает ведущая копия; копия из трейлера —
// запасной вариант на случай, когда испорчен самый первый сектор файла.
bool load_info(const std::filesystem::path& file, ProtectedInfo& info, std::string& error)
{
    info = ProtectedInfo{};
    fileio::FileReader in;
    if (!in.open(file, error)) {
        return false;
    }
    const std::uint64_t file_size = in.size();
    if (file_size < 2 * kBlockBytes) {
        error = "recovery container is shorter than its header";
        return false;
    }

    std::array<std::uint8_t, kBlockBytes> leading{};
    std::array<std::uint8_t, kBlockBytes> trailing{};
    // Обе копии заголовка читаются с заменами: нечитаемый сектор в одной из них
    // не должен мешать разбору другой.  Для кода Рида–Соломона нули вместо
    // непрочитанных байт — обычная ошибка в известных позициях.
    fileio::ReadResult read;
    if (!in.read(0, leading.data(), leading.size(), true, read, error)) {
        return false;
    }
    if (!in.read(file_size - kBlockBytes, trailing.data(), trailing.size(), true, read,
                 error)) {
        return false;
    }

    ProtectedInfo head;
    ProtectedInfo tail;
    const bool head_ok = parse_header_block(leading.data(), head);
    const bool tail_ok = parse_header_block(trailing.data(), tail);
    if (head_ok) {
        info = head;
        info.trailer_valid = tail_ok;
    } else if (tail_ok) {
        info = tail;
        info.header_from_trailer = true;
        info.trailer_valid = true;
    } else {
        error = "recovery container header is damaged in both copies";
        return false;
    }
    info.encoded_bytes = file_size;

    // Заголовок, прошедший свою контрольную сумму, после повреждения всё ещё
    // может быть бессмыслицей; отбраковываем число кадров, которого файл
    // физически не вмещает.  Геометрия берётся из заголовка: число пачек в кадре
    // — его часть, а не константа уровня.
    const Geometry geometry =
        geometry_for(redundancy_spec(info.level), info.frame_batches);
    if (!geometry.valid()) {
        error = "recovery container declares an impossible frame geometry";
        return false;
    }
    const std::uint64_t body = file_size - 2 * kBlockBytes;
    const std::uint64_t max_frames = body / geometry.coded_frame + 1;
    if (info.plain_bytes > max_frames * geometry.chunk_capacity) {
        error = "recovery container header does not fit the file size";
        return false;
    }
    return true;
}

} // namespace

std::filesystem::path temporary_path(const char* tag)
{
    static std::atomic<std::uint64_t> sequence{0};
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        dir = std::filesystem::current_path(ec);
    }
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    return dir / (std::string(tag) + "_" + std::to_string(stamp) + "_" +
                  std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) +
                  ".tmp");
}

bool available() noexcept
{
    return simd::has_avx2() && kernel::available();
}

std::uint64_t contiguous_burst_bytes(Redundancy level) noexcept
{
    const RedundancySpec spec = redundancy_spec(level);
    const Geometry geometry = geometry_for(spec);
    if (!geometry.valid()) {
        return 0;
    }
    return kStripeBytes * geometry.batches * spec.t;
}

bool sniff(const std::filesystem::path& file, bool& protected_file, std::string& error)
{
    protected_file = false;
    fileio::FileReader in;
    if (!in.open(file, error)) {
        return false;
    }
    std::array<std::uint8_t, sizeof(kRecoveryMagic)> magic{};
    // Магия читается с заменами: нечитаемый первый сектор — это ещё не приговор,
    // а повод проверить копию в трейлере.  Слишком короткий файл здесь не
    // ошибка: он просто не контейнер, и решение остаётся за парсером архива.
    fileio::ReadResult read;
    bool magic_ok = false;
    if (in.read(0, magic.data(), magic.size(), true, read, error)) {
        magic_ok = std::memcmp(magic.data(), kRecoveryMagic, magic.size()) == 0;
    }
    error.clear();
    if (!magic_ok) {
        // Первый сектор повреждается чаще всего, а в нём лежит магия.  В
        // трейлере те же байты, поэтому совпадение там всё равно опознаёт
        // контейнер; иначе это обычный архив, и разбирать его ошибки будет
        // парсер ниже.
        const std::uint64_t size = in.size();
        if (size < 2 * kBlockBytes) {
            return true;
        }
        if (!in.read(size - kBlockBytes, magic.data(), magic.size(), true, read, error)) {
            return false;
        }
        if (std::memcmp(magic.data(), kRecoveryMagic, magic.size()) != 0) {
            return true;
        }
    }
    ProtectedInfo info;
    if (!load_info(file, info, error)) {
        return false;
    }
    protected_file = true;
    return true;
}

bool protect_file(const std::filesystem::path& plain,
                  const std::filesystem::path& out,
                  Redundancy level,
                  const ProgressFn& progress,
                  std::atomic_bool* cancel,
                  std::uint64_t& extra_bytes,
                  std::string& error,
                  std::uint32_t frame_batches)
{
    extra_bytes = 0;
    const auto start = Clock::now();
    const RedundancySpec spec = redundancy_spec(level);
    if (spec.t == 0) {
        error = "redundancy is disabled";
        return false;
    }
    if (!available()) {
        error = "Reed-Solomon redundancy requires an AVX2 capable CPU";
        return false;
    }

    // Входной архив читается через позиционный API: у писателя чётности нет
    // права подставлять нули вместо непрочитанных байт, поэтому здесь
    // `allow_erasure == false` и любая ошибка ввода-вывода сразу прекращает
    // работу.  Проверка размера тоже идёт по дескриптору: файл не должен
    // измениться между измерением и чтением.
    fileio::FileReader in;
    if (!in.open(plain, error)) {
        return false;
    }
    const std::uint64_t plain_size = in.size();

    const Geometry geometry = geometry_for(spec, frame_batches);
    if (!geometry.valid()) {
        error = "invalid redundancy geometry";
        return false;
    }
    // Кадр не может быть меньше минимума для сектора 4Kn: иначе хвост файла
    // получал бы больше пачек, чем объявлено в заголовке, и читатель разрезал
    // бы кадры не по той границе.
    if (frame_batches != 0 && frame_batches < minimum_batches(spec)) {
        error = "frame batch count is below the 4Kn sector minimum for this level";
        return false;
    }

    // Последний кадр занимает только те пачки, которые нужны его куску: добивать
    // маленький архив до полного кадра в один МиБ означало бы сделать избыточность
    // больше самого архива.  Но ниже минимума для сектора 4Kn он не опускается
    // (см. minimum_batches), иначе у хвоста файла запас был бы меньше сектора.
    const std::uint64_t batch_plain = static_cast<std::uint64_t>(spec.k) * 32;
    const std::uint64_t batch_coded =
        (static_cast<std::uint64_t>(spec.k) + 2ull * spec.t) * 32;
    const std::uint64_t batch_floor = minimum_batches(spec);
    const auto coded_size_for = [&](std::uint64_t chunk) {
        const std::uint64_t batches = std::max(
            batch_floor,
            (kFrameHeaderBytes + chunk + batch_plain - 1) / batch_plain);
        return batches * batch_coded;
    };

    const std::uint64_t frames = plain_size == 0
                                     ? 0
                                     : (plain_size + geometry.chunk_capacity - 1) /
                                           geometry.chunk_capacity;
    std::uint64_t coded_bytes = 2 * kBlockBytes;
    if (frames != 0) {
        const std::uint64_t full_frames = frames - 1;
        const std::uint64_t last_chunk =
            plain_size - full_frames * geometry.chunk_capacity;
        coded_bytes += full_frames * geometry.coded_frame + coded_size_for(last_chunk);
    }

    std::array<std::uint8_t, kBlockBytes> header{};
    build_header_block(header.data(), level, spec, geometry, plain_size);

    std::ofstream os(out, std::ios::binary | std::ios::trunc);
    if (!os) {
        error = "cannot create the recovery container";
        return false;
    }

    auto fail = [&](std::string message) {
        os.close();
        std::error_code remove_ec;
        std::filesystem::remove(out, remove_ec);
        error = std::move(message);
        return false;
    };

    if (!write_all(os, header.data(), header.size())) {
        return fail("cannot write the recovery container header");
    }

    Progress p;
    p.phase = Progress::Phase::Protect;
    p.input_total = plain_size;
    p.output_total = coded_bytes;
    p.block_count = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(frames, std::numeric_limits<std::uint32_t>::max()));
    emit_progress(progress, p);

    std::vector<std::uint8_t> buffer;
    std::vector<std::uint8_t> coded;
    std::vector<std::uint8_t> striped;
    fileio::ReadResult read;
    std::uint64_t written = 2 * kBlockBytes;
    std::uint64_t done = 0;
    for (std::uint64_t frame = 0; frame < frames; ++frame) {
        if (cancelled(cancel)) {
            return fail("cancelled");
        }
        const std::uint64_t chunk =
            std::min<std::uint64_t>(geometry.chunk_capacity, plain_size - done);
        const std::uint64_t batches_needed = std::max<std::uint64_t>(
            batch_floor,
            (kFrameHeaderBytes + chunk + batch_plain - 1) / batch_plain);
        buffer.assign(static_cast<std::size_t>(batches_needed * batch_plain), 0);
        if (!in.read(done, buffer.data() + kFrameHeaderBytes,
                     static_cast<std::size_t>(chunk), false, read, error)) {
            return fail(error);
        }
        store_u64(buffer.data(), chunk);
        store_u64(buffer.data() + 8,
                  xxh64(buffer.data() + kFrameHeaderBytes,
                        static_cast<std::size_t>(chunk)));
        if (!kernel::encode(spec.t, spec.k, buffer.data(), buffer.size(), coded)) {
            return fail("Reed-Solomon encoder rejected the frame layout");
        }
        // Раскладываем кадр полосами: смежные байты диска попадают в разные
        // пачки, поэтому сплошная дыра тратит запас всех пачек сразу.
        striped.resize(coded.size());
        stripe_interleave(coded.data(), static_cast<std::size_t>(coded.size() / batch_coded),
                          static_cast<std::size_t>(batch_coded), striped.data());
        if (!write_all(os, striped.data(), striped.size())) {
            return fail("cannot write the recovery container");
        }
        written += striped.size();
        done += chunk;
        p.input_done = done;
        p.output_done = written;
        p.block_index = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(frame + 1, std::numeric_limits<std::uint32_t>::max()));
        p.elapsed_seconds = seconds_since(start);
        emit_progress(progress, p);
    }

    if (!write_all(os, header.data(), header.size())) {
        return fail("cannot write the recovery container trailer");
    }
    os.flush();
    if (!os.good()) {
        return fail("failed to flush the recovery container");
    }
    os.close();
    if (!os.good()) {
        return fail("failed to close the recovery container");
    }

    extra_bytes = written - plain_size;
    p.input_done = plain_size;
    p.output_done = written;
    p.block_index = p.block_count;
    p.elapsed_seconds = seconds_since(start);
    emit_progress(progress, p);
    return true;
}

bool recover_file(const std::filesystem::path& encoded,
                  const std::filesystem::path& out,
                  RecoverReport& report,
                  const ProgressFn& progress,
                  std::atomic_bool* cancel,
                  std::string& error)
{
    report = RecoverReport{};
    const auto start = Clock::now();
    if (!available()) {
        error = "Reed-Solomon recovery requires an AVX2 capable CPU";
        return false;
    }

    ProtectedInfo info;
    if (!load_info(encoded, info, error)) {
        return false;
    }
    report.info = info;

    const RedundancySpec spec = redundancy_spec(info.level);
    const Geometry geometry = geometry_for(spec, info.frame_batches);
    if (!geometry.valid()) {
        error = "invalid redundancy geometry in the container header";
        return false;
    }

    // Контейнер читается позиционно и с заменами: нечитаемый сектор диска
    // превращается в нули, а для кода Рида–Соломона это обычная ошибка в
    // известных позициях, которая исправляется в пределах радиуса уровня.
    fileio::FileReader in;
    if (!in.open(encoded, error)) {
        return false;
    }
    std::ofstream os(out, std::ios::binary | std::ios::trunc);
    if (!os) {
        error = "cannot create the recovered archive";
        return false;
    }

    auto fail = [&](std::string message) {
        os.close();
        std::error_code remove_ec;
        std::filesystem::remove(out, remove_ec);
        error = std::move(message);
        return false;
    };

    const std::uint64_t batch_coded =
        (static_cast<std::uint64_t>(spec.k) + 2ull * spec.t) * 32;
    std::uint64_t remaining = info.encoded_bytes - 2 * kBlockBytes;
    const std::uint64_t total_coded = remaining;
    std::uint64_t offset = kBlockBytes;

    Progress p;
    p.phase = Progress::Phase::Recover;
    p.input_total = total_coded;
    p.output_total = total_coded;
    p.input_done = 0;
    emit_progress(progress, p);

    std::vector<std::uint8_t> buffer;
    std::vector<std::uint8_t> coded;
    std::vector<std::uint8_t> plain_buffer;
    std::uint64_t total_plain = 0;
    std::uint64_t frame = 0;
    while (remaining != 0) {
        if (cancelled(cancel)) {
            return fail("cancelled");
        }
        const std::uint64_t take = std::min(geometry.coded_frame, remaining);
        if (take % batch_coded != 0) {
            return fail("recovery frame " + std::to_string(frame) +
                        " is truncated");
        }
        const bool last = take == remaining;
        const std::uint64_t frame_batches = take / batch_coded;
        buffer.resize(static_cast<std::size_t>(take));
        fileio::ReadResult read;
        if (!in.read(offset, buffer.data(), buffer.size(), true, read, error)) {
            return fail(error);
        }
        // Нечитаемые сектора диска уже заменены нулями: для декодера это
        // обычные ошибки в известных позициях.
        const std::uint64_t erased = read.erased_bytes;
        report.unreadable_bytes += erased;
        const std::string erased_note =
            erased == 0 ? std::string()
                        : " (" + std::to_string(erased) +
                              " bytes of this frame could not be read from the disk)";

        // Кадр разложен по диску полосами; декодер ожидает пачки подряд.
        // Контейнеры версии 1 писали пачки подряд и читаются как есть.
        std::uint8_t* batches = buffer.data();
        if (info.striped) {
            coded.resize(buffer.size());
            stripe_deinterleave(buffer.data(), static_cast<std::size_t>(frame_batches),
                                static_cast<std::size_t>(batch_coded), coded.data());
            batches = coded.data();
        }

        std::uint64_t repaired_batches = 0;
        if (!kernel::decode(spec.t, spec.k, batches, buffer.size(),
                            repaired_batches)) {
            return fail("recovery frame " + std::to_string(frame) +
                        " is damaged beyond the configured level (" +
                        redundancy_name(info.level) + ", up to " +
                        std::to_string(contiguous_burst_bytes(info.level)) +
                        " bytes of a contiguous hole in a full frame)" + erased_note);
        }
        ++report.frames;
        if (repaired_batches != 0) {
            ++report.repaired_frames;
            report.repaired_batches += repaired_batches;
        }

        // Каждая пачка — это k срезов нагрузки и следом 2t срезов чётности,
        // поэтому открытый текст кадра — конкатенация областей нагрузки, а не
        // первые байты закодированного буфера.
        const std::uint64_t batch_plain = static_cast<std::uint64_t>(spec.k) * 32;
        const std::uint64_t frame_plain = frame_batches * batch_plain;
        if (frame_plain < kFrameHeaderBytes) {
            return fail("recovery frame " + std::to_string(frame) +
                        " is too short to hold its header");
        }
        plain_buffer.resize(static_cast<std::size_t>(frame_plain));
        for (std::uint64_t b = 0; b < frame_batches; ++b) {
            std::memcpy(plain_buffer.data() + static_cast<std::size_t>(b * batch_plain),
                        batches + static_cast<std::size_t>(b * batch_coded),
                        static_cast<std::size_t>(batch_plain));
        }

        const std::uint64_t chunk_size = load_u64(plain_buffer.data());
        const std::uint64_t chunk_hash = load_u64(plain_buffer.data() + 8);
        // Граница проверяется по размеру именно этого кадра: последний кадр
        // может быть короче полного, и заявленный в нём размер не должен
        // выходить за пределы plain_buffer.
        if (chunk_size > frame_plain - kFrameHeaderBytes ||
            chunk_size > geometry.chunk_capacity ||
            total_plain + chunk_size > info.plain_bytes) {
            return fail("recovery frame " + std::to_string(frame) +
                        " declares an impossible size");
        }
        if (!last && chunk_size != geometry.chunk_capacity) {
            return fail("recovery frame " + std::to_string(frame) +
                        " is shorter than a full frame");
        }
        if (chunk_size != 0 &&
            xxh64(plain_buffer.data() + kFrameHeaderBytes,
                  static_cast<std::size_t>(chunk_size)) != chunk_hash) {
            // Код раскодировался в другое корректное кодовое слово — это
            // классический отказ за пределами радиуса любого кода RS.
            return fail("recovery frame " + std::to_string(frame) +
                        " passed Reed-Solomon but failed its checksum "
                        "(damage beyond the configured level)" + erased_note);
        }
        if (chunk_size != 0 &&
            !write_all(os, plain_buffer.data() + kFrameHeaderBytes,
                       static_cast<std::size_t>(chunk_size))) {
            return fail("cannot write the recovered archive");
        }
        total_plain += chunk_size;
        if (repaired_batches != 0) {
            report.repaired_bytes += chunk_size;
        }
        remaining -= take;
        offset += take;
        ++frame;
        p.input_done = total_coded - remaining;
        p.output_done = p.input_done;
        p.block_index = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(frame, std::numeric_limits<std::uint32_t>::max()));
        p.elapsed_seconds = seconds_since(start);
        emit_progress(progress, p);
    }

    if (total_plain != info.plain_bytes) {
        return fail("recovered " + std::to_string(total_plain) +
                    " bytes, the container header declares " +
                    std::to_string(info.plain_bytes));
    }

    os.flush();
    if (!os.good()) {
        return fail("failed to flush the recovered archive");
    }
    os.close();
    if (!os.good()) {
        return fail("failed to close the recovered archive");
    }
    report.seconds = seconds_since(start);
    return true;
}

bool repair_file(const std::filesystem::path& file,
                 RecoverReport& report,
                 bool& rewritten,
                 const ProgressFn& progress,
                 std::atomic_bool* cancel,
                 std::string& error)
{
    report = RecoverReport{};
    rewritten = false;

    ProtectedInfo info;
    if (!load_info(file, info, error)) {
        return false;
    }

    struct TempFile {
        std::filesystem::path path;
        ~TempFile()
        {
            if (!path.empty()) {
                std::error_code ec;
                std::filesystem::remove(path, ec);
            }
        }
    };

    TempFile plain{temporary_path("lza_repair_plain")};
    if (!recover_file(file, plain.path, report, progress, cancel, error)) {
        return false;
    }
    // Контейнер, у которого не читается ведущий блок заголовка или копия в
    // трейлере, пересобирается даже при чисто раскодированных кадрах: эти блоки
    // не покрыты чётностью, и повторное кодирование пишет их заново.  То же
    // верно, когда диск не отдал сектора, а нули вместо них случайно совпали с
    // настоящими данными: сектор всё равно надо записать заново.
    if (report.repaired_frames == 0 && report.unreadable_bytes == 0 &&
        !report.info.header_from_trailer && report.info.trailer_valid) {
        return true; // переписывать нечего: контейнер уцелел нетронутым
    }

    // Перекодируем исправленную копию на том же уровне: чётность, потраченная
    // на исправление, восстанавливается, и архив сможет пережить ещё один удар
    // в том же месте.  Число пачек в кадре берётся из заголовка, чтобы размер
    // кадра не менялся из-за ремонта; негодное значение заменяется стандартным.
    const std::uint32_t batches =
        info.frame_batches >= minimum_batches(redundancy_spec(info.level))
            ? info.frame_batches
            : 0;
    TempFile coded{temporary_path("lza_repair_coded")};
    std::uint64_t extra = 0;
    if (!protect_file(plain.path, coded.path, info.level, progress, cancel, extra,
                      error, batches)) {
        return false;
    }

    std::error_code ec;
    std::filesystem::path backup = file;
    backup += ".bak";
    std::filesystem::remove(backup, ec);
    ec.clear();
    std::filesystem::rename(file, backup, ec);
    if (ec) {
        error = "cannot move the damaged archive aside: " + ec.message();
        return false;
    }
    std::filesystem::rename(coded.path, file, ec);
    if (ec) {
        std::error_code restore_ec;
        std::filesystem::rename(backup, file, restore_ec);
        error = "cannot put the repaired archive in place: " + ec.message();
        return false;
    }
    coded.path.clear();
    std::filesystem::remove(backup, ec);
    rewritten = true;
    return true;
}

} // namespace lza::rs

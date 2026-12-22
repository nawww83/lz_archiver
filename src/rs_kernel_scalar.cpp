// Скалярная заглушка ядра Рида–Соломона.
//
// На не-x86 архитектурах AVX2-ядро (redundancy_avx2.cpp) не собирается:
// <immintrin.h> там нет.  Но redundancy.cpp обращается к kernel::available(),
// encode() и decode() безусловно, поэтому им нужны определения.  Заглушка
// честно говорит, что избыточность недоступна, и ничего не кодирует.

#include "rs_kernel.h"

namespace lza::rs::kernel {

bool available() noexcept
{
    return false;
}

bool encode(std::uint8_t,
            std::uint8_t,
            const std::uint8_t*,
            std::size_t,
            std::vector<std::uint8_t>& out)
{
    out.clear();
    return false;
}

bool decode(std::uint8_t,
            std::uint8_t,
            std::uint8_t*,
            std::size_t,
            std::uint64_t& repaired_batches)
{
    repaired_batches = 0;
    return false;
}

} // namespace lza::rs::kernel

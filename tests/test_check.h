#pragma once

// Общие счётчики и проверка для единиц трансляции тестового набора.
//
// test_core.cpp собирается обычными флагами, test_rs_vec.cpp — с -mavx2,
// поэтому общий код вынесен в заголовок: счётчики inline, а не в отдельном
// .cpp, чтобы не заводить лишний объектный файл ради двух переменных.

#include <cstdio>
#include <string_view>

namespace lza::test {

inline int g_checks = 0;
inline int g_failures = 0;

inline void check(bool condition, std::string_view what)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(what.size()), what.data());
    }
}

} // namespace lza::test

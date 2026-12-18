cmake_minimum_required(VERSION 3.21)

project(LzArchiver VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LZA_BUILD_GUI "Build the Qt Quick application" ON)
option(LZA_CONSOLE_UI "Build the GUI as a console executable (for diagnostics)" OFF)
option(LZA_BUILD_TESTS "Build the core test executable" ON)
option(LZA_BUILD_TOOL "Build the lzatool command line utility" ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# ------------------------------------------------------------ общие настройки

# AVX2 есть только на x86.  На других архитектурах (ARM64 и т.п.) <immintrin.h>
# и сами intrinsics отсутствуют, поэтому AVX2-единицы трансляции не входят в
# сборку, макрос LZA_HAVE_AVX2 не задаётся, а библиотека идёт скалярным путём.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|i[3-6]86|x86)$")
    set(LZA_X86 TRUE)
else()
    set(LZA_X86 FALSE)
    message(STATUS "Архитектура ${CMAKE_SYSTEM_PROCESSOR}: AVX2 отключён, сборка скалярная")
endif()

# Одни и те же предупреждения для всех наших таргетов: ядро, утилита, тесты и
# GUI.  Сторонние заголовки подключаются как системные и в отчёт не попадают.
function(lza_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# Единственные единицы трансляции, которым разрешено генерировать AVX2.
function(lza_enable_avx2_sources)
    if(MSVC)
        set_source_files_properties(${ARGN} PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    else()
        set_source_files_properties(${ARGN} PROPERTIES
            COMPILE_OPTIONS "-mavx2;-mfma;-O3")
    endif()
endfunction()

# ---------------------------------------------------------------- ядро библиотеки
set(LZA_CORE_SOURCES
    src/archive.cpp
    src/entropy.cpp
    src/fileio.cpp
    src/lfsr128_wrap.cpp
    src/lz.cpp
    src/redundancy.cpp
    src/simd.cpp
    third_party/huffman/huffman.cpp
)
if(LZA_X86)
    list(APPEND LZA_CORE_SOURCES src/simd_avx2.cpp src/redundancy_avx2.cpp)
else()
    # Заглушка ядра Рида–Соломона: избыточность недоступна, но модуль
    # восстановления остаётся в сборке и линкуется.
    list(APPEND LZA_CORE_SOURCES src/rs_kernel_scalar.cpp)
endif()

add_library(lza_core STATIC ${LZA_CORE_SOURCES})

target_include_directories(lza_core PUBLIC
    src
)

# Сторонний код подключается как системный: его предупреждения (например, о
# переменной, которая используется только в assert) не должны попадать в отчёт
# сборки проекта, а сами файлы остаются нетронутыми.
target_include_directories(lza_core SYSTEM PUBLIC
    third_party
    third_party/rans
    third_party/rs_vec
)

if(LZA_X86)
    target_compile_definitions(lza_core PRIVATE LZA_HAVE_AVX2=1)
    lza_enable_avx2_sources(src/simd_avx2.cpp src/redundancy_avx2.cpp)
    # На x86-64 lfsr.h автоматически включает SSE4.2-путь; AVX2 для него не
    # обязателен. На остальных архитектурах заголовок использует скалярный
    # fallback и дополнительных флагов не требует.
    if(NOT MSVC)
        set_source_files_properties(src/lfsr128_wrap.cpp PROPERTIES
            COMPILE_OPTIONS "-msse4.2")
    endif()
endif()

lza_enable_warnings(lza_core)

# ------------------------------------------------------------ командная строка
if(LZA_BUILD_TOOL)
    add_executable(lzatool tools/lzatool.cpp)
    target_link_libraries(lzatool PRIVATE lza_core)
    lza_enable_warnings(lzatool)
endif()

# --------------------------------------------------------------------- тесты
if(LZA_BUILD_TESTS)
    enable_testing()
    set(LZA_TEST_SOURCES tests/test_core.cpp)
    if(LZA_X86)
        list(APPEND LZA_TEST_SOURCES tests/test_rs_vec.cpp)
    endif()
    add_executable(lza_tests ${LZA_TEST_SOURCES})
    target_link_libraries(lza_tests PRIVATE lza_core)
    if(LZA_X86)
        # Прямые тесты rs_vec — такая же единица трансляции с AVX2, как ядра
        # библиотеки: заголовок использует intrinsics, которые иначе не собрать.
        # test_core.cpp при этом остаётся без -mavx2 и вызывает их только после
        # проверки simd::has_avx2().
        lza_enable_avx2_sources(tests/test_rs_vec.cpp)
        target_compile_definitions(lza_tests PRIVATE LZA_RS_VEC_TESTS=1)
    endif()
    lza_enable_warnings(lza_tests)
    add_test(NAME lza_core COMMAND lza_tests)
endif()

# ------------------------------------------------------------ приложение Qt Quick
if(LZA_BUILD_GUI)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2)

    qt_standard_project_setup()

    if(WIN32)
        # Иконку .exe задаёт ресурс Windows; без RC-компилятора сборка с
        # app.rc невозможна, поэтому язык включается только на Windows.
        enable_language(RC)
    endif()

    set(LZA_GUI_SOURCES
        src/main.cpp
        src/archivecontroller.cpp
        src/archivecontroller.h
    )
    if(WIN32)
        list(APPEND LZA_GUI_SOURCES resources/app.rc)
    endif()

    qt_add_executable(lzarchiver ${LZA_GUI_SOURCES})

    if(NOT LZA_CONSOLE_UI)
        set_target_properties(lzarchiver PROPERTIES WIN32_EXECUTABLE TRUE)
    endif()

    qt_add_resources(lzarchiver "qml"
        PREFIX "/"
        FILES
            qml/Main.qml
            qml/CompressPage.qml
            qml/ExtractPage.qml
            qml/DropZone.qml
            qml/StatCard.qml
            qml/FileList.qml
    )

    # Та же иконка внутри приложения: QIcon из qrc даёт значок окна на всех
    # платформах, а на Windows дополняет ресурс .exe для панели задач.
    qt_add_resources(lzarchiver "icons"
        PREFIX "/"
        FILES
            resources/icon.png
    )

    if(WIN32)
        # windres ищет app.ico из resources/app.rc по include-путям таргета.
        target_include_directories(lzarchiver PRIVATE resources)
    endif()

    target_link_libraries(lzarchiver PRIVATE
        lza_core
        Qt6::Core
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::QuickControls2
    )

    lza_enable_warnings(lzarchiver)

    set_target_properties(lzarchiver PROPERTIES
        OUTPUT_NAME "LzArchiver"
    )
endif()

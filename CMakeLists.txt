cmake_minimum_required(VERSION 3.16)
project(ihex C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(ihex
    src/main.c
    src/sb.c
    src/term.c
    src/hexview.c
    src/u8path.c
)

target_include_directories(ihex PRIVATE src)

if(MSVC)
    target_compile_options(ihex PRIVATE /W4)
else()
    target_compile_options(ihex PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    target_compile_definitions(ihex PRIVATE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    # CommandLineToArgvW（u8path 用宽字符命令行还原 UTF-8 文件名）
    target_link_libraries(ihex PRIVATE shell32)
endif()

option(IHEX_BUILD_TESTS "Build unit tests (ihex_test)" OFF)
if(IHEX_BUILD_TESTS)
    enable_testing()
    add_executable(ihex_test
        tests/test_ihex.c
        src/sb.c
        src/term.c
        src/hexview.c
        src/u8path.c
    )
    target_include_directories(ihex_test PRIVATE src)
    if(MSVC)
        target_compile_options(ihex_test PRIVATE /W4)
    else()
        target_compile_options(ihex_test PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(WIN32)
        target_compile_definitions(ihex_test PRIVATE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        target_link_libraries(ihex_test PRIVATE shell32)
    endif()
    add_test(NAME ihex_test COMMAND ihex_test)

    if(WIN32)
        add_executable(ihex_smoke tests/conpty_smoke.c)
        if(MSVC)
            target_compile_options(ihex_smoke PRIVATE /W4)
        else()
            target_compile_options(ihex_smoke PRIVATE -Wall -Wextra)
        endif()
        target_compile_definitions(ihex_smoke PRIVATE _CRT_SECURE_NO_WARNINGS)
        add_test(NAME ihex_smoke
                 COMMAND ihex_smoke $<TARGET_FILE:ihex>)
    endif()
endif()

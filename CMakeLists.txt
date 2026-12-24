cmake_minimum_required(VERSION 3.20)
project(Seamless VERSION 1.0.0 LANGUAGES C CXX ASM_MASM RC)
option(BUILD_TESTS "Build the test programs" ON)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Build this project with the 64-bit Microsoft compiler.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # no runtime to install
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin")

# Strict warnings, except for C4324: it only reports padding caused by alignas.
set(STRICT $<$<COMPILE_LANGUAGE:CXX>:/W4 /wd4324 /permissive- /utf-8>)

# No time stamps and no local paths in the result.
add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/Brepro>)
add_link_options(/Brepro /PDBALTPATH:%_PDB%)

add_library(zydis STATIC third_party/zydis/Zydis.c)
target_include_directories(zydis SYSTEM PUBLIC third_party/zydis)
target_compile_definitions(zydis PUBLIC ZYDIS_STATIC_BUILD ZYCORE_STATIC_BUILD)

# Everything that the patch and the tests have in common.
add_library(patchcore STATIC
    src/code_pool.cpp
    src/cpu.cpp
    src/decoder.cpp
    src/lowering.cpp
    src/pe_image.cpp
    src/stack_walk.cpp
    src/translator.cpp)
target_include_directories(patchcore PUBLIC src)
target_link_libraries(patchcore PUBLIC zydis)
target_compile_definitions(patchcore PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(patchcore PRIVATE ${STRICT})

# The patch itself: version.dll.
add_library(version SHARED
    src/runtime/fault_handler.cpp
    src/runtime/log.cpp
    src/runtime/main.cpp
    src/runtime/message_filter.cpp
    src/runtime/version_proxy.cpp
    src/runtime/version.def
    src/runtime/version.rc)
target_link_libraries(version PRIVATE patchcore user32)
target_compile_options(version PRIVATE ${STRICT})
string(REPLACE "." "," VERSION_COMMAS "${PROJECT_VERSION}.0")
target_compile_definitions(version PRIVATE
    PATCH_VERSION="${PROJECT_VERSION}"
    PATCH_VERSION_NUMBERS=${VERSION_COMMAS})

# The package for users. Its contents belong in the folder of the game.
file(READ LICENSE LICENCE_OF_PATCH)
file(READ third_party/zydis/LICENSE LICENCE_OF_ZYDIS)
file(WRITE "${CMAKE_BINARY_DIR}/seamless-licences.txt"
    "Seamless: Sword of the Sea on processors without AVX2\n\n${LICENCE_OF_PATCH}\n\nContains Zydis (https://github.com/zyantific/zydis)\n\n${LICENCE_OF_ZYDIS}")
install(FILES "$<TARGET_FILE:version>" DESTINATION .)
install(FILES "$<TARGET_FILE:version>" "${CMAKE_BINARY_DIR}/seamless-licences.txt" DESTINATION Surfer/Binaries/Win64)

if(BUILD_TESTS)
    add_library(testcommon STATIC tests/common.cpp tests/fragment.asm)
    target_include_directories(testcommon PUBLIC tests)
    target_link_libraries(testcommon PUBLIC patchcore)
    target_compile_options(testcommon PRIVATE ${STRICT})
    foreach(test instruction_tests region_tests game_check)
        add_executable(${test} tests/${test}.cpp)
        target_link_libraries(${test} PRIVATE testcommon)
        target_compile_options(${test} PRIVATE ${STRICT})
        target_compile_definitions(${test} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endforeach()

    # Compiled like the game.
    add_executable(sample_program tests/sample_program.cpp)
    target_compile_options(sample_program PRIVATE ${STRICT} /arch:AVX2 /EHsc)
endif()

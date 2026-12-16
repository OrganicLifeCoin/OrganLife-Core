cmake_minimum_required(VERSION 3.14)
project(OrganicLifeMLDSATests LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Boost CONFIG REQUIRED COMPONENTS filesystem)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
find_package(Threads REQUIRED)

get_filename_component(OLC_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(PQ_SOURCES
    ${OLC_SRC}/wallet/pqkey.cpp
    ${OLC_SRC}/wallet/pqcredentials_win.cpp
    ${OLC_SRC}/pqaddress.cpp
    ${OLC_SRC}/bech32.cpp
    ${OLC_SRC}/uint256.cpp
    ${OLC_SRC}/utilstrencodings.cpp
    ${OLC_SRC}/crypto/sha256.cpp
    ${OLC_SRC}/crypto/mldsa44.cpp
    ${OLC_SRC}/crypto/mldsa44_native.c
    ${OLC_SRC}/support/lockedpool.cpp
    ${OLC_SRC}/support/cleanse.cpp)
option(OLC_MLDSA_SIMD "Target ML-DSA arithmetic to the configured native CPU" OFF)
set(OLC_MLDSA_ISA_FLAGS "")
if(OLC_MLDSA_SIMD)
    enable_language(ASM)
    list(APPEND PQ_SOURCES ${OLC_SRC}/crypto/mldsa44_native_asm.S)
    include(CheckCXXSourceCompiles)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        set(OLC_MLDSA_ISA_FLAGS -mavx2 -mbmi2 -mpopcnt)
        string(JOIN " " OLC_MLDSA_REQUIRED_FLAGS ${OLC_MLDSA_ISA_FLAGS})
        set(CMAKE_REQUIRED_FLAGS "${OLC_MLDSA_REQUIRED_FLAGS}")
        check_cxx_source_compiles([[
            #if !defined(__x86_64__) || !defined(__AVX2__) || !defined(__BMI2__) || !defined(__POPCNT__)
            #error "OLC_MLDSA_SIMD requires x86-64 AVX2, BMI2 and POPCNT"
            #endif
            int main() { return 0; }
        ]] OLC_MLDSA_X86_TARGET_OK)
        unset(CMAKE_REQUIRED_FLAGS)
        if(NOT OLC_MLDSA_X86_TARGET_OK)
            message(FATAL_ERROR "OLC_MLDSA_SIMD requires compiler support for -mavx2 -mbmi2 -mpopcnt")
        endif()
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        check_cxx_source_compiles([[
            #if !defined(__AARCH64EL__) || !defined(__ARM_NEON)
            #error "OLC_MLDSA_SIMD requires little-endian AArch64 NEON"
            #endif
            int main() { return 0; }
        ]] OLC_MLDSA_AARCH64_TARGET_OK)
        if(NOT OLC_MLDSA_AARCH64_TARGET_OK)
            message(FATAL_ERROR "OLC_MLDSA_SIMD requires little-endian AArch64 NEON target macros")
        endif()
    else()
        message(FATAL_ERROR "OLC_MLDSA_SIMD requires AArch64 or x86-64")
    endif()
endif()
function(olc_mldsa_target target)
    if(OLC_MLDSA_SIMD)
        target_compile_definitions(${target} PRIVATE OLC_MLDSA_SIMD)
        if(OLC_MLDSA_ISA_FLAGS)
            target_compile_options(${target} PRIVATE ${OLC_MLDSA_ISA_FLAGS})
        endif()
    endif()
endfunction()
add_executable(test_mldsa ../mldsa_tests.cpp ../pqkey_tests.cpp ${PQ_SOURCES})
target_compile_definitions(test_mldsa PRIVATE MLDSA_STANDALONE_TEST)
olc_mldsa_target(test_mldsa)
target_include_directories(test_mldsa PRIVATE ${OLC_SRC} ${Boost_INCLUDE_DIRS})
target_link_libraries(test_mldsa PRIVATE PkgConfig::SODIUM Threads::Threads Boost::filesystem)
if(WIN32)
    target_compile_definitions(test_mldsa PRIVATE WIN32)
    target_link_libraries(test_mldsa PRIVATE advapi32)
    add_executable(test_pqcredentials ../pqcredentials_win_tests.cpp ${PQ_SOURCES})
    target_compile_definitions(test_pqcredentials PRIVATE WIN32 PQ_CREDENTIAL_CRYPTO_TEST)
    olc_mldsa_target(test_pqcredentials)
    if(MSVC)
        target_compile_options(test_pqcredentials PRIVATE /UNDEBUG)
    else()
        target_compile_options(test_pqcredentials PRIVATE -UNDEBUG)
    endif()
    target_include_directories(test_pqcredentials PRIVATE ${OLC_SRC} ${Boost_INCLUDE_DIRS})
    target_link_libraries(test_pqcredentials PRIVATE PkgConfig::SODIUM Threads::Threads Boost::filesystem advapi32)
    if(MINGW)
        target_compile_definitions(test_pqcredentials PRIVATE PQ_CREDENTIAL_FAULT_TEST)
        target_link_options(test_pqcredentials PRIVATE
            -Wl,--wrap=__imp_WriteFile -Wl,--wrap=__imp_FlushFileBuffers -Wl,--wrap=__imp_MoveFileExW)
    endif()
endif()

enable_testing()
add_test(NAME mldsa44 COMMAND test_mldsa)
if(WIN32)
    add_test(NAME pqcredentials COMMAND test_pqcredentials)
endif()

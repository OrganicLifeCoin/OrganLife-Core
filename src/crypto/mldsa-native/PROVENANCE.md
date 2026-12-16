# mldsa-native

Unmodified portable C and optional arithmetic backends from
[mldsa-native v2.1.0](https://github.com/pq-code-package/mldsa-native/releases/tag/v2.1.0),
commit `c9999d77599a9f0f0281ad745ad59a83f177b22c`.

Files retain their upstream paths after removing the leading `mldsa/`.
`LICENSE` is copied from the repository root. Native arithmetic for
AArch64 and x86-64 is included along with `mldsa_native_asm.S`. Test RNGs,
tools and native Keccak backends are excluded. Integration configuration
lives in `../mldsa44_config.h`.

Portable arithmetic is the default. For a CPU-specific build use
`--enable-mldsa-simd` or `-DOLC_MLDSA_SIMD=ON` for the standalone CMake tests.
Target little-endian AArch64 NEON or x86-64 AVX2, BMI2 and POPCNT. Pass the
same target flags to C, C++ and the assembler preprocessor (for example
`CPPFLAGS="-mavx2 -mbmi2 -mpopcnt"` with Autotools on compatible x86-64).
There is no runtime CPU selection. Use portable builds for distribution.

Only ML-DSA-44 is compiled, using the serial portable FIPS 202 implementation.
The existing libsodium dependency supplies OS-backed randomness and zeroization;
the existing OrganicLifeCoin secure allocator owns the wrapper's secret keys.
No downloads occur when building.

Wallet and consensus integration enables the upstream key generation consistency test. Upstream's formal
verification has a specific scope and does not constitute an audit of this
integration. See the pinned
[SOUNDNESS.md](https://github.com/pq-code-package/mldsa-native/blob/v2.1.0/SOUNDNESS.md).

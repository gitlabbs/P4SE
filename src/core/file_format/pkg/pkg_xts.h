// SPDX-FileCopyrightText: Copyright 2027 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <wmmintrin.h>

namespace Core::Pkg {

/// AES-128-XTS decryption with the processor's AES instructions. The crypto library is built
/// without assembly on Windows, and its plain C code made loading from a PKG slow.
class XtsDecryptor {
public:
    __attribute__((target("aes"))) XtsDecryptor(const std::uint8_t* data_key,
                                                const std::uint8_t* tweak_key) {
        std::array<__m128i, 11> forward;
        Expand(data_key, forward);
        // The decryption schedule is the encryption one, reversed and mixed.
        decrypt[0] = forward[10];
        for (int i = 1; i < 10; ++i) {
            decrypt[i] = _mm_aesimc_si128(forward[10 - i]);
        }
        decrypt[10] = forward[0];
        Expand(tweak_key, tweak);
    }

    /// Decrypts one sector in place. `size` must be a multiple of 16 bytes.
    __attribute__((target("aes"))) void DecryptSector(std::uint64_t sector, std::uint8_t* data,
                                                      std::size_t size) const {
        __m128i t = _mm_xor_si128(_mm_set_epi64x(0, static_cast<long long>(sector)), tweak[0]);
        for (int i = 1; i < 10; ++i) {
            t = _mm_aesenc_si128(t, tweak[i]);
        }
        t = _mm_aesenclast_si128(t, tweak[10]);

        // Eight blocks at a time keeps the AES unit's pipeline full.
        constexpr std::size_t Lanes = 8;
        std::size_t offset = 0;
        for (; offset + Lanes * 16 <= size; offset += Lanes * 16) {
            __m128i block[Lanes];
            __m128i mask[Lanes];
            auto* p = reinterpret_cast<__m128i*>(data + offset);
            for (std::size_t n = 0; n < Lanes; ++n) {
                mask[n] = t;
                t = Double(t);
                block[n] = _mm_xor_si128(_mm_xor_si128(_mm_loadu_si128(p + n), mask[n]),
                                         decrypt[0]);
            }
            for (int i = 1; i < 10; ++i) {
                for (std::size_t n = 0; n < Lanes; ++n) {
                    block[n] = _mm_aesdec_si128(block[n], decrypt[i]);
                }
            }
            for (std::size_t n = 0; n < Lanes; ++n) {
                block[n] = _mm_aesdeclast_si128(block[n], decrypt[10]);
                _mm_storeu_si128(p + n, _mm_xor_si128(block[n], mask[n]));
            }
        }
        for (; offset + 16 <= size; offset += 16) {
            auto* p = reinterpret_cast<__m128i*>(data + offset);
            __m128i block = _mm_xor_si128(_mm_xor_si128(_mm_loadu_si128(p), t), decrypt[0]);
            for (int i = 1; i < 10; ++i) {
                block = _mm_aesdec_si128(block, decrypt[i]);
            }
            block = _mm_aesdeclast_si128(block, decrypt[10]);
            _mm_storeu_si128(p, _mm_xor_si128(block, t));
            t = Double(t);
        }
    }

private:
    /// Multiplication by x in GF(2^128), as XTS defines it.
    static __m128i Double(__m128i value) {
        const __m128i carry =
            _mm_and_si128(_mm_shuffle_epi32(_mm_srai_epi32(value, 31), 0x13),
                          _mm_set_epi32(0, 1, 0, 0x87));
        return _mm_xor_si128(_mm_add_epi64(value, value), carry);
    }

    template <int Rcon>
    __attribute__((target("aes"))) static __m128i NextKey(__m128i key) {
        const __m128i word = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(key, Rcon), 0xff);
        key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
        key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
        key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
        return _mm_xor_si128(key, word);
    }

    __attribute__((target("aes"))) static void Expand(const std::uint8_t* key,
                                                      std::array<__m128i, 11>& rounds) {
        rounds[0] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
        rounds[1] = NextKey<0x01>(rounds[0]);
        rounds[2] = NextKey<0x02>(rounds[1]);
        rounds[3] = NextKey<0x04>(rounds[2]);
        rounds[4] = NextKey<0x08>(rounds[3]);
        rounds[5] = NextKey<0x10>(rounds[4]);
        rounds[6] = NextKey<0x20>(rounds[5]);
        rounds[7] = NextKey<0x40>(rounds[6]);
        rounds[8] = NextKey<0x80>(rounds[7]);
        rounds[9] = NextKey<0x1b>(rounds[8]);
        rounds[10] = NextKey<0x36>(rounds[9]);
    }

    std::array<__m128i, 11> decrypt;
    std::array<__m128i, 11> tweak;
};

} // namespace Core::Pkg

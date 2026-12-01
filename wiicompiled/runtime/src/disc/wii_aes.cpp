#include "wii_aes.h"

#include <cryptopp/aes.h>

#include <cstring>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define DISC_AES_X86 1
#include <immintrin.h>
#include <wmmintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define DISC_AES_TARGET
#define DISC_AES_INLINE __forceinline
#else
#include <cpuid.h>
#define DISC_AES_TARGET __attribute__((target("aes,sse2")))
#define DISC_AES_INLINE inline __attribute__((always_inline))
// The same loop VEX-encoded: legacy SSE instructions run several times slower while the caller (the game's AVX2
// code) leaves the upper vector state dirty.
#define DISC_AES_VEX_TARGET __attribute__((target("aes,avx")))
#endif
#endif

namespace DiscImage::Aes {

struct CbcDecryptor::Software {
    CryptoPP::AES::Decryption decryption;
};

namespace {

#if defined(DISC_AES_X86)
bool DetectAesNi() {
#if defined(_MSC_VER) && !defined(__clang__)
    int regs[4] = {};
    __cpuid(regs, 1);
    return (regs[2] & (1 << 25)) != 0;
#else
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        return false;
    }
    return (ecx & bit_AES) != 0;
#endif
}

#if defined(DISC_AES_VEX_TARGET)
bool DetectAvx() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx");
}
#endif

DISC_AES_TARGET __m128i ExpandStep(__m128i key, __m128i assist) {
    assist = _mm_shuffle_epi32(assist, 0xFF);
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    return _mm_xor_si128(key, assist);
}

DISC_AES_TARGET void ExpandDecryptionKeys(const uint8_t key[16], uint8_t out[11 * 16]) {
    __m128i enc[11];
    enc[0] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
    enc[1] = ExpandStep(enc[0], _mm_aeskeygenassist_si128(enc[0], 0x01));
    enc[2] = ExpandStep(enc[1], _mm_aeskeygenassist_si128(enc[1], 0x02));
    enc[3] = ExpandStep(enc[2], _mm_aeskeygenassist_si128(enc[2], 0x04));
    enc[4] = ExpandStep(enc[3], _mm_aeskeygenassist_si128(enc[3], 0x08));
    enc[5] = ExpandStep(enc[4], _mm_aeskeygenassist_si128(enc[4], 0x10));
    enc[6] = ExpandStep(enc[5], _mm_aeskeygenassist_si128(enc[5], 0x20));
    enc[7] = ExpandStep(enc[6], _mm_aeskeygenassist_si128(enc[6], 0x40));
    enc[8] = ExpandStep(enc[7], _mm_aeskeygenassist_si128(enc[7], 0x80));
    enc[9] = ExpandStep(enc[8], _mm_aeskeygenassist_si128(enc[8], 0x1B));
    enc[10] = ExpandStep(enc[9], _mm_aeskeygenassist_si128(enc[9], 0x36));
    __m128i* dec = reinterpret_cast<__m128i*>(out);
    _mm_store_si128(dec + 0, enc[10]);
    for (int i = 1; i < 10; ++i) {
        _mm_store_si128(dec + i, _mm_aesimc_si128(enc[10 - i]));
    }
    _mm_store_si128(dec + 10, enc[0]);
}

// CBC decryption is independent per block given the ciphertext, so eight blocks go through the AES units at once.
DISC_AES_TARGET DISC_AES_INLINE void DecryptCbcBlocks(const uint8_t* roundKeys, const uint8_t iv[16], const uint8_t* src,
                                                      uint8_t* dst, size_t length) {
    const __m128i* rk = reinterpret_cast<const __m128i*>(roundKeys);
    __m128i k[11];
    for (int i = 0; i < 11; ++i) {
        k[i] = _mm_load_si128(rk + i);
    }
    __m128i prev = _mm_loadu_si128(reinterpret_cast<const __m128i*>(iv));
    size_t blocks = length / 16;
    const __m128i* in = reinterpret_cast<const __m128i*>(src);
    __m128i* out = reinterpret_cast<__m128i*>(dst);
    while (blocks >= 8) {
        __m128i c[8], x[8];
        for (int i = 0; i < 8; ++i) {
            c[i] = _mm_loadu_si128(in + i);
            x[i] = _mm_xor_si128(c[i], k[0]);
        }
        for (int r = 1; r < 10; ++r) {
            for (int i = 0; i < 8; ++i) {
                x[i] = _mm_aesdec_si128(x[i], k[r]);
            }
        }
        for (int i = 0; i < 8; ++i) {
            x[i] = _mm_aesdeclast_si128(x[i], k[10]);
        }
        _mm_storeu_si128(out + 0, _mm_xor_si128(x[0], prev));
        for (int i = 1; i < 8; ++i) {
            _mm_storeu_si128(out + i, _mm_xor_si128(x[i], c[i - 1]));
        }
        prev = c[7];
        in += 8;
        out += 8;
        blocks -= 8;
    }
    while (blocks > 0) {
        const __m128i c = _mm_loadu_si128(in);
        __m128i x = _mm_xor_si128(c, k[0]);
        for (int r = 1; r < 10; ++r) {
            x = _mm_aesdec_si128(x, k[r]);
        }
        x = _mm_aesdeclast_si128(x, k[10]);
        _mm_storeu_si128(out, _mm_xor_si128(x, prev));
        prev = c;
        ++in;
        ++out;
        --blocks;
    }
}

DISC_AES_TARGET void DecryptCbcNi(const uint8_t* roundKeys, const uint8_t iv[16], const uint8_t* src, uint8_t* dst,
                                  size_t length) {
    DecryptCbcBlocks(roundKeys, iv, src, dst, length);
}

#if defined(DISC_AES_VEX_TARGET)
DISC_AES_VEX_TARGET void DecryptCbcNiVex(const uint8_t* roundKeys, const uint8_t iv[16], const uint8_t* src,
                                         uint8_t* dst, size_t length) {
    DecryptCbcBlocks(roundKeys, iv, src, dst, length);
}
#endif
#endif

}  // namespace

bool HardwareAccelerated() {
#if defined(DISC_AES_X86)
    static const bool available = DetectAesNi();
    return available;
#else
    return false;
#endif
}

CbcDecryptor::CbcDecryptor(const uint8_t key[16]) {
#if defined(DISC_AES_X86)
    if (HardwareAccelerated()) {
        ExpandDecryptionKeys(key, m_roundKeys);
        m_hardware = true;
        return;
    }
#endif
    m_software = std::make_unique<Software>();
    m_software->decryption.SetKey(key, 16);
}

CbcDecryptor::~CbcDecryptor() = default;

void CbcDecryptor::Decrypt(const uint8_t iv[16], const uint8_t* src, uint8_t* dst, size_t length) const {
#if defined(DISC_AES_X86)
    if (m_hardware) {
#if defined(DISC_AES_VEX_TARGET)
        static const bool vex = DetectAvx();
        if (vex) {
            DecryptCbcNiVex(m_roundKeys, iv, src, dst, length);
            return;
        }
#endif
        DecryptCbcNi(m_roundKeys, iv, src, dst, length);
        return;
    }
#endif
    uint8_t prev[16];
    uint8_t cipher[16];
    std::memcpy(prev, iv, 16);
    for (size_t offset = 0; offset < length; offset += 16) {
        std::memcpy(cipher, src + offset, 16);
        m_software->decryption.ProcessAndXorBlock(cipher, prev, dst + offset);
        std::memcpy(prev, cipher, 16);
    }
}

void DecryptCbc(const uint8_t key[16], const uint8_t iv[16], const uint8_t* src, uint8_t* dst, size_t length) {
    CbcDecryptor(key).Decrypt(iv, src, dst, length);
}

}  // namespace DiscImage::Aes

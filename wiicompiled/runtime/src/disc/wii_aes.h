#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace DiscImage::Aes {

// True when this CPU decrypts with AES-NI; otherwise a portable table implementation (Crypto++) runs.
bool HardwareAccelerated();

// AES-128-CBC decryption with one key, many IVs (a Wii partition: one title key, an IV per cluster).
class CbcDecryptor {
public:
    explicit CbcDecryptor(const uint8_t key[16]);
    ~CbcDecryptor();
    CbcDecryptor(const CbcDecryptor&) = delete;
    CbcDecryptor& operator=(const CbcDecryptor&) = delete;

    // `length` is a multiple of 16; src and dst may be the same buffer.
    void Decrypt(const uint8_t iv[16], const uint8_t* src, uint8_t* dst, size_t length) const;

private:
    alignas(16) uint8_t m_roundKeys[11 * 16] = {};
    bool m_hardware = false;
    struct Software;
    std::unique_ptr<Software> m_software;
};

// One-shot AES-128-CBC decryption (title keys).
void DecryptCbc(const uint8_t key[16], const uint8_t iv[16], const uint8_t* src, uint8_t* dst, size_t length);

}  // namespace DiscImage::Aes

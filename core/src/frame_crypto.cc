#include "castcore/frame_crypto.h"
#include "castcore/logger.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <cstring>
#include <limits>

namespace castcore {

FrameCrypto::FrameCrypto(const std::array<uint8_t, 16>& aes_key,
                         const std::array<uint8_t, 16>& cast_iv_mask)
    : aes_key_(aes_key), cast_iv_mask_(cast_iv_mask) {}

FrameCrypto::~FrameCrypto() {
  OPENSSL_cleanse(aes_key_.data(), aes_key_.size());
  OPENSSL_cleanse(cast_iv_mask_.data(), cast_iv_mask_.size());
}

bool FrameCrypto::Crypt(uint32_t frame_id, const uint8_t* in, size_t in_len,
                        uint8_t* out) const {
  if (in_len == 0) return true;  // nothing to transform
  if (!in || !out) return false;
  if (in_len > static_cast<size_t>(std::numeric_limits<int>::max())) {
    LOG_ERROR << "FrameCrypto::Crypt payload exceeds INT_MAX";
    return false;
  }

  std::array<uint8_t, 16> aes_nonce{};
  // Cast Streaming AES nonce calculation: frame_id lower 32 bits at offset 8 (big-endian)
  aes_nonce[8] = static_cast<uint8_t>((frame_id >> 24) & 0xFF);
  aes_nonce[9] = static_cast<uint8_t>((frame_id >> 16) & 0xFF);
  aes_nonce[10] = static_cast<uint8_t>((frame_id >> 8) & 0xFF);
  aes_nonce[11] = static_cast<uint8_t>(frame_id & 0xFF);

  for (size_t i = 0; i < 16; ++i) {
    aes_nonce[i] ^= cast_iv_mask_[i];
  }

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  bool ok = false;
  if (!ctx) {
    LOG_ERROR << "FrameCrypto::Crypt failed to allocate EVP_CIPHER_CTX";
  } else {
    int out_len = 0;
    int final_len = 0;
    // EVP_EncryptFinal_ex writes at most one block and AES-CTR with padding
    // disabled never emits one at all, so its few bytes go to a scratch buffer:
    // out is exactly in_len bytes and must not be written past its end if the
    // cipher is ever changed to a padded block mode.
    uint8_t final_buf[EVP_MAX_BLOCK_LENGTH] = {};
    ok = EVP_EncryptInit_ex(ctx, EVP_aes_128_ctr(), nullptr, aes_key_.data(),
                            aes_nonce.data()) == 1 &&
         EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
         EVP_EncryptUpdate(ctx, out, &out_len, in, static_cast<int>(in_len)) == 1 &&
         EVP_EncryptFinal_ex(ctx, final_buf, &final_len) == 1 && final_len == 0;
    if (!ok) {
      LOG_ERROR << "FrameCrypto::Crypt AES-CTR failure for frame " << frame_id;
    }
    OPENSSL_cleanse(final_buf, sizeof(final_buf));
    EVP_CIPHER_CTX_free(ctx);
  }

  // Every path, including the failed allocation above, leaves no nonce material
  // on the stack.
  OPENSSL_cleanse(aes_nonce.data(), aes_nonce.size());
  return ok;
}

bool FrameCrypto::Encrypt(uint32_t frame_id, const uint8_t* in, size_t in_len,
                          uint8_t* out) const {
  return Crypt(frame_id, in, in_len, out);
}

bool FrameCrypto::Decrypt(uint32_t frame_id, const uint8_t* in, size_t in_len,
                          uint8_t* out) const {
  return Crypt(frame_id, in, in_len, out);
}

std::vector<uint8_t> FrameCrypto::Encrypt(uint32_t frame_id,
                                          const std::vector<uint8_t>& plain_data) const {
  std::vector<uint8_t> result(plain_data.size());
  if (!Encrypt(frame_id, plain_data.data(), plain_data.size(), result.data())) {
    // Hard error: an empty buffer is not media, so nothing can be sent.
    result.clear();
  }
  return result;
}

std::vector<uint8_t> FrameCrypto::Decrypt(uint32_t frame_id,
                                          const std::vector<uint8_t>& cipher_data) const {
  std::vector<uint8_t> result(cipher_data.size());
  if (!Decrypt(frame_id, cipher_data.data(), cipher_data.size(), result.data())) {
    result.clear();
  }
  return result;
}

}  // namespace castcore

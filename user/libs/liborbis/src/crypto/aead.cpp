module erebus.orbis;

import std;
import erebus.base;
import erebus.crypto;
import erebus.libc;
import :crypto;
import :format;

namespace orbis {
namespace {
using SealFn = bool (*)(VolumeKeyView, std::span<const std::byte, 24>, std::span<const std::byte>,
                        std::span<std::byte>, std::span<std::byte, 16>) noexcept;
using VerifyFn = bool (*)(VolumeKeyView, std::span<const std::byte, 24>, std::span<const std::byte>,
                          std::span<const std::byte>, std::span<const std::byte, 16>) noexcept;
using OpenFn = bool (*)(VolumeKeyView, std::span<const std::byte, 24>, std::span<const std::byte>,
                        std::span<std::byte>, std::span<const std::byte, 16>) noexcept;

struct EncAlgoSpec {
  EncAlgo algo;
  std::string_view name;
  std::string_view alias;
  bool encrypted;
  SealFn seal_fn;
  VerifyFn verify_fn;
  OpenFn open_fn;
};

bool seal_aes_gcm_siv(VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                      std::span<const std::byte> aad, std::span<std::byte> data,
                      std::span<std::byte, 16> tag_out) noexcept {
  ulib::crypto::aes256_gcm_siv::seal_in_place(key, nonce24.first<12>(), aad, data, tag_out);
  return true;
}

bool verify_aes_gcm_siv(VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                        std::span<const std::byte> aad, std::span<const std::byte> ct,
                        std::span<const std::byte, 16> tag) noexcept {
  return ulib::crypto::aes256_gcm_siv::verify_tag(key, nonce24.first<12>(), aad, ct, tag);
}

bool open_aes_gcm_siv(VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                      std::span<const std::byte> aad, std::span<std::byte> data,
                      std::span<const std::byte, 16> tag) noexcept {
  return ulib::crypto::aes256_gcm_siv::open_in_place(key, nonce24.first<12>(), aad, data, tag);
}

bool seal_xchacha20(VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                    std::span<const std::byte> aad, std::span<std::byte> data,
                    std::span<std::byte, 16> tag_out) noexcept {
  ulib::crypto::xchacha20_poly1305::seal_in_place(key, nonce24, aad, data, tag_out);
  return true;
}

bool verify_xchacha20(VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                      std::span<const std::byte> aad, std::span<const std::byte> ct,
                      std::span<const std::byte, 16> tag) noexcept {
  return ulib::crypto::xchacha20_poly1305::verify_tag(key, nonce24, aad, ct, tag);
}

bool open_xchacha20(VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                    std::span<const std::byte> aad, std::span<std::byte> data,
                    std::span<const std::byte, 16> tag) noexcept {
  return ulib::crypto::xchacha20_poly1305::open_in_place(key, nonce24, aad, data, tag);
}

// Single point of change for adding new Orbis AEAD ciphers.
constexpr std::array<EncAlgoSpec, 3> ENC_ALGO_SPECS = {{
    {EncAlgo::None, "none", {}, false, nullptr, nullptr, nullptr},
    {EncAlgo::Aes256GcmSiv, "aes-256-gcm-siv", "aes-gcm-siv", true, seal_aes_gcm_siv,
     verify_aes_gcm_siv, open_aes_gcm_siv},
    {EncAlgo::XChaCha20Poly1305, "xchacha20-poly1305", "xchacha20", true, seal_xchacha20,
     verify_xchacha20, open_xchacha20},
}};

[[nodiscard]] constexpr const EncAlgoSpec* find_enc_spec(EncAlgo algo) noexcept {
  for (const auto& spec : ENC_ALGO_SPECS) {
    if (spec.algo == algo) {
      return &spec;
    }
  }

  return nullptr;
}
}  // namespace

bool is_encrypted_enc_algo(EncAlgo algo) noexcept {
  const auto* spec = find_enc_spec(algo);
  return spec != nullptr && spec->encrypted;
}

bool is_supported_enc_algo(EncAlgo algo) noexcept { return find_enc_spec(algo) != nullptr; }

std::string_view enc_algo_name(EncAlgo algo) noexcept {
  const auto* spec = find_enc_spec(algo);
  return spec != nullptr ? spec->name : "unknown";
}

std::optional<EncAlgo> parse_enc_algo(std::string_view s) noexcept {
  for (const auto& spec : ENC_ALGO_SPECS) {
    if (spec.name == s || (!spec.alias.empty() && spec.alias == s)) {
      return spec.algo;
    }
  }

  return std::nullopt;
}

bool aead_seal_in_place(EncAlgo algo, VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                        std::span<const std::byte> aad, std::span<std::byte> data,
                        std::span<std::byte, 16> tag_out) noexcept {
  const auto* spec = find_enc_spec(algo);
  if (spec == nullptr || spec->seal_fn == nullptr) {
    return false;
  }

  return spec->seal_fn(key, nonce24, aad, data, tag_out);
}

bool aead_verify_tag(EncAlgo algo, VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                     std::span<const std::byte> aad, std::span<const std::byte> ct,
                     std::span<const std::byte, 16> tag) noexcept {
  const auto* spec = find_enc_spec(algo);
  if (spec == nullptr || spec->verify_fn == nullptr) {
    return false;
  }

  return spec->verify_fn(key, nonce24, aad, ct, tag);
}

bool aead_open_in_place(EncAlgo algo, VolumeKeyView key, std::span<const std::byte, 24> nonce24,
                        std::span<const std::byte> aad, std::span<std::byte> data,
                        std::span<const std::byte, 16> tag) noexcept {
  const auto* spec = find_enc_spec(algo);
  if (spec == nullptr || spec->open_fn == nullptr) {
    ulib::crypto::secure_zero(data);
    return false;
  }

  return spec->open_fn(key, nonce24, aad, data, tag);
}

std::array<std::byte, 28> build_smk_wrap_aad(const Uuid& uuid, std::uint32_t version,
                                             std::uint32_t key_epoch,
                                             std::uint32_t kek_epoch) noexcept {
  std::array<std::byte, 28> aad{};
  std::memcpy(aad.data(), uuid.data(), uuid.size());

  auto view = std::span{aad};
  ulib::endian::store_le32(view.subspan(16).first<4>(), version);
  ulib::endian::store_le32(view.subspan(20).first<4>(), key_epoch);
  ulib::endian::store_le32(view.subspan(24).first<4>(), kek_epoch);
  return aad;
}

VolumeKey derive_inode_key(const VolumeKey& smk, const Uuid& uuid, std::uint32_t key_epoch,
                           std::uint64_t ino) noexcept {
  // Bind SMK, volume UUID, inode ID, and key epoch for cross-volume/epoch domain separation.
  std::array<std::byte,
             VOLUME_KEY_BYTES + sizeof(Uuid) + sizeof(std::uint64_t) + sizeof(std::uint32_t)>
      mat{};
  std::memcpy(mat.data(), smk.data(), smk.size());
  std::memcpy(mat.data() + VOLUME_KEY_BYTES, uuid.data(), uuid.size());

  auto view = std::span{mat};
  ulib::endian::store_le64(view.subspan(VOLUME_KEY_BYTES + sizeof(Uuid)).first<8>(), ino);
  ulib::endian::store_le32(view.subspan(VOLUME_KEY_BYTES + sizeof(Uuid) + 8).first<4>(), key_epoch);

  VolumeKey out =
      ulib::crypto::Blake3::hash_derive_key<VOLUME_KEY_BYTES>("orbis v1 inode-key", mat);
  ulib::crypto::secure_zero(mat);
  return out;
}

ulib::crypto::xchacha20_poly1305::Nonce derive_extent_nonce(const Uuid& uuid,
                                                            std::uint32_t key_epoch,
                                                            std::uint64_t ino,
                                                            std::uint64_t logical_offset,
                                                            std::uint64_t ext_gen) noexcept {
  // Deterministic 192-bit nonce from monotonic ext_gen; rollback preserves next_extent_gen so
  // nonces are never reused (AES-GCM-SIV uses the leading 12 bytes, XChaCha20 uses all 24).
  std::array<std::byte, sizeof(Uuid) + 3 * sizeof(std::uint64_t) + sizeof(std::uint32_t)> mat{};
  std::memcpy(mat.data(), uuid.data(), uuid.size());

  auto view = std::span{mat};
  ulib::endian::store_le64(view.subspan(16).first<8>(), ino);
  ulib::endian::store_le64(view.subspan(24).first<8>(), logical_offset);
  ulib::endian::store_le64(view.subspan(32).first<8>(), ext_gen);
  ulib::endian::store_le32(view.subspan(40).first<4>(), key_epoch);
  return ulib::crypto::Blake3::hash_derive_key<24>("orbis v1 extent-nonce", mat);
}

std::array<std::byte, 58> build_extent_aad(const Uuid& uuid, std::uint32_t key_epoch,
                                           std::uint64_t ino, std::uint64_t logical_offset,
                                           const ExtentPtr& ext, ValFlags flags) noexcept {
  std::array<std::byte, 58> aad{};
  std::memcpy(aad.data(), uuid.data(), uuid.size());

  auto view = std::span{aad};
  ulib::endian::store_le64(view.subspan(16).first<8>(), ino);
  ulib::endian::store_le64(view.subspan(24).first<8>(), logical_offset);
  ulib::endian::store_le64(view.subspan(32).first<8>(), ext.generation);
  ulib::endian::store_le64(view.subspan(40).first<8>(), ext.logical_len);
  ulib::endian::store_le32(view.subspan(48).first<4>(), ext.physical_len);
  ulib::endian::store_le32(view.subspan(52).first<4>(), key_epoch);
  aad[56] = static_cast<std::byte>(ext.codec_and_crypto);
  aad[57] = static_cast<std::byte>(flags);
  return aad;
}
}  // namespace orbis
export module erebus.orbis:crypto;

import std;
export import erebus.crypto;
export import :format;

export namespace orbis {
[[nodiscard]] bool is_encrypted_enc_algo(EncAlgo algo) noexcept;

[[nodiscard]] bool is_supported_enc_algo(EncAlgo algo) noexcept;

[[nodiscard]] std::string_view enc_algo_name(EncAlgo algo) noexcept;

[[nodiscard]] std::optional<EncAlgo> parse_enc_algo(std::string_view s) noexcept;

[[nodiscard]] bool aead_seal_in_place(EncAlgo algo, VolumeKeyView key,
                                      std::span<const std::byte, 24> nonce24,
                                      std::span<const std::byte> aad, std::span<std::byte> data,
                                      std::span<std::byte, 16> tag_out) noexcept;

[[nodiscard]] bool aead_verify_tag(EncAlgo algo, VolumeKeyView key,
                                   std::span<const std::byte, 24> nonce24,
                                   std::span<const std::byte> aad, std::span<const std::byte> ct,
                                   std::span<const std::byte, 16> tag) noexcept;

[[nodiscard]] bool aead_open_in_place(EncAlgo algo, VolumeKeyView key,
                                      std::span<const std::byte, 24> nonce24,
                                      std::span<const std::byte> aad, std::span<std::byte> data,
                                      std::span<const std::byte, 16> tag) noexcept;

[[nodiscard]] std::array<std::byte, 28> build_smk_wrap_aad(const Uuid& uuid, std::uint32_t version,
                                                           std::uint32_t key_epoch,
                                                           std::uint32_t kek_epoch) noexcept;

[[nodiscard]] VolumeKey derive_inode_key(const VolumeKey& smk, const Uuid& uuid,
                                         std::uint32_t key_epoch, std::uint64_t ino) noexcept;

[[nodiscard]] ulib::crypto::xchacha20_poly1305::Nonce derive_extent_nonce(
    const Uuid& uuid, std::uint32_t key_epoch, std::uint64_t ino, std::uint64_t logical_offset,
    std::uint64_t ext_gen) noexcept;

[[nodiscard]] std::array<std::byte, 58> build_extent_aad(const Uuid& uuid, std::uint32_t key_epoch,
                                                         std::uint64_t ino,
                                                         std::uint64_t logical_offset,
                                                         const ExtentPtr& ext,
                                                         ValFlags flags) noexcept;
}  // namespace orbis
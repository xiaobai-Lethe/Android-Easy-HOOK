#include "wid2_verifier.hpp"

#include <sodium.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace white_fw {
namespace {

// Embedded Ed25519 public key from D:\PROJECT\ZUI-WHITE-FRAMEWORK\idverify\cpp\generated\public_key.h
inline constexpr uint8_t kPublicKey[32] = {
    0x75, 0x6a, 0x0c, 0xf2, 0xf0, 0x7d, 0xdb, 0xae,
    0xfb, 0x87, 0x5b, 0x17, 0xdb, 0x2f, 0x06, 0x66,
    0x83, 0xc4, 0xc5, 0x55, 0xa1, 0x68, 0x5f, 0xf5,
    0x19, 0xf1, 0xd3, 0xc3, 0xb5, 0x02, 0x31, 0x8d,
};

inline constexpr uint8_t kPublicKeyId[16] = {
    0xcb, 0xe2, 0x7f, 0xfa, 0xb4, 0x1b, 0x7e, 0x86,
    0xf7, 0x90, 0x12, 0x14, 0x54, 0x65, 0xbc, 0xcf,
};

constexpr char kSerialPath[] = "/sys/devices/soc0/serial_number";
constexpr uint8_t kMagic[] = {'W', 'I', 'D', '2'};
constexpr uint8_t kHashDomain[] = "WHITE-ID/WID2/SERIAL/V1";

constexpr std::size_t kMaxIdentifierSize = 256;
constexpr std::size_t kHeaderSize = 64;
constexpr std::size_t kRecordSize = crypto_hash_sha256_BYTES;
constexpr std::size_t kSignatureSize = crypto_sign_BYTES;
constexpr std::size_t kSaltSize = 16;
constexpr std::size_t kKeyIdSize = 16;
constexpr uint32_t kMaxRecords = 1024;
constexpr std::size_t kMinAllowlistSize = kHeaderSize + kRecordSize + kSignatureSize;
constexpr std::size_t kMaxAllowlistSize = kHeaderSize + kMaxRecords * kRecordSize + kSignatureSize;

constexpr std::size_t kVersionOffset = 4;
constexpr std::size_t kHeaderSizeOffset = 6;
constexpr std::size_t kFlagsOffset = 8;
constexpr std::size_t kRecordCountOffset = 12;
constexpr std::size_t kRecordSizeOffset = 16;
constexpr std::size_t kHashAlgorithmOffset = 18;
constexpr std::size_t kSignatureAlgorithmOffset = 20;
constexpr std::size_t kSaltSizeOffset = 22;
constexpr std::size_t kSaltOffset = 24;
constexpr std::size_t kKeyIdOffset = 40;
constexpr std::size_t kReservedOffset = 56;

bool IsAsciiWhitespace(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' ||
           value == '\v' || value == '\f';
}

ssize_t ReadRetrying(int fd, void* buffer, std::size_t size) noexcept {
    ssize_t result = -1;
    do {
        result = read(fd, buffer, size);
    } while (result < 0 && errno == EINTR);
    return result;
}

uint16_t ReadLe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
}

uint32_t ReadLe32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

bool IsAllZero(const uint8_t* p, std::size_t len) noexcept {
    uint8_t agg = 0;
    for (std::size_t i = 0; i < len; ++i) agg |= p[i];
    return agg == 0;
}

bool ReadRegularFileBytes(const char* path,
                          std::size_t min_size,
                          std::size_t max_size,
                          std::vector<uint8_t>& out) noexcept {
    out.clear();
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;

    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < static_cast<off_t>(min_size) ||
        st.st_size > static_cast<off_t>(max_size)) {
        close(fd);
        return false;
    }

    const std::size_t file_size = static_cast<std::size_t>(st.st_size);
    out.resize(file_size);
    std::size_t total = 0;
    while (total < file_size) {
        const ssize_t n = ReadRetrying(fd, out.data() + total, file_size - total);
        if (n <= 0) {
            close(fd);
            sodium_memzero(out.data(), out.size());
            out.clear();
            return false;
        }
        total += static_cast<std::size_t>(n);
    }
    close(fd);
    return true;
}

}  // namespace

bool InitCrypto() noexcept {
    static bool ok = (sodium_init() >= 0);
    return ok;
}

bool ReadSerialFromPath(const char* path, std::string& out_serial) noexcept {
    out_serial.clear();
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;

    char raw[kMaxIdentifierSize + 1] = {};
    std::size_t total = 0;
    while (total < kMaxIdentifierSize) {
        const ssize_t n = ReadRetrying(fd, raw + total, kMaxIdentifierSize - total);
        if (n < 0) {
            close(fd);
            return false;
        }
        if (n == 0) break;
        total += static_cast<std::size_t>(n);
    }
    close(fd);

    if (total == 0 || std::memchr(raw, '\0', total) != nullptr) {
        return false;
    }

    std::size_t begin = 0;
    std::size_t end = total;
    while (begin < end && IsAsciiWhitespace(raw[begin])) ++begin;
    while (end > begin && IsAsciiWhitespace(raw[end - 1])) --end;

    const std::size_t len = end - begin;
    if (len == 0 || len > kMaxIdentifierSize) return false;
    for (std::size_t i = begin; i < end; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x21 || c > 0x7e) return false;
    }

    out_serial.assign(raw + begin, len);
    sodium_memzero(raw, sizeof(raw));
    return true;
}

bool ReadDeviceSerial(std::string& out_serial) noexcept {
    if (ReadSerialFromPath(kSerialPath, out_serial)) {
        return true;
    }
    // Untrusted app sandboxes (e.g., IME apps) may get EACCES on vendor_sysfs_soc.
    // Fallback to the daemon-verified tmpfs mirror; WID2 Ed25519 + SHA-256 verification
    // still runs in-process against the embedded public key.
    if (errno == EACCES || errno == EPERM) {
        return ReadSerialFromPath(kStagedSerialPath, out_serial);
    }
    return false;
}

AuthResult VerifyWid2Buffer(const uint8_t* data,
                            std::size_t size,
                            std::string_view serial,
                            std::string_view source_label) noexcept {
    AuthResult res;
    res.source = std::string(source_label);
    res.serial = std::string(serial);

    if (!InitCrypto()) {
        res.code = 26;
        res.detail = "crypto_unavailable";
        return res;
    }
    if (serial.empty()) {
        res.code = 22;
        res.detail = "serial_invalid";
        return res;
    }
    if (data == nullptr || size < kMinAllowlistSize || size > kMaxAllowlistSize) {
        res.code = 24;
        res.detail = "wid2_size_invalid";
        return res;
    }

    if (std::memcmp(data, kMagic, sizeof(kMagic)) != 0 ||
        ReadLe16(data + kVersionOffset) != 2 ||
        ReadLe16(data + kHeaderSizeOffset) != kHeaderSize ||
        ReadLe32(data + kFlagsOffset) != 0 ||
        ReadLe16(data + kRecordSizeOffset) != kRecordSize ||
        ReadLe16(data + kHashAlgorithmOffset) != 1 ||
        ReadLe16(data + kSignatureAlgorithmOffset) != 1 ||
        ReadLe16(data + kSaltSizeOffset) != kSaltSize ||
        IsAllZero(data + kSaltOffset, kSaltSize) ||
        !IsAllZero(data + kReservedOffset, 8)) {
        res.code = 24;
        res.detail = "wid2_header_invalid";
        return res;
    }

    const uint32_t record_count = ReadLe32(data + kRecordCountOffset);
    if (record_count == 0 || record_count > kMaxRecords) {
        res.code = 24;
        res.detail = "wid2_record_count_invalid";
        return res;
    }

    const std::size_t payload_size = kHeaderSize + static_cast<std::size_t>(record_count) * kRecordSize;
    if (payload_size + kSignatureSize != size) {
        res.code = 24;
        res.detail = "wid2_payload_size_mismatch";
        return res;
    }

    if (sodium_memcmp(data + kKeyIdOffset, kPublicKeyId, kKeyIdSize) != 0) {
        res.code = 24;
        res.detail = "wid2_key_id_mismatch";
        return res;
    }

    const uint8_t* signature = data + payload_size;
    if (crypto_sign_verify_detached(signature, data, static_cast<unsigned long long>(payload_size),
                                    kPublicKey) != 0) {
        res.code = 24;
        res.detail = "wid2_signature_invalid";
        return res;
    }

    const uint8_t* records = data + kHeaderSize;
    for (uint32_t i = 1; i < record_count; ++i) {
        if (std::memcmp(records + (i - 1) * kRecordSize, records + i * kRecordSize, kRecordSize) >= 0) {
            res.code = 24;
            res.detail = "wid2_records_not_canonical";
            return res;
        }
    }

    uint8_t device_hash[crypto_hash_sha256_BYTES] = {};
    crypto_hash_sha256_state state = {};
    if (crypto_hash_sha256_init(&state) != 0 ||
        crypto_hash_sha256_update(&state, kHashDomain, sizeof(kHashDomain) - 1) != 0 ||
        crypto_hash_sha256_update(&state, data + kSaltOffset, kSaltSize) != 0 ||
        crypto_hash_sha256_update(&state, reinterpret_cast<const uint8_t*>(serial.data()),
                                  serial.size()) != 0 ||
        crypto_hash_sha256_final(&state, device_hash) != 0) {
        sodium_memzero(&state, sizeof(state));
        sodium_memzero(device_hash, sizeof(device_hash));
        res.code = 26;
        res.detail = "sha256_failed";
        return res;
    }
    sodium_memzero(&state, sizeof(state));

    bool matched = false;
    for (uint32_t i = 0; i < record_count; ++i) {
        matched |= (sodium_memcmp(records + i * kRecordSize, device_hash, sizeof(device_hash)) == 0);
    }
    sodium_memzero(device_hash, sizeof(device_hash));

    if (matched) {
        res.authorized = true;
        res.code = 0;
        res.detail = "authorized";
    } else {
        res.authorized = false;
        res.code = 25;
        res.detail = "device_not_in_allowlist";
    }
    return res;
}

AuthResult VerifyDeviceAuthorization() noexcept {
    AuthResult res;
    res.source = "none";
    if (!InitCrypto()) {
        res.code = 26;
        res.detail = "crypto_unavailable";
        return res;
    }

    std::string serial;
    if (!ReadDeviceSerial(serial)) {
        res.code = 21;
        res.detail = "serial_unavailable";
        return res;
    }
    res.serial = serial;

    std::vector<uint8_t> buf;
    // Priority 1: manually imported ID package under /data/easyhook/id/dont_crack
    if (ReadRegularFileBytes(kImportedIdPath, kMinAllowlistSize, kMaxAllowlistSize, buf)) {
        AuthResult r = VerifyWid2Buffer(buf.data(), buf.size(), serial, "imported");
        sodium_memzero(buf.data(), buf.size());
        if (r.authorized) return r;
        res = r;
    }

    // Priority 1b: SELinux-readable tmpfs mirror staged by white_hookd for sandboxed apps
    if (ReadRegularFileBytes(kStagedIdPath, kMinAllowlistSize, kMaxAllowlistSize, buf)) {
        AuthResult r = VerifyWid2Buffer(buf.data(), buf.size(), serial, "imported");
        sodium_memzero(buf.data(), buf.size());
        if (r.authorized) return r;
        if (res.source == "none") res = r;
    }

    // Priority 2: ROM partition fallback /my_manifest/dont_crack
    if (ReadRegularFileBytes(kFallbackIdPath, kMinAllowlistSize, kMaxAllowlistSize, buf)) {
        AuthResult r = VerifyWid2Buffer(buf.data(), buf.size(), serial, "manifest");
        sodium_memzero(buf.data(), buf.size());
        if (r.authorized) return r;
        if (res.source == "none") res = r;
    }

    if (res.source == "none") {
        res.code = 23;
        res.detail = "allowlist_missing";
    }
    return res;
}

bool VerifyEd25519Detached(const uint8_t* data,
                           std::size_t size,
                           const uint8_t sig[64]) noexcept {
    if (!InitCrypto() || data == nullptr || sig == nullptr) return false;
    return crypto_sign_verify_detached(sig, data, static_cast<unsigned long long>(size),
                                       kPublicKey) == 0;
}

std::string ComputeSha256Hex(const uint8_t* data, std::size_t size) noexcept {
    if (!InitCrypto()) return {};
    uint8_t digest[crypto_hash_sha256_BYTES] = {};
    crypto_hash_sha256(digest, data, static_cast<unsigned long long>(size));
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(sizeof(digest) * 2);
    for (std::size_t i = 0; i < sizeof(digest); ++i) {
        out[i * 2] = kHex[(digest[i] >> 4U) & 0x0fU];
        out[i * 2 + 1] = kHex[digest[i] & 0x0fU];
    }
    return out;
}

}  // namespace white_fw

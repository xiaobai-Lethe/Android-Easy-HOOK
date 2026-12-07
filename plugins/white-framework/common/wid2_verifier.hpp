#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace white_fw {

inline constexpr const char* kDataRoot = "/data/easyhook";
inline constexpr const char* kConfigPath = "/data/easyhook/config.json";
inline constexpr const char* kImportedIdPath = "/data/easyhook/id/dont_crack";
inline constexpr const char* kFallbackIdPath = "/my_manifest/dont_crack";
inline constexpr const char* kPatchesDir = "/data/easyhook/patches";
inline constexpr const char* kRuntimeDir = "/data/easyhook/runtime";
inline constexpr const char* kRuntimeStatusPath = "/data/easyhook/runtime/status.json";
inline constexpr const char* kRuntimeTargetsDir = "/data/easyhook/runtime/targets";
inline constexpr const char* kStageLibRoot = "/mnt/eh_lib";
inline constexpr const char* kStagedIdPath = "/mnt/eh_lib/id/dont_crack";
inline constexpr const char* kStagedSerialPath = "/mnt/eh_lib/id/verified_serial";
inline constexpr const char* kStagedTargetsDir = "/mnt/eh_lib/targets";
inline constexpr const char* kStagedFrameworkSoPath = "/mnt/eh_lib/libwhite_hook.so";
inline constexpr const char* kFrameworkSoPath = "/system_ext/lib64/libwhite_hook.so";
inline constexpr int kBootGraceSeconds = 300;

struct AuthResult {
    bool authorized = false;
    int code = 0;
    std::string source;   // "imported", "manifest", or "none"
    std::string serial;   // normalized /sys/devices/soc0/serial_number
    std::string detail;
};

bool InitCrypto() noexcept;

/** Reads and normalizes /sys/devices/soc0/serial_number. */
bool ReadDeviceSerial(std::string& out_serial) noexcept;

/**
 * Verifies a raw WID2 `dont_crack` binary buffer against embedded Ed25519 public key
 * and [serial] (if non-empty).
 */
AuthResult VerifyWid2Buffer(const uint8_t* data,
                            std::size_t size,
                            std::string_view serial,
                            std::string_view source_label) noexcept;

/**
 * Checks device authorization with strict priority:
 *   1) /data/easyhook/id/dont_crack (manually imported via Advanced Settings ZIP)
 *   2) /my_manifest/dont_crack (ROM partition fallback)
 */
AuthResult VerifyDeviceAuthorization() noexcept;

/** Verifies a 64-byte detached Ed25519 signature using the embedded White ID public key. */
bool VerifyEd25519Detached(const uint8_t* data,
                           std::size_t size,
                           const uint8_t sig[64]) noexcept;

/** Computes lowercase 64-char SHA-256 hex digest of [data]. */
std::string ComputeSha256Hex(const uint8_t* data, std::size_t size) noexcept;

}  // namespace white_fw

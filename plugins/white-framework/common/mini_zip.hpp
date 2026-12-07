#pragma once

#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace white_fw {

/**
 * Lightweight, safe in-memory ZIP reader backed by Android's standard libz.so.
 * Supports Store (0) and Deflate (8), rejects path traversal and zip bombs.
 */
class MiniZipReader {
  public:
    static constexpr std::size_t kMaxEntryBytes = 16U * 1024U * 1024U;
    static constexpr std::size_t kMaxEntries = 128U;

    bool Parse(const std::vector<uint8_t>& zip_bytes,
               std::map<std::string, std::vector<uint8_t>>& out_entries,
               std::string& out_error) const {
        out_entries.clear();
        if (zip_bytes.size() < 22) {
            out_error = "zip_too_small";
            return false;
        }

        // Locate End of Central Directory (0x06054b50) scanning backwards (max 64KB comment).
        const std::size_t max_scan = std::min<std::size_t>(zip_bytes.size(), 65557);
        std::size_t eocd = std::string::npos;
        for (std::size_t back = 22; back <= max_scan; ++back) {
            const std::size_t i = zip_bytes.size() - back;
            if (ReadLe32(zip_bytes.data() + i) == 0x06054b50U) {
                eocd = i;
                break;
            }
        }
        if (eocd == std::string::npos) {
            out_error = "zip_eocd_not_found";
            return false;
        }

        const uint16_t entry_count = ReadLe16(zip_bytes.data() + eocd + 10);
        const uint32_t cd_size = ReadLe32(zip_bytes.data() + eocd + 12);
        const uint32_t cd_offset = ReadLe32(zip_bytes.data() + eocd + 16);
        if (entry_count > kMaxEntries ||
            static_cast<std::size_t>(cd_offset) + cd_size > zip_bytes.size()) {
            out_error = "zip_central_dir_invalid";
            return false;
        }

        std::size_t pos = cd_offset;
        for (uint16_t idx = 0; idx < entry_count; ++idx) {
            if (pos + 46 > zip_bytes.size() ||
                ReadLe32(zip_bytes.data() + pos) != 0x02014b50U) {
                out_error = "zip_cd_header_corrupt";
                return false;
            }
            const uint16_t method = ReadLe16(zip_bytes.data() + pos + 10);
            const uint32_t comp_size = ReadLe32(zip_bytes.data() + pos + 20);
            const uint32_t uncomp_size = ReadLe32(zip_bytes.data() + pos + 24);
            const uint16_t name_len = ReadLe16(zip_bytes.data() + pos + 28);
            const uint16_t extra_len = ReadLe16(zip_bytes.data() + pos + 30);
            const uint16_t comment_len = ReadLe16(zip_bytes.data() + pos + 32);
            const uint32_t local_off = ReadLe32(zip_bytes.data() + pos + 42);

            if (pos + 46 + name_len + extra_len + comment_len > zip_bytes.size()) {
                out_error = "zip_cd_truncated";
                return false;
            }

            std::string name(reinterpret_cast<const char*>(zip_bytes.data() + pos + 46), name_len);
            pos += 46 + name_len + extra_len + comment_len;

            if (name.empty() || name.back() == '/') continue;
            if (!IsSafeEntryPath(name)) {
                out_error = "zip_unsafe_path:" + name;
                return false;
            }
            if (uncomp_size > kMaxEntryBytes || comp_size > kMaxEntryBytes) {
                out_error = "zip_entry_too_large:" + name;
                return false;
            }
            if (static_cast<std::size_t>(local_off) + 30 > zip_bytes.size() ||
                ReadLe32(zip_bytes.data() + local_off) != 0x04034b50U) {
                out_error = "zip_local_header_corrupt";
                return false;
            }
            const uint16_t l_name_len = ReadLe16(zip_bytes.data() + local_off + 26);
            const uint16_t l_extra_len = ReadLe16(zip_bytes.data() + local_off + 28);
            const std::size_t data_off = static_cast<std::size_t>(local_off) + 30 + l_name_len + l_extra_len;
            if (data_off + comp_size > zip_bytes.size()) {
                out_error = "zip_data_truncated:" + name;
                return false;
            }

            std::vector<uint8_t> content(uncomp_size);
            if (method == 0) {
                if (comp_size != uncomp_size) {
                    out_error = "zip_store_size_mismatch";
                    return false;
                }
                if (uncomp_size > 0) {
                    std::memcpy(content.data(), zip_bytes.data() + data_off, uncomp_size);
                }
            } else if (method == 8) {
                z_stream zs {};
                zs.next_in = const_cast<Bytef*>(zip_bytes.data() + data_off);
                zs.avail_in = comp_size;
                zs.next_out = content.data();
                zs.avail_out = uncomp_size;
                if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                    out_error = "zip_inflate_init_failed";
                    return false;
                }
                const int ret = inflate(&zs, Z_FINISH);
                const uLong out_total = zs.total_out;
                inflateEnd(&zs);
                if (ret != Z_STREAM_END || out_total != uncomp_size) {
                    out_error = "zip_inflate_failed:" + name;
                    return false;
                }
            } else {
                out_error = "zip_unsupported_method";
                return false;
            }

            out_entries[std::move(name)] = std::move(content);
        }
        return true;
    }

  private:
    static uint16_t ReadLe16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
    }
    static uint32_t ReadLe32(const uint8_t* p) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
               (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
    }
    static bool IsSafeEntryPath(const std::string& p) {
        if (p.empty() || p[0] == '/' || p[0] == '\\') return false;
        if (p.find("..") != std::string::npos || p.find('\\') != std::string::npos) return false;
        return true;
    }
};

}  // namespace white_fw

R"WEBEMB(// WebEmb on-disk format, shared by the bundler and the runtime.
//
//   [ ELF runtime ][ pad to 4096 ][ ROMFS ][ META (64 KiB,BLOCK) ]
#pragma once
#include <cstddef>
#include <cstdint>

namespace webemb {

inline constexpr std::size_t META_SIZE  = 65536;
inline constexpr std::size_t MAGIC_LEN  = 12;
inline constexpr char        META_MAGIC[MAGIC_LEN + 1] = "HALANOSIBLEE";    // sorry for using my name as magic for current versions.
inline constexpr std::uint32_t META_VERSION = 1;
inline constexpr std::size_t CRC_OFFSET = 4;   // offset of MetaHeader::crc32

enum Flags : std::uint32_t {
    FLAG_BORDERLESS = 1u << 0,
    FLAG_RESIZABLE  = 1u << 1,
    FLAG_DEVTOOLS   = 1u << 2,
};

#pragma pack(push, 1)
// META block: MetaHeader, then strings in this order (no terminators):
// title, author, company, version, url, svg. Zero padding, then the magic.
struct MetaHeader {
    std::uint32_t version;       // META_VERSION
    std::uint32_t crc32;         // CRC32 of bytes [0, META_SIZE - MAGIC_LEN), this field zeroed
    std::uint32_t flags;
    std::uint32_t width;
    std::uint32_t height;
    std::uint64_t romfs_offset;  // absolute file offset
    std::uint64_t romfs_size;
    std::uint32_t title_len;
    std::uint32_t author_len;
    std::uint32_t company_len;
    std::uint32_t version_len;
    std::uint32_t url_len;
    std::uint32_t svg_len;
};

// ROMFS: RomHeader, path strings, RomEntry index (sorted by path, bytewise),
// then file data, each file 16-byte aligned. All offsets are relative to ROMFS start.
struct RomHeader {
    char          magic[8];      // "WEBROMFS"
    std::uint32_t version;       // 1
    std::uint32_t count;
    std::uint64_t index_off;
    std::uint64_t total_size;
};
struct RomEntry {
    std::uint32_t path_off;
    std::uint32_t path_len;
    std::uint64_t data_off;
    std::uint64_t size;
};
#pragma pack(pop)

static_assert(sizeof(RomEntry) == 24);

inline constexpr std::size_t META_PAYLOAD_MAX = META_SIZE - MAGIC_LEN - sizeof(MetaHeader);

namespace detail {
struct CrcTable {
    std::uint32_t t[256];
    constexpr CrcTable() : t() {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
    }
};
inline constexpr CrcTable crc_table{};
inline std::uint32_t crc_update(std::uint32_t c, const std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) c = crc_table.t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
}  // namespace detail

// CRC of a full META block, skipping the crc32 field and the trailing magic.
inline std::uint32_t meta_crc(const std::uint8_t* blk) {
    static const std::uint8_t zero[4] = {0, 0, 0, 0};
    std::uint32_t c = 0xFFFFFFFFu;
    c = detail::crc_update(c, blk, CRC_OFFSET);
    c = detail::crc_update(c, zero, 4);
    c = detail::crc_update(c, blk + CRC_OFFSET + 4, META_SIZE - MAGIC_LEN - CRC_OFFSET - 4);
    return c ^ 0xFFFFFFFFu;
}

}
)WEBEMB"
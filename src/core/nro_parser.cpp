#define _FILE_OFFSET_BITS 64
#if !defined(_WIN32) && !defined(__SWITCH__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "kaiupdater/nro_parser.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>

#if (defined(__unix__) || defined(__APPLE__)) && !defined(__SWITCH__)
#include <sys/types.h>
#endif

namespace kaiupdater {

namespace {

constexpr std::uint32_t kNroMagic = 0x304F524Eu;     // "NRO0"
constexpr std::uint32_t kMod0Magic = 0x30444F4Du;    // "MOD0"
constexpr std::uint32_t kOun0Magic = 0x304E554Fu;    // "OUN0"
constexpr std::uint32_t kLny2Magic = 0x32594E4Cu;    // "LNY2"
constexpr std::uint32_t kAsetMagic = 0x54455341u;    // "ASET"

constexpr std::size_t kNroHeaderMinSize = 0x80;
constexpr std::size_t kMod0HeaderSize = 0x1C;
constexpr std::size_t kMod0ExtensionSize = 0x0C;
constexpr int kMod0MaxExtensions = 8;
constexpr std::size_t kMod0ScanSize = kMod0HeaderSize + kMod0MaxExtensions * kMod0ExtensionSize;
constexpr std::size_t kCoalescedPrefixSize = kNroHeaderMinSize + kMod0ScanSize;
constexpr std::size_t kAsetHeaderSize = 0x38;
constexpr std::size_t kNacpMinSize = 0x4000;
constexpr std::size_t kNacpDisplayVersionOffset = 0x3060;
constexpr std::size_t kNacpDisplayVersionSize = 0x10;

std::uint32_t read_le32(std::span<const std::uint8_t> buf, std::size_t off) {
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1]) << 8) |
           (static_cast<std::uint32_t>(buf[off + 2]) << 16) |
           (static_cast<std::uint32_t>(buf[off + 3]) << 24);
}

std::uint64_t read_le64(std::span<const std::uint8_t> buf, std::size_t off) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(buf[off + static_cast<std::size_t>(i)]) << (i * 8);
    }
    return v;
}

std::string_view read_cstr_view(std::span<const std::uint8_t> buf, std::size_t off, std::size_t max_len) {
    if (off >= buf.size()) {
        return {};
    }
    const std::size_t avail = std::min(max_len, buf.size() - off);
    std::size_t len = 0;
    while (len < avail && buf[off + len] != 0) {
        ++len;
    }
    while (len > 0 && (buf[off + len - 1] == ' ' || buf[off + len - 1] == '\t' ||
                       buf[off + len - 1] == '\r' || buf[off + len - 1] == '\n')) {
        --len;
    }
    return std::string_view(reinterpret_cast<const char*>(buf.data() + off), len);
}

bool validate_nro_segments(std::span<const std::uint8_t> hdr, std::uint32_t nro_size) {
    for (int i = 0; i < 3; ++i) {
        const std::size_t seg_off = 0x20u + static_cast<std::size_t>(i) * 8u;
        const std::uint32_t file_off = read_le32(hdr, seg_off);
        const std::uint32_t size = read_le32(hdr, seg_off + 4u);
        if (size > 0) {
            if (file_off > nro_size || size > nro_size - file_off) {
                return false;
            }
        }
    }
    return true;
}

bool is_plausible_mod0_extension_magic(std::uint32_t magic) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const auto ch = (magic >> shift) & 0xFFu;
        if (!(ch >= 'A' && ch <= 'Z') && !(ch >= '0' && ch <= '9')) {
            return false;
        }
    }
    return true;
}

bool parse_mod0_span(std::span<const std::uint8_t> mod0, NroMetadata& meta) {
    if (mod0.size() < kMod0HeaderSize || read_le32(mod0, 0) != kMod0Magic) {
        return false;
    }
    for (int i = 0; i < kMod0MaxExtensions; ++i) {
        const std::size_t off = kMod0HeaderSize + static_cast<std::size_t>(i) * kMod0ExtensionSize;
        if (off + kMod0ExtensionSize > mod0.size()) {
            break;
        }
        const std::uint32_t magic = read_le32(mod0, off);
        if (magic == kOun0Magic) {
            const std::uint32_t plat = read_le32(mod0, off + 4);
            const std::uint32_t ver = read_le32(mod0, off + 8);
            if (ver >= 1 && ver <= 16 && (plat == 1 || plat == 2)) {
                meta.platform = plat == 1 ? NroPlatformTarget::Switch1 : NroPlatformTarget::Switch2;
                meta.oun0_version = ver;
            }
        } else if (magic == kLny2Magic) {
            meta.abi_revision = read_le32(mod0, off + 4);
        } else if (!is_plausible_mod0_extension_magic(magic)) {
            break;
        }
    }
    return true;
}

bool ranges_overlap(std::uint64_t a_off, std::uint64_t a_sz,
                    std::uint64_t b_off, std::uint64_t b_sz) {
    if (a_sz == 0 || b_sz == 0) return false;
    return a_off < b_off + b_sz && b_off < a_off + a_sz;
}

bool validate_aset_sections(std::span<const std::uint8_t> aset_hdr,
                            std::uint64_t aset_avail,
                            std::uint64_t& icon_off,
                            std::uint64_t& icon_sz,
                            std::uint64_t& nacp_off,
                            std::uint64_t& nacp_sz) {
    icon_off = read_le64(aset_hdr, 8);
    icon_sz = read_le64(aset_hdr, 16);
    nacp_off = read_le64(aset_hdr, 24);
    nacp_sz = read_le64(aset_hdr, 32);
    const std::uint64_t romfs_off = read_le64(aset_hdr, 40);
    const std::uint64_t romfs_sz = read_le64(aset_hdr, 48);

    auto valid_range = [aset_avail](std::uint64_t off, std::uint64_t sz) -> bool {
        if (sz == 0) return true;
        return off >= kAsetHeaderSize && off <= aset_avail && sz <= aset_avail - off;
    };

    if (!valid_range(icon_off, icon_sz) ||
        !valid_range(nacp_off, nacp_sz) ||
        !valid_range(romfs_off, romfs_sz)) {
        return false;
    }
    if (nacp_sz != 0 && nacp_sz != kNacpMinSize) {
        return false;
    }
    if (ranges_overlap(icon_off, icon_sz, nacp_off, nacp_sz) ||
        ranges_overlap(icon_off, icon_sz, romfs_off, romfs_sz) ||
        ranges_overlap(nacp_off, nacp_sz, romfs_off, romfs_sz)) {
        return false;
    }
    return true;
}

void assign_string_view(std::string& out, std::string_view value) {
    out.resize(value.size());
    if (!value.empty()) {
        std::memcpy(out.data(), value.data(), value.size());
    }
}

void normalize_nacp_identity_into(std::string_view raw, std::string& normalized) {
    const auto trim_char = [](unsigned char ch) { return ch <= 0x20 || ch == 0x7F; };
    while (!raw.empty() && trim_char(raw.front())) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && trim_char(raw.back())) {
        raw.remove_suffix(1);
    }

    normalized.clear();
    normalized.resize(raw.size());
    char* out = normalized.data();
    std::size_t out_len = 0;
    bool pending_space = false;
    for (char ch : raw) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            pending_space = true;
            continue;
        }
        if (pending_space && out_len != 0) {
            out[out_len++] = ' ';
        }
        pending_space = false;
        out[out_len++] = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    }
    normalized.resize(out_len);
}

void parse_nacp_fields(std::span<const std::uint8_t> nacp, NroMetadata& meta) {
    for (std::size_t i = 0; i < 16; ++i) {
        const std::size_t entry_off = i * 0x300u;
        if (nacp[entry_off] == 0 && nacp[entry_off + 0x200u] == 0) {
            continue;
        }
        const std::string_view name = read_cstr_view(nacp, entry_off, 0x200u);
        const std::string_view author = read_cstr_view(nacp, entry_off + 0x200u, 0x100u);
        if (!name.empty() || !author.empty()) {
            meta.nacp_lang_slot = static_cast<int>(i);
            assign_string_view(meta.title, name);
            assign_string_view(meta.author, author);
            normalize_nacp_identity_into(name, meta.normalized_title);
            normalize_nacp_identity_into(author, meta.normalized_author);
            break;
        }
    }
    assign_string_view(meta.display_version,
                       read_cstr_view(nacp, kNacpDisplayVersionOffset, kNacpDisplayVersionSize));
    meta.valid_nacp = true;
}

bool seek_file_u64(std::FILE* fp, std::uint64_t offset, std::uint64_t file_size) {
#if defined(_WIN32)
    using FileOffset = std::int64_t;
    if (offset > file_size ||
        offset > static_cast<std::uint64_t>(std::numeric_limits<FileOffset>::max())) {
        return false;
    }
    return ::_fseeki64(fp, static_cast<FileOffset>(offset), SEEK_SET) == 0;
#elif defined(__SWITCH__)
    static_assert(sizeof(long) >= 8, "Switch 2 LP64 requires 64-bit long for std::fseek");
    if (offset > file_size ||
        offset > static_cast<std::uint64_t>(std::numeric_limits<long>::max())) {
        return false;
    }
    return std::fseek(fp, static_cast<long>(offset), SEEK_SET) == 0;
#else
    static_assert(sizeof(off_t) >= 8, "64-bit off_t required");
    if (offset > file_size ||
        offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        return false;
    }
    return ::fseeko(fp, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

void set_error(NroMetadata& meta, NroParseErrorCode code, const char* message) {
    meta.error_code = code;
    meta.error = message;
}

template <typename ReadSpan>
void parse_nro(ReadSpan read_span, NroMetadata& meta) {
    using enum NroParseErrorCode;

    if (meta.file_size < kNroHeaderMinSize) {
        return set_error(meta, TooSmall, "File smaller than NRO header");
    }
    const auto hdr_read = read_span(0, kNroHeaderMinSize);
    if (!hdr_read.has_value()) {
        return set_error(meta, ReadFailed, "Failed reading NRO header");
    }
    const std::span<const std::uint8_t> hdr = *hdr_read;

    const std::uint32_t nro_size = read_le32(hdr, 0x18);
    if (read_le32(hdr, 0x10) != kNroMagic) {
        return set_error(meta, MissingNroMagic, "Missing NRO0 magic");
    }
    if (nro_size < kNroHeaderMinSize || nro_size > meta.file_size) {
        return set_error(meta, InvalidNroSize, "Invalid NRO0 size");
    }
    if (!validate_nro_segments(hdr, nro_size)) {
        return set_error(meta, InvalidSegmentBounds, "Invalid NRO0 segment bounds");
    }

    const std::uint32_t mod_offset = read_le32(hdr, 4);
    if (mod_offset != 0) {
        if (mod_offset >= nro_size || nro_size - mod_offset < kMod0HeaderSize) {
            return set_error(meta, InvalidMod0Offset, "Invalid MOD0 offset");
        }
        const auto mod_size = std::min<std::size_t>(kMod0ScanSize, nro_size - mod_offset);
        const auto mod_read = read_span(mod_offset, mod_size);
        if (!mod_read.has_value()) {
            return set_error(meta, ReadFailed, "Failed reading MOD0 header");
        }
        if (!parse_mod0_span(*mod_read, meta)) {
            return set_error(meta, InvalidMod0Header, "Invalid MOD0 header");
        }
    }

    meta.valid_nro = true;
    meta.nro_size = nro_size;

    const std::uint64_t aset_size = meta.file_size - nro_size;
    if (aset_size == 0) {
        return;
    }
    if (aset_size < kAsetHeaderSize) {
        return set_error(meta, InvalidAsetHeader, "Invalid ASET header");
    }
    const auto aset_read = read_span(nro_size, kAsetHeaderSize);
    if (!aset_read.has_value()) {
        return set_error(meta, ReadFailed, "Failed reading ASET header");
    }
    const std::span<const std::uint8_t> aset = *aset_read;
    if (read_le32(aset, 0) != kAsetMagic || read_le32(aset, 4) != 0) {
        return set_error(meta, InvalidAsetHeader, "Invalid ASET header");
    }

    std::uint64_t icon_off = 0, icon_sz = 0, nacp_off = 0, nacp_sz = 0;
    if (!validate_aset_sections(aset, aset_size, icon_off, icon_sz, nacp_off, nacp_sz)) {
        return set_error(meta, InvalidAsetRanges, "Invalid ASET section ranges");
    }

    meta.valid_aset = true;
    if (icon_sz > 0) {
        meta.icon_offset = nro_size + icon_off;
        meta.icon_size = icon_sz;
    }
    if (nacp_sz != 0) {
        const auto nacp = read_span(nro_size + nacp_off, kNacpMinSize);
        if (!nacp.has_value()) {
            return set_error(meta, InvalidNacpRead, "Failed reading NACP data");
        }
        parse_nacp_fields(*nacp, meta);
    }
}

} // namespace

const char* nro_parse_error_code_string(NroParseErrorCode code) {
    using enum NroParseErrorCode;
    switch (code) {
        case None: return "none";
        case StatFailed: return "stat_failed";
        case OpenFailed: return "open_failed";
        case ReadFailed: return "read_failed";
        case TooSmall: return "too_small";
        case MissingNroMagic: return "missing_nro_magic";
        case InvalidNroSize: return "invalid_nro_size";
        case InvalidSegmentBounds: return "invalid_segment_bounds";
        case InvalidMod0Offset: return "invalid_mod0_offset";
        case InvalidMod0Header: return "invalid_mod0_header";
        case InvalidAsetHeader: return "invalid_aset_header";
        case InvalidAsetRanges: return "invalid_aset_ranges";
        case InvalidNacpRead: return "invalid_nacp_read";
    }
    return "unknown";
}

std::string normalize_nacp_identity(std::string_view raw) {
    std::string normalized;
    normalize_nacp_identity_into(raw, normalized);
    return normalized;
}

NroMetadata parse_nro_memory(std::span<const std::uint8_t> bytes) {
    NroMetadata meta;
    meta.file_size = bytes.size();
    parse_nro([bytes](std::uint64_t offset, std::size_t size)
        -> std::optional<std::span<const std::uint8_t>> {
        if (offset > bytes.size() || size > bytes.size() - static_cast<std::size_t>(offset)) {
            return std::nullopt;
        }
        return bytes.subspan(static_cast<std::size_t>(offset), size);
    }, meta);
    return meta;
}

namespace {

struct NroFileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f != nullptr) {
            std::fclose(f);
        }
    }
};

// Spans are reused by the next read; parse_nro consumes each span before reading again.
class FileSpanReader {
public:
    FileSpanReader(std::FILE* fp, std::uint64_t file_size)
        : fp_(fp), file_size_(file_size) {}

    std::optional<std::span<const std::uint8_t>> read(std::uint64_t offset, std::size_t size) {
        if (offset > file_size_ || size > file_size_ - offset) {
            return std::nullopt;
        }
        if (size <= small_storage_.size()) {
            if (offset >= small_offset_ && offset - small_offset_ <= small_size_) {
                const std::uint64_t window_pos = offset - small_offset_;
                if (size <= small_size_ - window_pos) {
                    return std::span<const std::uint8_t>(small_storage_.data() + window_pos, size);
                }
            }
            return read_small(offset, size);
        }
        return read_large(offset, size);
    }

private:
    std::optional<std::span<const std::uint8_t>> read_small(std::uint64_t offset, std::size_t size) {
        const std::size_t read_size = offset == 0
            ? static_cast<std::size_t>(std::min<std::uint64_t>(file_size_, small_storage_.size()))
            : size;
        if (!seek_file_u64(fp_, offset, file_size_)) {
            return std::nullopt;
        }
        const std::size_t bytes_read = std::fread(small_storage_.data(), 1, read_size, fp_);
        if (bytes_read < size) {
            return std::nullopt;
        }
        small_offset_ = offset;
        small_size_ = bytes_read;
        return std::span<const std::uint8_t>(small_storage_.data(), size);
    }

    std::optional<std::span<const std::uint8_t>> read_large(std::uint64_t offset, std::size_t size) {
        large_storage_.resize(size);
        if (!seek_file_u64(fp_, offset, file_size_) ||
            std::fread(large_storage_.data(), 1, size, fp_) != size) {
            return std::nullopt;
        }
        return std::span<const std::uint8_t>(large_storage_.data(), size);
    }

    std::FILE* fp_;
    std::uint64_t file_size_;
    std::array<std::uint8_t, kCoalescedPrefixSize> small_storage_{};
    std::uint64_t small_offset_ = 0;
    std::uint64_t small_size_ = 0;
    std::vector<std::uint8_t> large_storage_;
};

} // namespace

NroMetadata parse_nro_file(const std::filesystem::path& path) {
    NroMetadata meta;
    std::error_code ec;
    const auto file_size = std::filesystem::file_size(path, ec);
    if (ec) {
        set_error(meta, NroParseErrorCode::StatFailed, "Unable to stat NRO file");
        return meta;
    }
    meta.file_size = file_size;

    const std::unique_ptr<std::FILE, NroFileCloser> fp(
        std::fopen(path.string().c_str(), "rb"));
    if (!fp) {
        set_error(meta, NroParseErrorCode::OpenFailed, "Unable to open NRO file");
        return meta;
    }

    FileSpanReader reader(fp.get(), file_size);
    parse_nro([&reader](std::uint64_t offset, std::size_t size) {
        return reader.read(offset, size);
    }, meta);
    return meta;
}

bool read_nro_icon_bytes(const std::filesystem::path& path,
                         const NroMetadata& meta,
                         std::vector<std::uint8_t>& out_jpeg,
                         std::size_t max_bytes) {
    out_jpeg.clear();
    if (!meta.valid_aset || meta.icon_size == 0 || meta.icon_size > max_bytes) {
        return false;
    }
    std::FILE* fp = std::fopen(path.string().c_str(), "rb");
    if (!fp) {
        return false;
    }
    if (!seek_file_u64(fp, meta.icon_offset, meta.file_size)) {
        std::fclose(fp);
        return false;
    }
    out_jpeg.resize(static_cast<std::size_t>(meta.icon_size));
    const std::size_t read_n = std::fread(out_jpeg.data(), 1, out_jpeg.size(), fp);
    std::fclose(fp);
    if (read_n != out_jpeg.size()) {
        out_jpeg.clear();
        return false;
    }
    return true;
}

} // namespace kaiupdater

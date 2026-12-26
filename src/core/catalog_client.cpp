#include "kaiupdater/catalog_client.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/repo_config.hpp"
#include "kaiupdater/sha256.hpp"
#include "yyjson.h"

#if defined(KAIUPDATER_HOST_EMBEDDED_CATALOG)
#include "catalog_json.h"
#else
extern "C" {
#include "catalog_json.h"
}
#endif

namespace kaiupdater {
namespace {

constexpr std::size_t kMaxCatalogBytes = 8u * 1024u * 1024u;
constexpr std::size_t kMaxCatalogMetaBytes = 4096;
constexpr std::uint64_t kMaxAssetBytes = 536870912;
constexpr std::string_view kGitHubPrefix = "https://github.com/";

bool digit(char ch) {
    return ch >= '0' && ch <= '9';
}

bool lower_alnum(char ch) {
    return digit(ch) || (ch >= 'a' && ch <= 'z');
}

bool ascii_alnum(char ch) {
    return lower_alnum(ch) || (ch >= 'A' && ch <= 'Z');
}

char ascii_lower(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

std::string lower_ascii(std::string_view text) {
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(), ascii_lower);
    return lower;
}

int decimal(std::string_view text) {
    int n = 0;
    for (char ch : text) {
        if (!digit(ch)) return -1;
        n = n * 10 + (ch - '0');
    }
    return n;
}

std::optional<std::uint64_t> utc_epoch(std::chrono::year_month_day date,
                                       int hour, int minute, int second) {
    using namespace std::chrono;
    if (!date.ok() || date.year() < year{1970} ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return std::nullopt;
    }
    return (sys_days{date}.time_since_epoch() + hours{hour} + minutes{minute} + seconds{second}).count();
}

bool leap_year(int year) {
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

int month_length(int year, int month) {
    constexpr int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return lengths[month - 1] + (month == 2 && leap_year(year) ? 1 : 0);
}

std::int64_t days_from_civil(int year, unsigned month, unsigned day) {
    year -= month <= 2 ? 1 : 0;
    const int era = year >= 0 ? year / 400 : (year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned mp = (month + 9) % 12;
    const unsigned doy = (153 * mp + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<std::int64_t>(era) * 146097 + doe - 719468;
}

std::size_t utf8_codepoints(std::string_view text) {
    std::size_t continuations = 0;
    std::size_t pos = 0;
    constexpr std::uint64_t high_bit_mask = 0x8080808080808080ULL;
    constexpr std::uint64_t second_bit_mask = 0x4040404040404040ULL;
    while (pos + sizeof(std::uint64_t) <= text.size()) {
        std::uint64_t chunk = 0;
        std::memcpy(&chunk, text.data() + pos, sizeof(chunk));
        continuations += std::popcount((chunk & high_bit_mask) & ~((chunk & second_bit_mask) << 1));
        pos += sizeof(chunk);
    }
    for (; pos < text.size(); ++pos) {
        continuations += (static_cast<unsigned char>(text[pos]) & 0xc0) == 0x80 ? 1 : 0;
    }
    return text.size() - continuations;
}

std::optional<std::uint64_t> timestamp_epoch(std::string_view text) {
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text[19] != 'Z') {
        return std::nullopt;
    }
    if (!digit(text[0]) || !digit(text[1]) || !digit(text[2]) || !digit(text[3]) ||
        !digit(text[5]) || !digit(text[6]) || !digit(text[8]) || !digit(text[9]) ||
        !digit(text[11]) || !digit(text[12]) || !digit(text[14]) || !digit(text[15]) ||
        !digit(text[17]) || !digit(text[18])) {
        return std::nullopt;
    }
    const int year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 +
                     (text[2] - '0') * 10 + (text[3] - '0');
    const int month = (text[5] - '0') * 10 + (text[6] - '0');
    const int day = (text[8] - '0') * 10 + (text[9] - '0');
    const int hour = (text[11] - '0') * 10 + (text[12] - '0');
    const int minute = (text[14] - '0') * 10 + (text[15] - '0');
    const int second = (text[17] - '0') * 10 + (text[18] - '0');
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > month_length(year, month) ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return std::nullopt;
    }
    const auto days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    return static_cast<std::uint64_t>(days) * 86400 + static_cast<std::uint64_t>(hour) * 3600 +
           static_cast<std::uint64_t>(minute) * 60 + static_cast<std::uint64_t>(second);
}

std::string_view json_string(yyjson_val* value) {
    if (!yyjson_is_str(value)) return {};
    return {yyjson_get_str(value), yyjson_get_len(value)};
}

bool sha256_valid(std::string_view text) {
    return text.size() == 64 && std::ranges::all_of(text, [](char ch) {
        return digit(ch) || (ch >= 'a' && ch <= 'f');
    });
}

bool control_char(char ch) {
    return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f;
}

bool path_segment(std::string_view text, std::size_t max_length) {
    return !text.empty() && text.size() <= max_length && ascii_alnum(text.front()) &&
           std::ranges::all_of(text, [](char ch) {
               return ascii_alnum(ch) || ch == '.' || ch == '_' || ch == '-';
           });
}

bool normalized_path(std::string_view path, std::size_t max_segment_length) {
    for (;;) {
        const auto slash = path.find('/');
        if (!path_segment(path.substr(0, slash), max_segment_length)) return false;
        if (slash == std::string_view::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

bool ascii_iequals(char a, char b) {
    return ascii_lower(a) == ascii_lower(b);
}

bool istarts_with(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), text.begin(), ascii_iequals);
}

bool iends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() &&
           std::equal(suffix.rbegin(), suffix.rend(), text.rbegin(), ascii_iequals);
}

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && istarts_with(a, b);
}

bool contains_forbidden_component_token(std::string_view filename) {
    for (std::size_t i = 0; i < filename.size(); ++i) {
        const auto rest = filename.substr(i);
        switch (ascii_lower(filename[i])) {
        case 'h':
            if (istarts_with(rest, "hbmenu.nro") || istarts_with(rest, "hbloader")) return true;
            break;
        case 'b':
            if (istarts_with(rest, "bootstrap.bin")) return true;
            break;
        case 'p':
            if (istarts_with(rest, "payload.bin")) return true;
            break;
        case 'f':
            if (istarts_with(rest, "ftpd-plugin")) return true;
            break;
        default:
            break;
        }
    }
    return false;
}

bool path_component_starts_with_any(std::string_view path,
                                    std::span<const std::string_view> component_prefixes) {
    for (std::size_t pos = 0; pos < path.size();) {
        for (const auto prefix : component_prefixes) {
            if (istarts_with(path.substr(pos), prefix)) return true;
        }
        const auto slash = path.find('/', pos);
        if (slash == std::string_view::npos) return false;
        pos = slash + 1;
    }
    return false;
}

bool eligible_component_fast(std::string_view path) {
    const auto slash = path.rfind('/');
    const auto filename = path.substr(slash == std::string_view::npos ? 0 : slash + 1);
    if (contains_forbidden_component_token(filename)) return false;
    const auto dot = filename.rfind('.');
    const auto stem_end = dot == std::string_view::npos ? filename.size() : dot;
    if (iends_with(filename.substr(0, stem_end), "-plugin")) return false;
    for (std::string_view suffix : {"-plugin", ".nso", ".kip", ".ovl", ".so", ".a"}) {
        if (iends_with(filename, suffix)) return false;
    }
    static constexpr std::string_view kProtectedDirectories[] = {
        "kaihen/lib/", "kaihen/plugins/", "atmosphere/contents/",
    };
    if (path_component_starts_with_any(path, kProtectedDirectories)) return false;
    return true;
}

bool eligible_repo_fast(std::string_view slug) {
    return is_valid_github_repo(slug) &&
           !iequals(slug, "ouncebrew/kaihen") && !iequals(slug, "ouncebrew/ounce-hbmenu") &&
           !iequals(slug, "ouncebrew/ounce-hbloader") && !iequals(slug, "thedavidweng/kaiupdater") &&
           eligible_component_fast(slug);
}

bool protected_normalized_path(std::string_view path) {
    static constexpr std::string_view kProtectedPrefixes[] = {
        "kaihen",
        "atmosphere",
        "bootloader",
        "hbmenu.nro",
        "switch/hbmenu.nro",
        "switch/kaihen",
        "switch/kaiupdater/kaiupdater.nro",
        "switch/tmp",
        "config/kaiupdater",
    };
    for (const auto prefix : kProtectedPrefixes) {
        if (iequals(path, prefix) ||
            (path.size() > prefix.size() && path[prefix.size()] == '/' &&
             istarts_with(path.substr(0, prefix.size()), prefix))) {
            return true;
        }
    }
    return false;
}

bool authorized_normalized_v1_nro_target(std::string_view path) {
    constexpr std::string_view prefix = "switch/";
    constexpr std::string_view suffix = ".nro";
    return path.size() > prefix.size() + suffix.size() && istarts_with(path, prefix) &&
           iends_with(path, suffix) && !protected_normalized_path(path);
}

bool valid_asset_url(std::string_view url) {
    if (!url.starts_with("https://")) return false;
    std::size_t slash = std::string_view::npos;
    std::size_t query = std::string_view::npos;
    for (std::size_t i = 8; i < url.size(); ++i) {
        const char ch = url[i];
        if (ch == '\\' || ch == '#' || ch == ' ' || control_char(ch)) return false;
        if (ch == '/' && slash == std::string_view::npos) slash = i;
        if (ch == '?' && slash != std::string_view::npos && query == std::string_view::npos) query = i;
    }
    if (slash == std::string_view::npos) return false;
    const auto host = url.substr(8, slash - 8);
    const auto path_end = query == std::string_view::npos ? url.size() : query;
    return (host == "github.com" || host == "objects.githubusercontent.com" ||
            host == "release-assets.githubusercontent.com") && path_end - slash > 1;
}

using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

JsonDocument read_json(std::string_view json) {
    return {yyjson_read(json.data(), json.size(), 0), yyjson_doc_free};
}

constexpr std::string_view kRootFields[] = {
    "generated_at", "kaihen", "manual_updates", "packages", "schema_version",
};
constexpr std::string_view kPackageFields[] = {
    "abi_revision", "asset", "author", "canonical_repo_url", "channel", "default_target_rel",
    "github_repo_id", "identity_aliases", "install_type", "last_verified_at", "nacp_lang_slot",
    "nacp_version", "normalized_author", "normalized_title", "oun0_version", "package_id", "platform",
    "published_at", "release_id", "release_tag", "release_title", "repo_slug", "title", "zip_nro",
};
constexpr std::string_view kAssetFields[] = {
    "download_url", "id", "name", "sha256", "size", "updated_at", "upstream_digest_verified",
};
constexpr std::string_view kAliasFields[] = {"normalized_author", "normalized_title"};
constexpr std::string_view kZipNroFields[] = {"member_path", "sha256", "size"};
constexpr std::string_view kManualUpdateFields[] = {"github_repo_id", "reason", "repo_slug", "targets"};

enum RootField : std::size_t {
    RootGeneratedAt,
    RootKaihen,
    RootManualUpdates,
    RootPackages,
    RootSchemaVersion,
};

enum PackageField : std::size_t {
    PackageAbiRevision,
    PackageAsset,
    PackageAuthor,
    PackageCanonicalRepoUrl,
    PackageChannel,
    PackageDefaultTargetRel,
    PackageGithubRepoId,
    PackageIdentityAliases,
    PackageInstallType,
    PackageLastVerifiedAt,
    PackageNacpLangSlot,
    PackageNacpVersion,
    PackageNormalizedAuthor,
    PackageNormalizedTitle,
    PackageOun0Version,
    PackageId,
    PackagePlatform,
    PackagePublishedAt,
    PackageReleaseId,
    PackageReleaseTag,
    PackageReleaseTitle,
    PackageRepoSlug,
    PackageTitle,
    PackageZipNro,
};

enum AssetField : std::size_t {
    AssetDownloadUrl,
    AssetId,
    AssetName,
    AssetSha256,
    AssetSize,
    AssetUpdatedAt,
    AssetUpstreamDigestVerified,
};

enum AliasField : std::size_t {
    AliasNormalizedAuthor,
    AliasNormalizedTitle,
};

enum ZipNroField : std::size_t {
    ZipNroMemberPath,
    ZipNroSha256,
    ZipNroSize,
};

enum ManualUpdateField : std::size_t {
    ManualUpdateGithubRepoId,
    ManualUpdateReason,
    ManualUpdateRepoSlug,
    ManualUpdateTargets,
};

static_assert(sizeof(kRootFields) / sizeof(kRootFields[0]) == RootSchemaVersion + 1);
static_assert(sizeof(kPackageFields) / sizeof(kPackageFields[0]) == PackageZipNro + 1);
static_assert(sizeof(kAssetFields) / sizeof(kAssetFields[0]) == AssetUpstreamDigestVerified + 1);
static_assert(sizeof(kAliasFields) / sizeof(kAliasFields[0]) == AliasNormalizedTitle + 1);
static_assert(sizeof(kZipNroFields) / sizeof(kZipNroFields[0]) == ZipNroSize + 1);
static_assert(sizeof(kManualUpdateFields) / sizeof(kManualUpdateFields[0]) == ManualUpdateTargets + 1);

class PathFrame {
public:
    constexpr PathFrame(const PathFrame* parent, std::string_view segment)
        : parent_(parent), prefix_(segment) {}

    constexpr PathFrame(const PathFrame* parent, std::string_view prefix, std::size_t index,
                        std::string_view suffix)
        : parent_(parent), prefix_(prefix), suffix_(suffix), index_(index), indexed_(true) {}

    std::size_t size() const {
        return (parent_ ? parent_->size() : 0) + prefix_.size() + suffix_.size() +
               (indexed_ ? decimal_width(index_) : 0);
    }

    void append_to(std::string& out) const {
        if (parent_) parent_->append_to(out);
        out.append(prefix_.data(), prefix_.size());
        if (indexed_) {
            char digits[20];
            const auto converted = std::to_chars(digits, digits + sizeof(digits), index_);
            out.append(digits, static_cast<std::size_t>(converted.ptr - digits));
        }
        out.append(suffix_.data(), suffix_.size());
    }

    std::string format() const {
        std::string out;
        out.reserve(size());
        append_to(out);
        return out;
    }

private:
    static constexpr std::size_t decimal_width(std::size_t value) {
        std::size_t width = 1;
        while (value >= 10) {
            value /= 10;
            ++width;
        }
        return width;
    }

    const PathFrame* parent_;
    std::string_view prefix_;
    std::string_view suffix_;
    std::size_t index_ = 0;
    bool indexed_ = false;
};

class CatalogFields {
public:
    CatalogFields(yyjson_val* object, const PathFrame& path, std::string& error,
                  std::span<const std::string_view> names)
        : object_(object), path_(path), error_(error), names_(names) {
        scan_object();
    }

    yyjson_val* get(std::size_t index) const {
        return index < names_.size() ? values_[index] : nullptr;
    }

    bool reject(std::string_view field, std::string_view reason) const {
        std::string message = path_.format();
        message.append(field.data(), field.size());
        message.append(": ");
        message.append(reason.data(), reason.size());
        error_ = std::move(message);
        return false;
    }

    bool closed() const {
        return closed_valid_ || reject("", "expected an object with unique catalog v1 fields");
    }

    bool string(std::size_t index, std::string& out, std::size_t min = 0,
                std::size_t max = std::string_view::npos) const {
        auto* value = get(index);
        const auto text = json_string(value);
        const std::size_t size = utf8_codepoints(text);
        const bool has_nul = !text.empty() && std::memchr(text.data(), '\0', text.size()) != nullptr;
        if (!yyjson_is_str(value) || size < min || size > max || has_nul) {
            return reject(name(index), "invalid string");
        }
        out = text;
        return true;
    }

    bool number(std::size_t index, std::uint64_t& out, std::uint64_t min,
                std::uint64_t max = std::numeric_limits<std::uint64_t>::max()) const {
        auto* value = get(index);
        const auto n = yyjson_get_uint(value);
        if (!yyjson_is_uint(value) || n < min || n > max) return reject(name(index), "integer out of range");
        out = n;
        return true;
    }

    bool timestamp(std::size_t index, std::uint64_t& out) const {
        return parse_rfc3339_utc_epoch(json_string(get(index)), out) ||
               reject(name(index), "expected an RFC3339 UTC timestamp");
    }

    bool digest(std::size_t index, std::string& out) const {
        const auto text = json_string(get(index));
        if (!sha256_valid(text)) return reject(name(index), "expected 64 lowercase SHA-256 hex digits");
        out = text;
        return true;
    }

private:
    std::string_view name(std::size_t index) const {
        return index < names_.size() ? names_[index] : std::string_view{};
    }

    void scan_object() {
        if (!yyjson_is_obj(object_) || names_.size() > values_.size()) return;
        closed_valid_ = yyjson_obj_size(object_) <= names_.size();
        std::uint32_t seen = 0;
        std::size_t scan_start = 0;
        std::size_t index, count;
        yyjson_val *key, *value;
        yyjson_obj_foreach(object_, index, count, key, value) {
            const auto key_name = json_string(key);
            std::size_t match = names_.size();
            for (std::size_t i = scan_start; i < names_.size(); ++i) {
                if (names_[i].size() == key_name.size() && names_[i] == key_name) {
                    match = i;
                    break;
                }
            }
            if (match == names_.size()) {
                for (std::size_t i = 0; i < scan_start; ++i) {
                    if (names_[i].size() == key_name.size() && names_[i] == key_name) {
                        match = i;
                        break;
                    }
                }
            } else {
                scan_start = match + 1;
            }
            if (match == names_.size()) {
                closed_valid_ = false;
                continue;
            }
            const auto bit = std::uint32_t{1} << match;
            if ((seen & bit) != 0) {
                closed_valid_ = false;
                continue;
            }
            seen |= bit;
            values_[match] = value;
        }
    }

    yyjson_val* object_;
    const PathFrame& path_;
    std::string& error_;
    std::span<const std::string_view> names_;
    std::array<yyjson_val*, 32> values_{};
    bool closed_valid_ = false;
};

bool parse_asset(const CatalogFields& fields, CatalogAsset& asset) {
    if (!fields.closed() ||
        !fields.number(AssetId, asset.id, 1) || !fields.string(AssetName, asset.name, 1, 255) ||
        !fields.string(AssetDownloadUrl, asset.download_url, 1) ||
        !fields.number(AssetSize, asset.size, 1, kMaxAssetBytes) || !fields.digest(AssetSha256, asset.sha256) ||
        !fields.timestamp(AssetUpdatedAt, asset.updated_at_epoch)) {
        return false;
    }
    if (asset.name == "." || asset.name == ".." || asset.name.find_first_of("/\\:") != std::string::npos ||
        std::ranges::any_of(asset.name, control_char) || !eligible_component_fast(asset.name)) {
        return fields.reject("name", "expected an eligible release filename");
    }
    if (!valid_asset_url(asset.download_url)) {
        return fields.reject("download_url", "expected HTTPS on an approved GitHub release host");
    }
    auto* verified = fields.get(AssetUpstreamDigestVerified);
    if (!yyjson_is_bool(verified)) return fields.reject("upstream_digest_verified", "expected a boolean");
    asset.upstream_digest_verified = yyjson_get_bool(verified);
    return true;
}

bool manual_target_seen(const std::vector<CatalogManualUpdate>& rows,
                        const CatalogManualUpdate& current, std::string_view target) {
    const auto matches = [&](const CatalogManualUpdate& row) {
        return std::ranges::any_of(row.targets, [&](const auto& existing) {
            return iequals(existing, target);
        });
    };
    return std::ranges::any_of(rows, matches) || matches(current);
}

bool parse_manual_updates(yyjson_val* array, const PathFrame& root_path,
                          std::vector<CatalogManualUpdate>& out, std::string& error) {
    if (!array) return true;
    if (!yyjson_is_arr(array)) {
        error = root_path.format();
        error.append("manual_updates: expected an array");
        return false;
    }
    out.reserve(yyjson_arr_size(array));
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(array, i, count, row) {
        CatalogManualUpdate record;
        const PathFrame row_path(&root_path, "manual_updates[", i, "].");
        const CatalogFields fields(row, row_path, error, kManualUpdateFields);
        if (!fields.closed() ||
            !fields.string(ManualUpdateRepoSlug, record.repo_slug, 1) ||
            !fields.number(ManualUpdateGithubRepoId, record.github_repo_id, 1) ||
            !fields.string(ManualUpdateReason, record.reason, 1, 256)) return false;
        const auto duplicate_repo = std::ranges::any_of(out, [&](const auto& existing) {
            return iequals(existing.repo_slug, record.repo_slug) ||
                   existing.github_repo_id == record.github_repo_id;
        });
        if (!eligible_repo_fast(record.repo_slug) || duplicate_repo) {
            return fields.reject("repo_slug", "expected a unique eligible repository");
        }
        if (std::ranges::any_of(record.reason, control_char)) {
            return fields.reject("reason", "expected a single line");
        }
        auto* paths = fields.get(ManualUpdateTargets);
        if (!yyjson_is_arr(paths) || yyjson_arr_size(paths) == 0 || yyjson_arr_size(paths) > 16) {
            return fields.reject("targets", "expected 1 to 16 NRO paths");
        }
        record.targets.reserve(yyjson_arr_size(paths));
        std::size_t j, path_count;
        yyjson_val* item;
        yyjson_arr_foreach(paths, j, path_count, item) {
            const auto target = json_string(item);
            if (!normalized_path(target, 128) || !authorized_normalized_v1_nro_target(target) ||
                !eligible_component_fast(target) || manual_target_seen(out, record, target)) {
                return fields.reject("targets", "expected unique normalized SD NRO paths");
            }
            record.targets.emplace_back(target);
        }
        out.push_back(std::move(record));
    }
    return true;
}

bool parse_package(yyjson_val* object, const PathFrame& path,
                   CatalogPackageRecord& package, std::string& error) {
    const CatalogFields fields(object, path, error, kPackageFields);
    if (!fields.closed() ||
        !fields.string(PackageId, package.package_id, 1, 64) ||
        !fields.number(PackageGithubRepoId, package.github_repo_id, 1) ||
        !fields.string(PackageRepoSlug, package.repo_slug, 1) ||
        !fields.string(PackageCanonicalRepoUrl, package.canonical_repo_url, 1) ||
        !fields.string(PackageTitle, package.title, 1, 512) ||
        !fields.string(PackageAuthor, package.author, 0, 256) ||
        !fields.string(PackageNormalizedTitle, package.normalized_title) ||
        !fields.string(PackageNormalizedAuthor, package.normalized_author) ||
        !fields.string(PackageNacpVersion, package.nacp_version, 1, 64) ||
        !fields.number(PackageNacpLangSlot, package.nacp_lang_slot, 0, 15) ||
        !fields.number(PackageReleaseId, package.release_id, 1) ||
        !fields.string(PackageReleaseTag, package.release_tag, 1, 128) ||
        !fields.string(PackageReleaseTitle, package.release_title, 0, 256) ||
        !fields.timestamp(PackagePublishedAt, package.published_at_epoch) ||
        !fields.string(PackagePlatform, package.platform, 1) ||
        !fields.number(PackageOun0Version, package.oun0_version, 1) ||
        !fields.number(PackageAbiRevision, package.abi_revision, 0) ||
        !fields.string(PackageDefaultTargetRel, package.default_target_rel, 1) ||
        !fields.timestamp(PackageLastVerifiedAt, package.last_verified_at_epoch)) {
        return false;
    }
    if (!lower_alnum(package.package_id.front()) ||
        !std::ranges::all_of(package.package_id, [](char ch) {
            return lower_alnum(ch) || ch == '.' || ch == '_' || ch == '-';
        })) {
        return fields.reject("package_id", "expected a lowercase package identifier");
    }
    if (!eligible_repo_fast(package.repo_slug)) return fields.reject("repo_slug", "expected an eligible GitHub repository");
    const auto& canonical_url = package.canonical_repo_url;
    if (canonical_url.size() != kGitHubPrefix.size() + package.repo_slug.size() ||
        !istarts_with(canonical_url, kGitHubPrefix) ||
        !iequals(canonical_url.substr(kGitHubPrefix.size()), package.repo_slug)) {
        return fields.reject("canonical_repo_url", "URL must match repo_slug");
    }
    if (package.platform != "switch2") return fields.reject("platform", "expected switch2");

    const auto channel = json_string(fields.get(PackageChannel));
    if (channel == "stable") package.channel = CatalogChannel::Stable;
    else if (channel == "prerelease") package.channel = CatalogChannel::Prerelease;
    else if (channel == "rolling") package.channel = CatalogChannel::Rolling;
    else return fields.reject("channel", "expected stable, prerelease, or rolling");

    const auto& target = package.default_target_rel;
    if (!target.starts_with("switch/") || !target.ends_with(".nro") ||
        std::ranges::count(target, '/') > 2 || !normalized_path(target, std::string_view::npos) ||
        !authorized_normalized_v1_nro_target(target) || !eligible_component_fast(target)) {
        return fields.reject("default_target_rel", "expected an authorized switch NRO destination");
    }
    if (auto* aliases = fields.get(PackageIdentityAliases)) {
        if (!yyjson_is_arr(aliases)) return fields.reject("identity_aliases", "expected an array");
        package.identity_aliases.reserve(yyjson_arr_size(aliases));
        std::size_t index, count;
        yyjson_val* alias;
        yyjson_arr_foreach(aliases, index, count, alias) {
            const PathFrame alias_path(&path, "identity_aliases[", index, "].");
            const CatalogFields alias_fields(alias, alias_path, error, kAliasFields);
            CatalogIdentityAlias entry;
            if (!alias_fields.closed() ||
                !alias_fields.string(AliasNormalizedTitle, entry.normalized_title) ||
                !alias_fields.string(AliasNormalizedAuthor, entry.normalized_author)) {
                return false;
            }
            package.identity_aliases.push_back(std::move(entry));
        }
    }
    const PathFrame asset_path(&path, "asset.");
    const CatalogFields asset_fields(fields.get(PackageAsset), asset_path, error, kAssetFields);
    if (!parse_asset(asset_fields, package.asset)) return false;

    auto* zip = fields.get(PackageZipNro);
    const auto type = json_string(fields.get(PackageInstallType));
    if (type == "nro") {
        return zip == nullptr || fields.reject("zip_nro", "forbidden when install_type is nro");
    }
    if (type != "single_nro_zip") return fields.reject("install_type", "expected nro or single_nro_zip");
    if (!zip) return fields.reject("zip_nro", "required when install_type is single_nro_zip");

    package.install_type = CatalogInstallType::SingleNroZip;
    const PathFrame zip_path(&path, "zip_nro.");
    const CatalogFields zip_fields(zip, zip_path, error, kZipNroFields);
    auto& member = package.zip_nro.emplace();
    if (!zip_fields.closed() ||
        !zip_fields.string(ZipNroMemberPath, member.member_path, 5) ||
        !zip_fields.number(ZipNroSize, member.size, 128, kMaxAssetBytes) ||
        !zip_fields.digest(ZipNroSha256, member.sha256)) {
        return false;
    }
    return (member.member_path.ends_with(".nro") && normalized_path(member.member_path, 128) &&
            eligible_component_fast(member.member_path)) ||
           zip_fields.reject("member_path", "expected an eligible archive-relative NRO path");
}

} // namespace

std::string_view embedded_catalog_json_bytes() {
    return {reinterpret_cast<const char*>(catalog_json), catalog_json_size};
}

bool parse_rfc3339_utc_epoch(std::string_view text, std::uint64_t& out_epoch) {
    const auto epoch = timestamp_epoch(text);
    if (!epoch) return false;
    out_epoch = *epoch;
    return true;
}

std::optional<std::uint64_t> parse_http_date_epoch(std::string_view text) {
    using namespace std::chrono;
    if (text.size() != 29 || text.substr(3, 2) != ", " || text[7] != ' ' || text[11] != ' ' ||
        text[16] != ' ' || text[19] != ':' || text[22] != ':' || text.substr(25) != " GMT") {
        return std::nullopt;
    }
    constexpr std::string_view months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    constexpr std::string_view weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const auto index = std::ranges::find(months, text.substr(8, 3)) - std::begin(months);
    const auto date = year{decimal(text.substr(12, 4))} / month{static_cast<unsigned>(index + 1)} /
                      day{static_cast<unsigned>(decimal(text.substr(5, 2)))};
    const auto epoch = utc_epoch(date, decimal(text.substr(17, 2)), decimal(text.substr(20, 2)),
                                 decimal(text.substr(23, 2)));
    if (!epoch || weekdays[weekday{sys_days{date}}.c_encoding()] != text.substr(0, 3)) return std::nullopt;
    return epoch;
}

bool parse_and_validate_catalog_json(std::string_view json, CatalogSnapshot& out_snapshot,
                                     std::string& out_error) {
    auto doc = read_json(json);
    if (!doc) {
        out_error = "Invalid catalog JSON";
        return false;
    }
    auto* root = yyjson_doc_get_root(doc.get());
    const PathFrame root_path(nullptr, "catalog.");
    const CatalogFields fields(root, root_path, out_error, kRootFields);
    CatalogSnapshot candidate;
    if (!fields.number(RootSchemaVersion, candidate.schema_version, 1, 1)) {
        return fields.reject("schema_version", "unsupported catalog version, expected integer 1");
    }
    if (!fields.closed() ||
        !fields.timestamp(RootGeneratedAt, candidate.generated_at_epoch)) {
        return false;
    }
    auto* packages = fields.get(RootPackages);
    if (!yyjson_is_arr(packages)) return fields.reject("packages", "expected an array");
    std::size_t index, count;
    yyjson_val* item;
    candidate.packages.reserve(yyjson_arr_size(packages));
    yyjson_arr_foreach(packages, index, count, item) {
        CatalogPackageRecord package;
        const PathFrame package_path(nullptr, "packages[", index, "].");
        if (!parse_package(item, package_path, package, out_error)) return false;
        const auto duplicate_id = std::ranges::any_of(candidate.packages, [&](const auto& existing) {
            return existing.package_id == package.package_id;
        });
        if (duplicate_id) return fields.reject("packages", "duplicate package_id");
        candidate.packages.push_back(std::move(package));
    }
    if (!parse_manual_updates(fields.get(RootManualUpdates), root_path, candidate.manual_updates, out_error)) return false;
    out_snapshot = std::move(candidate);
    out_error.clear();
    return true;
}

const CatalogManualUpdate* find_manual_update(const CatalogSnapshot* snapshot, std::string_view target,
                                              std::string_view repo, std::uint64_t repo_id) {
    if (!snapshot) return nullptr;
    const auto repo_key = lower_ascii(repo);
    const auto target_key = lower_ascii(target);
    const auto match = std::ranges::find_if(snapshot->manual_updates, [&](const auto& record) {
        return (repo_id != 0 && repo_id == record.github_repo_id) ||
            (!repo_key.empty() && repo_key == lower_ascii(record.repo_slug)) ||
            (!target_key.empty() && std::ranges::any_of(record.targets, [&](const auto& path) {
                return target_key == lower_ascii(path);
            }));
    });
    return match == snapshot->manual_updates.end() ? nullptr : &*match;
}

namespace {

std::uint64_t monotonic_seconds() {
    using namespace std::chrono;
    return duration_cast<seconds>(steady_clock::now().time_since_epoch()).count();
}

bool fresh_at(std::uint64_t now, std::uint64_t timestamp) {
    return now >= timestamp ? now - timestamp <= kMaxBatchFreshnessAgeSec
                            : timestamp - now <= kMaxClockSkewToleranceSec;
}

bool valid_etag(std::string_view etag) {
    if (etag.starts_with("W/")) etag.remove_prefix(2);
    if (etag.size() < 2 || etag.size() > 512 || etag.front() != '"' || etag.back() != '"') return false;
    return std::ranges::none_of(etag.substr(1, etag.size() - 2), [](unsigned char ch) {
        return ch <= 0x20 || ch == '"' || ch == 0x7f;
    });
}

class CatalogCacheStore {
public:
    CatalogCacheStore(const std::filesystem::path& catalog_path, const std::filesystem::path& meta_path)
        : catalog_path_(catalog_path), meta_path_(meta_path) {}

    bool read_catalog(std::string& out) const {
        return read_file(catalog_path_, kMaxCatalogBytes, out);
    }

    bool write_catalog(std::string_view bytes, std::string& error) const {
        return write_file(catalog_path_, bytes, error);
    }

    std::string read_etag(std::string_view digest) const {
        std::string json;
        if (!read_file(meta_path_, kMaxCatalogMetaBytes, json)) return {};
        auto doc = read_json(json);
        auto* root = yyjson_doc_get_root(doc.get());
        if (json_string(yyjson_obj_get(root, "catalog_sha256")) != digest ||
            !yyjson_is_true(yyjson_obj_get(root, "last_refresh_succeeded"))) {
            return {};
        }
        const auto etag = json_string(yyjson_obj_get(root, "etag"));
        return valid_etag(etag) ? std::string(etag) : std::string{};
    }

    bool persist_meta(const std::string& digest, const std::string& etag,
                      std::optional<std::uint64_t> server_date, std::string& error) const {
        const std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(
            yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
        auto* root = yyjson_mut_obj(doc.get());
        yyjson_mut_doc_set_root(doc.get(), root);
        if (!yyjson_mut_obj_add_str(doc.get(), root, "catalog_sha256", digest.c_str()) ||
            !yyjson_mut_obj_add_str(doc.get(), root, "etag", etag.c_str()) ||
            !yyjson_mut_obj_add_bool(doc.get(), root, "last_refresh_succeeded", true) ||
            !(server_date ? yyjson_mut_obj_add_uint(doc.get(), root, "last_server_now_epoch", *server_date)
                          : yyjson_mut_obj_add_null(doc.get(), root, "last_server_now_epoch"))) {
            error = "Unable to construct catalog cache metadata";
            return false;
        }
        std::size_t size = 0;
        const std::unique_ptr<char, decltype(&std::free)> json(yyjson_mut_write(doc.get(), 0, &size), std::free);
        if (!json) {
            error = "Unable to serialize catalog cache metadata";
            return false;
        }
        return write_file(meta_path_, {json.get(), size}, error);
    }

private:
    static bool read_file(const std::filesystem::path& path, std::size_t limit, std::string& out) {
        std::string error;
        return reconcile_metadata_file(path).presence == MetadataPresence::Ready &&
               read_file_bounded(path, limit, out, error);
    }

    static bool write_file(const std::filesystem::path& path, std::string_view bytes, std::string& error) {
        const auto state = reconcile_metadata_file(path);
        if (state.presence == MetadataPresence::Unresolved) {
            // A lone temp was never committed. A predecessor, if present, is recoverable data.
            auto prev = path;
            prev += ".prev";
            auto temp = path;
            temp += ".tmp";
            std::error_code ec;
            if (std::filesystem::exists(path, ec) || ec || std::filesystem::exists(prev, ec) || ec ||
                !std::filesystem::remove(temp, ec) || ec) {
                error = state.error;
                return false;
            }
        } else if (state.presence == MetadataPresence::Ready && !discard_metadata_predecessor(path, error)) {
            return false;
        }
        return write_file_atomic(path, bytes, error);
    }

    const std::filesystem::path& catalog_path_;
    const std::filesystem::path& meta_path_;
};

} // namespace

CatalogClient::CatalogClient(HttpClient& http, std::filesystem::path config_dir, std::string_view url,
                             MonotonicClock monotonic_clock)
    : http_(http),
      catalog_path_(config_dir / "catalog_v1.json"),
      meta_path_(config_dir / "catalog_meta.json"),
      catalog_url_(url.starts_with("https://") ? url : kOfficialCatalogUrl),
      monotonic_clock_(monotonic_clock ? std::move(monotonic_clock) : monotonic_seconds) {}

bool CatalogClient::load_best_available_snapshot() {
    CatalogSnapshot embedded;
    CatalogSnapshot cached;
    std::string error;
    std::string bytes;
    const bool has_embedded = parse_and_validate_catalog_json(embedded_catalog_json_bytes(), embedded, error);
    const CatalogCacheStore cache(catalog_path_, meta_path_);
    const bool has_cached = cache.read_catalog(bytes) &&
                            parse_and_validate_catalog_json(bytes, cached, error);
    if (source_ == CatalogSnapshotSource::Online &&
        (!has_embedded || snapshot_->generated_at_epoch >= embedded.generated_at_epoch) &&
        (!has_cached || snapshot_->generated_at_epoch >= cached.generated_at_epoch)) {
        return true;
    }

    const bool use_cached = has_cached && (!has_embedded || cached.generated_at_epoch >= embedded.generated_at_epoch);
    auto digest = use_cached ? sha256_hex(bytes) : std::string{};
    if (source_ != CatalogSnapshotSource::Cached || !use_cached || digest != cache_digest_) {
        clock_sync_.reset();
    }
    cache_digest_ = std::move(digest);
    etag_ = use_cached ? cache.read_etag(cache_digest_) : std::string{};
    if (use_cached) {
        snapshot_ = std::move(cached);
        source_ = CatalogSnapshotSource::Cached;
    } else if (has_embedded) {
        snapshot_ = std::move(embedded);
        source_ = CatalogSnapshotSource::Embedded;
    } else {
        snapshot_.reset();
        source_.reset();
    }
    return snapshot_.has_value();
}

CatalogRefreshResult CatalogClient::refresh_catalog(const std::atomic<bool>* cancel_flag) {
    if (!snapshot_) load_best_available_snapshot();

    HttpRequest request;
    request.url = catalog_url_;
    request.max_bytes = kMaxCatalogBytes;
    if (!etag_.empty()) request.headers.push_back({"If-None-Match", etag_});

    auto response = http_.get(request, cancel_flag);
    clock_sync_.reset();
    if (response.cancelled || !response.error.empty() || response.status_code == 0) {
        return {CatalogRefreshStatus::NetworkError,
                response.error.empty() ? "Catalog request failed" : std::move(response.error)};
    }
    const bool updated = response.status_code == 200;
    if (!updated && (response.status_code != 304 || request.headers.empty())) {
        return {CatalogRefreshStatus::HttpError, "Unexpected catalog HTTP status " + std::to_string(response.status_code)};
    }

    const auto server_date = parse_http_date_epoch(response.header_value("Date"));
    const auto sync_clock = [&] {
        if (server_date && snapshot_ && (*server_date >= snapshot_->generated_at_epoch ||
                snapshot_->generated_at_epoch - *server_date <= kMaxClockSkewToleranceSec)) {
            clock_sync_ = ClockSync{*server_date, monotonic_clock_()};
        }
    };
    if (updated) {
        CatalogSnapshot candidate;
        std::string error;
        if (response.body.size() > request.max_bytes) {
            return {CatalogRefreshStatus::ValidationFailed, "Catalog exceeds the maximum response size"};
        }
        if (!parse_and_validate_catalog_json(response.body, candidate, error)) {
            return {CatalogRefreshStatus::ValidationFailed, std::move(error)};
        }
        if (snapshot_ && candidate.generated_at_epoch < snapshot_->generated_at_epoch) {
            sync_clock();
            return {CatalogRefreshStatus::ValidationFailed, "Online catalog is older than the active snapshot"};
        }
        snapshot_ = std::move(candidate);
        source_ = CatalogSnapshotSource::Online;
        cache_digest_.clear();
        etag_.clear();
    }

    sync_clock();
    auto response_etag = response.header_value("ETag");
    const CatalogCacheStore cache(catalog_path_, meta_path_);
    if (updated) {
        std::string error;
        if (!cache.write_catalog(response.body, error)) {
            return {CatalogRefreshStatus::CacheWriteFailed, std::move(error)};
        }
        cache_digest_ = sha256_hex(response.body);
    }
    if (valid_etag(response_etag)) etag_ = std::move(response_etag);

    std::string error;
    if (!cache.persist_meta(cache_digest_, etag_, server_date, error)) {
        return {CatalogRefreshStatus::CacheWriteFailed, std::move(error)};
    }
    return {updated ? CatalogRefreshStatus::Updated : CatalogRefreshStatus::NotModified, {}};
}

std::optional<std::uint64_t> CatalogClient::server_now_epoch() const {
    if (!clock_sync_) return std::nullopt;
    const auto mono_now = monotonic_clock_();
    if (mono_now < clock_sync_->monotonic) return std::nullopt;
    const auto elapsed = mono_now - clock_sync_->monotonic;
    if (elapsed > std::numeric_limits<std::uint64_t>::max() - clock_sync_->server_now) return std::nullopt;
    return clock_sync_->server_now + elapsed;
}

bool CatalogClient::is_catalog_fresh_for_batch() const {
    const auto now = server_now_epoch();
    return now && snapshot_ && fresh_at(*now, snapshot_->generated_at_epoch);
}

bool CatalogClient::is_package_fresh_for_batch(const CatalogPackageRecord& package) const {
    const auto now = server_now_epoch();
    return now && snapshot_ && fresh_at(*now, snapshot_->generated_at_epoch) &&
           fresh_at(*now, package.last_verified_at_epoch);
}

bool CatalogClient::should_auto_refresh(std::uint64_t mono_now) const {
    return !clock_sync_ || mono_now < clock_sync_->monotonic ||
           mono_now - clock_sync_->monotonic >= kCatalogRefreshCadenceSec;
}

} // namespace kaiupdater

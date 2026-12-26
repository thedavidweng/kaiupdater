#include "kaiupdater/repo_config.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/json_helpers.hpp"

namespace kaiupdater {

namespace {

bool is_valid_repo_segment(std::string_view seg) {
    if (seg.empty() || seg == "." || seg == "..") return false;
    for (const char ch : seg) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
              ch == '-' || ch == '_' || ch == '.')) {
            return false;
        }
    }
    return true;
}

} // namespace

std::string ascii_lower_copy(std::string_view s) {
    return to_lower_ascii(s);
}

bool equal_ignore_ascii_case(std::string_view a, std::string_view b) {
    return ascii_iequals(a, b);
}

bool is_valid_github_repo(std::string_view repo) {
    const std::size_t slash = repo.find('/');
    if (slash == std::string_view::npos || repo.find('/', slash + 1) != std::string_view::npos) { return false; }
    return is_valid_repo_segment(repo.substr(0, slash)) &&
           is_valid_repo_segment(repo.substr(slash + 1));
}

bool is_eligible_component_lower(std::string_view lower) {
    const std::string_view filename = lower.substr(lower.rfind('/') + 1);
    for (std::string_view token : {"hbmenu.nro", "hbloader", "bootstrap.bin", "payload.bin", "ftpd-plugin"}) {
        if (filename.find(token) != std::string_view::npos) return false;
    }
    const auto dot = filename.rfind('.');
    if (filename.substr(0, dot).ends_with("-plugin")) return false;
    for (std::string_view suffix : {"-plugin", ".nso", ".kip", ".ovl", ".so", ".a"}) {
        if (filename.ends_with(suffix)) return false;
    }
    for (auto [prefix, nested] : {std::pair{"kaihen/lib/", "/kaihen/lib/"},
                                  std::pair{"kaihen/plugins/", "/kaihen/plugins/"},
                                  std::pair{"atmosphere/contents/", "/atmosphere/contents/"}}) {
        if (lower.starts_with(prefix) || lower.find(nested) != std::string_view::npos) return false;
    }
    return true;
}

bool is_eligible_component(std::string_view path) {
    return is_eligible_component_lower(to_lower_ascii(path));
}

bool is_eligible_repo(std::string_view slug) {
    const auto lower = to_lower_ascii(slug);
    return is_valid_github_repo(slug) &&
           lower != "ouncebrew/kaihen" && lower != "ouncebrew/ounce-hbmenu" &&
           lower != "ouncebrew/ounce-hbloader" && lower != "thedavidweng/kaiupdater" &&
           is_eligible_component(slug);
}

bool is_valid_release_tag(std::string_view tag) {
    return !tag.empty() && tag.size() <= 256 && tag != "." && tag != ".." &&
           std::ranges::all_of(tag, [](unsigned char ch) {
               return ch > 32 && ch < 127 && ch != '\\' && ch != '?' && ch != '#' && ch != '%';
           });
}

std::optional<GitHubSource> parse_github_source(std::string_view input) {
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) input.remove_prefix(1);
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) input.remove_suffix(1);
    constexpr std::string_view github = "https://github.com/";
    constexpr std::string_view release = "/releases/tag/";
    GitHubSource source;
    if (input.starts_with(github)) {
        input.remove_prefix(github.size());
        if (const auto pos = input.find(release); pos != std::string_view::npos) {
            source.pinned_tag = input.substr(pos + release.size());
            if (!is_valid_release_tag(source.pinned_tag)) return std::nullopt;
            input = input.substr(0, pos);
        } else if (input.ends_with('/')) {
            input.remove_suffix(1);
        }
    }
    if (!is_valid_github_repo(input)) return std::nullopt;
    source.repo_slug = to_lower_ascii(input);
    return source;
}

std::optional<std::string> normalize_sdmc_relative_path(std::string_view raw_path) {
    while (!raw_path.empty() && std::isspace(static_cast<unsigned char>(raw_path.front()))) {
        raw_path.remove_prefix(1);
    }
    while (!raw_path.empty() && std::isspace(static_cast<unsigned char>(raw_path.back()))) {
        raw_path.remove_suffix(1);
    }
    if (raw_path.empty()) return std::nullopt;
    if (raw_path.find('\\') != std::string_view::npos ||
        std::ranges::any_of(raw_path, [](unsigned char ch) { return ch < 32 || ch == 127 || ch == '|'; })) {
        return std::nullopt;
    }

    if (const std::size_t colon = raw_path.find(':'); colon != std::string_view::npos) {
        const std::string scheme = to_lower_ascii(raw_path.substr(0, colon));
        if (scheme != "sdmc") return std::nullopt;
        raw_path.remove_prefix(colon + 1);
    }

    while (!raw_path.empty() && raw_path.front() == '/') raw_path.remove_prefix(1);
    if (raw_path.empty()) return std::string{};

    std::vector<std::string_view> segments;
    std::size_t pos = 0;
    while (pos <= raw_path.size()) {
        const std::size_t slash = raw_path.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos
            ? raw_path.substr(pos)
            : raw_path.substr(pos, slash - pos);
        if (seg == "..") return std::nullopt;
        if (!seg.empty() && seg != ".") segments.push_back(seg);
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }

    std::string out;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) out.push_back('/');
        out.append(segments[i]);
    }
    return out;
}

std::filesystem::path resolve_sdmc_path(std::string_view canonical_rel,
                                        const std::filesystem::path& sdmc_root) {
    if (canonical_rel.empty()) return sdmc_root;
    std::filesystem::path out = sdmc_root;
    std::size_t pos = 0;
    while (pos <= canonical_rel.size()) {
        const std::size_t slash = canonical_rel.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos
            ? canonical_rel.substr(pos)
            : canonical_rel.substr(pos, slash - pos);
        if (!seg.empty()) out /= std::string(seg);
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return out;
}

bool has_safe_sdmc_path(const std::filesystem::path& path, const std::filesystem::path& root) {
    const auto boundary = root.has_filename() ? root : root.parent_path();
    for (auto node = path; node != boundary; node = node.parent_path()) {
        if (node.empty() || node == node.parent_path()) return false;
        std::error_code ec;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(node, ec)) ||
            (ec && ec != std::errc::no_such_file_or_directory)) return false;
    }
    return true;
}

std::size_t count_physical_case_matches(const std::filesystem::path& sdmc_root,
                                        std::string_view canonical_rel) {
    const auto norm = normalize_sdmc_relative_path(canonical_rel);
    if (!norm || norm->empty()) return 0;
    std::vector<std::string_view> segs;
    std::size_t pos = 0;
    while (pos <= norm->size()) {
        const std::size_t slash = norm->find('/', pos);
        const auto seg = slash == std::string_view::npos
            ? std::string_view(*norm).substr(pos)
            : std::string_view(*norm).substr(pos, slash - pos);
        if (!seg.empty()) segs.push_back(seg);
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    if (segs.empty()) return 0;

    std::size_t count = 0;
    const auto walk = [&](const auto& self, const std::filesystem::path& dir, std::size_t depth) -> void {
        std::error_code ec;
        const auto dir_status = std::filesystem::symlink_status(dir, ec);
        if (ec || !std::filesystem::is_directory(dir_status)) return;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            if (!equal_ignore_ascii_case(name, segs[depth])) continue;
            std::error_code entry_ec;
            const auto st = it->symlink_status(entry_ec);
            if (entry_ec || std::filesystem::is_symlink(st)) continue;
            if (depth + 1 == segs.size()) {
                if (std::filesystem::is_regular_file(st)) ++count;
            } else if (std::filesystem::is_directory(st)) {
                self(self, it->path(), depth + 1);
            }
        }
    };
    walk(walk, sdmc_root, 0);
    return count;
}

bool is_protected_path_lower(std::string_view lower, std::string_view self_lower) {
    if (lower.empty()) return true;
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
    for (const auto p : kProtectedPrefixes) {
        if (lower == p ||
            (lower.size() > p.size() && lower.compare(0, p.size(), p) == 0 && lower[p.size()] == '/')) {
            return true;
        }
    }
    return !self_lower.empty() && lower == self_lower;
}

bool is_protected_path(std::string_view raw_or_rel_path, std::string_view self_nro_rel_path) {
    const auto rel_opt = normalize_sdmc_relative_path(raw_or_rel_path);
    if (!rel_opt.has_value()) return true;
    const auto self_norm = normalize_sdmc_relative_path(self_nro_rel_path);
    const std::string self_lower = to_lower_ascii(self_norm ? std::string_view(*self_norm) : self_nro_rel_path);
    return is_protected_path_lower(to_lower_ascii(*rel_opt), self_lower);
}

bool is_authorized_v1_nro_target_lower(std::string_view lower, std::string_view self_lower) {
    constexpr std::string_view kSwitchPrefix = "switch/";
    constexpr std::string_view kNroSuffix = ".nro";
    return !lower.empty() && !is_protected_path_lower(lower, self_lower) &&
           lower.size() > kSwitchPrefix.size() + kNroSuffix.size() &&
           lower.starts_with(kSwitchPrefix) && lower.ends_with(kNroSuffix);
}

bool is_authorized_v1_nro_target(std::string_view raw_or_rel_path,
                                 std::string_view self_nro_rel_path) {
    const auto rel_opt = normalize_sdmc_relative_path(raw_or_rel_path);
    if (!rel_opt.has_value() || rel_opt->empty()) return false;
    const auto self_norm = normalize_sdmc_relative_path(self_nro_rel_path);
    const std::string self_lower = to_lower_ascii(self_norm ? std::string_view(*self_norm) : self_nro_rel_path);
    return is_authorized_v1_nro_target_lower(to_lower_ascii(*rel_opt), self_lower);
}

bool parse_repos_json(std::string_view json,
                      std::vector<RepositoryEntry>& out_entries,
                      std::string& out_error) {
    out_entries.clear();
    const YyjsonDoc doc = read_json_document(json, out_error, "repos.json");
    if (!doc) return false;

    yyjson_val* root = doc.root();
    yyjson_val* apps = yyjson_is_obj(root) ? yyjson_obj_get(root, "apps") : nullptr;
    if (!yyjson_is_arr(apps)) { out_error = "repos.json must contain an 'apps' array"; return false; }

    std::unordered_set<std::string> seen_targets;
    std::size_t idx = 0;
    std::size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(apps, idx, max, item) {
        if (!yyjson_is_obj(item)) { out_error = "repos.json entry #" + std::to_string(idx) + " must be an object"; return false; }

        RepositoryEntry entry;
        entry.name = get_opt_str(item, "name");
        entry.repo = get_opt_str(item, "repo");
        entry.asset = get_opt_str(item, "asset");
        entry.sha256_asset = get_opt_str(item, "sha256_asset");
        if (entry.name.empty() || entry.asset.empty() || !is_valid_github_repo(entry.repo)) {
            out_error = "repos.json entry #" + std::to_string(idx) + " has invalid name, repo, or asset";
            return false;
        }
        entry.prerelease = get_bool(item, "prerelease");

        const std::string type_str = to_lower_ascii(get_opt_str(item, "type"));
        if (type_str.empty() || type_str == "nro") {
            entry.type = PackageType::Nro;
            entry.target = get_opt_str(item, "target");
            const auto rel = normalize_sdmc_relative_path(entry.target);
            if (!rel.has_value() || rel->empty()) { out_error = "repos.json entry '" + entry.name + "' has invalid target path"; return false; }
            entry.canonical_target_rel = *rel;
        } else if (type_str == "zip") {
            entry.type = PackageType::Zip;
            entry.extract_to = get_opt_str(item, "extract_to");
            entry.version_nro = get_opt_str(item, "version_nro");
            const auto rel_extract = normalize_sdmc_relative_path(entry.extract_to);
            const auto rel_ver = normalize_sdmc_relative_path(entry.version_nro);
            if (!rel_extract.has_value() || !rel_ver.has_value() || rel_ver->empty()) {
                out_error = "repos.json zip entry '" + entry.name + "' has invalid extract_to or version_nro";
                return false;
            }
            entry.canonical_target_rel = *rel_ver;
        } else {
            out_error = "repos.json entry '" + entry.name + "' has unsupported type '" + type_str + "'";
            return false;
        }

        entry.id = entry.canonical_target_rel;
        if (!seen_targets.insert(to_lower_ascii(entry.canonical_target_rel)).second) {
            out_error = "Duplicate target path in repos.json: " + entry.canonical_target_rel;
            return false;
        }
        out_entries.push_back(std::move(entry));
    }

    out_error.clear();
    return true;
}

bool load_repos_json(const std::filesystem::path& path,
                     std::vector<RepositoryEntry>& out_entries,
                     std::string& out_error) {
    std::string text;
    if (!read_file_bounded(path, 4u * 1024u * 1024u, text, out_error)) return false;
    return parse_repos_json(text, out_entries, out_error);
}

bool parse_app_config_json(std::string_view json,
                           AppConfig& out_config,
                           std::string& out_error) {
    out_config = AppConfig{};
    const YyjsonDoc doc = read_json_document(json, out_error, "config.json");
    if (!doc) return false;
    yyjson_val* root = doc.root();
    if (!yyjson_is_obj(root)) { out_error = "config.json root must be a JSON object"; return false; }

    out_config.github_token = get_opt_str(root, "github_token");
    if (const std::uint64_t val = get_u64(root, "request_timeout_sec"); val >= 5 && val <= 120) { out_config.request_timeout_sec = static_cast<std::uint32_t>(val); }
    if (const std::uint64_t val = get_u64(root, "download_timeout_sec"); val >= 10 && val <= 3600) { out_config.download_timeout_sec = static_cast<std::uint32_t>(val); }
    out_error.clear();
    return true;
}

bool load_app_config_json(const std::filesystem::path& path,
                          AppConfig& out_config,
                          std::string& out_error) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        out_config = AppConfig{};
        out_error.clear();
        return true;
    }
    std::string text;
    if (!read_file_bounded(path, 1024u * 1024u, text, out_error)) return false;
    return parse_app_config_json(text, out_config, out_error);
}

} // namespace kaiupdater

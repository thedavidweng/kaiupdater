#include "kaiupdater/local_discovery.hpp"

#include <algorithm>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/sha256.hpp"
#include "yyjson.h"

namespace kaiupdater {
namespace {

bool load_rows(const std::filesystem::path& path, YyjsonDoc& doc, yyjson_val*& rows, std::string& error,
               std::uint32_t schema = 1) {
    const auto reconciled = reconcile_metadata_file(path);
    if (reconciled.presence == MetadataPresence::Absent) return true;
    if (reconciled.presence == MetadataPresence::Unresolved) { error = reconciled.error; return false; }
    std::string bytes;
    if (!read_file_bounded(path, 8u * 1024u * 1024u, bytes, error)) return false;
    doc = read_json_document(bytes, error, path.filename().string());
    if (!doc) { error = "Invalid " + path.filename().string(); return false; }
    auto* root = doc.root();
    rows = yyjson_obj_get(root, "entries");
    if (get_u64(root, "schema_version") != schema || !yyjson_is_arr(rows)) { error = "Invalid " + path.filename().string(); return false; }
    return true;
}

yyjson_mut_val* make_rows(yyjson_mut_doc* doc, std::uint32_t schema = 1) {
    auto* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_uint(doc, root, "schema_version", schema);
    return yyjson_mut_obj_add_arr(doc, root, "entries");
}

std::string read_target(yyjson_val* row) {
    return normalize_sdmc_relative_path(get_str(row, "canonical_target_rel")).value_or("");
}

constexpr std::pair<const char*, std::string SourceBinding::*> binding_strings[] = {
    {"canonical_target_rel", &SourceBinding::canonical_target_rel},
    {"package_id", &SourceBinding::package_id},
    {"repo_slug", &SourceBinding::repo_slug},
    {"confirmed_local_sha256", &SourceBinding::confirmed_local_sha256},
    {"original_package_id", &SourceBinding::original_package_id},
    {"original_repo_slug", &SourceBinding::original_repo_slug},
};
constexpr std::pair<const char*, std::uint64_t SourceBinding::*> binding_numbers[] = {
    {"github_repo_id", &SourceBinding::github_repo_id}, {"original_github_repo_id", &SourceBinding::original_github_repo_id},
};
constexpr std::pair<const char*, bool SourceBinding::*> binding_flags[] = {
    {"confirmed", &SourceBinding::confirmed}, {"reconfirmation_required", &SourceBinding::reconfirmation_required},
    {"source_switched_pending_install", &SourceBinding::source_switched_pending_install},
};

constexpr std::pair<const char*, std::string CustomRepoEntry::*> custom_strings[] = {
    {"name", &CustomRepoEntry::name}, {"repo_slug", &CustomRepoEntry::repo},
    {"asset_glob", &CustomRepoEntry::asset}, {"canonical_target_rel", &CustomRepoEntry::canonical_target_rel},
    {"sha256_asset", &CustomRepoEntry::sha256_asset}, {"pinned_tag", &CustomRepoEntry::pinned_tag},
    {"target", &CustomRepoEntry::target}, {"extract_to", &CustomRepoEntry::extract_to},
    {"version_nro", &CustomRepoEntry::version_nro},
};

struct HashEntry {
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    std::string sha256;
    NroMetadata nro;
};

constexpr std::pair<const char*, std::string NroMetadata::*> nro_strings[] = {
    {"title", &NroMetadata::title}, {"author", &NroMetadata::author},
    {"display_version", &NroMetadata::display_version}, {"error", &NroMetadata::error},
    {"normalized_title", &NroMetadata::normalized_title}, {"normalized_author", &NroMetadata::normalized_author},
};
constexpr std::pair<const char*, bool NroMetadata::*> nro_flags[] = {
    {"valid_nro", &NroMetadata::valid_nro}, {"valid_aset", &NroMetadata::valid_aset}, {"valid_nacp", &NroMetadata::valid_nacp},
};
constexpr std::pair<const char*, std::uint32_t NroMetadata::*> nro_numbers[] = {
    {"abi_revision", &NroMetadata::abi_revision}, {"nro_size", &NroMetadata::nro_size},
    {"oun0_version", &NroMetadata::oun0_version},
};
using HashEntries = std::map<std::string, HashEntry>;
using HashEntriesPtr = std::shared_ptr<const HashEntries>;

struct HashFileMemo {
    bool exists = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    HashEntriesPtr entries;
};

std::mutex g_hash_memo_mutex;
std::unordered_map<std::string, HashFileMemo> g_hash_memos;

HashEntriesPtr load_hashes(const std::filesystem::path& path) {
    FileMetadata meta;
    std::string error;
    const bool probed = probe_file_metadata(path, meta, error) && !metadata_sidecar_exists(path);
    const std::string memo_key = path.string();
    if (probed) {
        std::lock_guard lock(g_hash_memo_mutex);
        if (const auto it = g_hash_memos.find(memo_key); it != g_hash_memos.end() &&
            it->second.exists == meta.exists && it->second.size == meta.size &&
            it->second.mtime == meta.mtime_ticks) {
            return it->second.entries;
        }
    }

    YyjsonDoc doc;
    yyjson_val* rows = nullptr;
    auto out = std::make_shared<HashEntries>();
    if (!load_rows(path, doc, rows, error, kNroParserVersion)) return out;
    (void)discard_metadata_predecessor(path, error);
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(rows, i, count, row) {
        auto rel = read_target(row);
        auto sha = normalize_sha256_hex(get_str(row, "sha256"));
        if (rel.empty() || !sha) continue;
        auto& hit = (*out)[rel];
        hit.sha256 = std::move(*sha);
        hit.size = yyjson_get_uint(yyjson_obj_get(row, "file_size"));
        hit.mtime = yyjson_get_sint(yyjson_obj_get(row, "mtime_ticks"));
        auto& n = hit.nro;
        for (auto [name, field] : nro_strings) n.*field = get_str(row, name);
        for (auto [name, field] : nro_flags) n.*field = yyjson_get_bool(yyjson_obj_get(row, name));
        for (auto [name, field] : nro_numbers) n.*field = yyjson_get_uint(yyjson_obj_get(row, name));
        n.file_size = hit.size;
        n.icon_offset = yyjson_get_uint(yyjson_obj_get(row, "icon_offset"));
        n.icon_size = yyjson_get_uint(yyjson_obj_get(row, "icon_size"));
        n.platform = static_cast<NroPlatformTarget>(yyjson_get_uint(yyjson_obj_get(row, "platform")));
        n.error_code = static_cast<NroParseErrorCode>(yyjson_get_uint(yyjson_obj_get(row, "error_code")));
        n.nacp_lang_slot = static_cast<int>(yyjson_get_sint(yyjson_obj_get(row, "nacp_lang_slot")));
    }
    if (probed) {
        std::lock_guard lock(g_hash_memo_mutex);
        g_hash_memos[memo_key] = {meta.exists, meta.size, meta.mtime_ticks, out};
    }
    return out;
}

void save_hashes(const std::filesystem::path& path, const HashEntries& hashes) {
    YyjsonMutDoc doc = YyjsonMutDoc::create();
    auto* rows = make_rows(doc.get(), kNroParserVersion);
    for (const auto& [rel, entry] : hashes) {
        auto* row = yyjson_mut_arr_add_obj(doc.get(), rows);
        yyjson_mut_obj_add_strcpy(doc.get(), row, "canonical_target_rel", rel.c_str());
        yyjson_mut_obj_add_strcpy(doc.get(), row, "sha256", entry.sha256.c_str());
        yyjson_mut_obj_add_uint(doc.get(), row, "file_size", entry.size);
        yyjson_mut_obj_add_sint(doc.get(), row, "mtime_ticks", entry.mtime);
        const auto& n = entry.nro;
        for (auto [name, field] : nro_strings) yyjson_mut_obj_add_strcpy(doc.get(), row, name, (n.*field).c_str());
        for (auto [name, field] : nro_flags) yyjson_mut_obj_add_bool(doc.get(), row, name, n.*field);
        for (auto [name, field] : nro_numbers) yyjson_mut_obj_add_uint(doc.get(), row, name, n.*field);
        yyjson_mut_obj_add_uint(doc.get(), row, "icon_offset", n.icon_offset);
        yyjson_mut_obj_add_uint(doc.get(), row, "icon_size", n.icon_size);
        yyjson_mut_obj_add_uint(doc.get(), row, "platform", static_cast<unsigned>(n.platform));
        yyjson_mut_obj_add_uint(doc.get(), row, "error_code", static_cast<unsigned>(n.error_code));
        yyjson_mut_obj_add_sint(doc.get(), row, "nacp_lang_slot", n.nacp_lang_slot);
    }
    std::string error;
    if (write_json_doc_atomic(path, doc.get(), error)) {
        FileMetadata meta;
        if (probe_file_metadata(path, meta, error)) {
            std::lock_guard lock(g_hash_memo_mutex);
            g_hash_memos[path.string()] = {meta.exists, meta.size, meta.mtime_ticks,
                                           std::make_shared<HashEntries>(hashes)};
        }
    }
}

std::string_view lower_stem_view(std::string_view path) {
    const auto name = path.substr(path.find_last_of('/') + 1);
    const auto dot = name.find_last_of('.');
    return dot == std::string_view::npos || dot == 0 ? name : name.substr(0, dot);
}

using PackagePtr = const CatalogPackageRecord*;

struct TransparentStringHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view text) const { return std::hash<std::string_view>{}(text); }
};

using PackageIndexMap = std::unordered_map<std::string, std::vector<PackagePtr>,
                                           TransparentStringHash, std::equal_to<>>;

struct CatalogLookupIndex {
    std::unordered_map<std::string, PackagePtr, TransparentStringHash, std::equal_to<>> by_id;
    PackageIndexMap by_sha256;
    PackageIndexMap by_nacp_identity;
    PackageIndexMap by_target_rel;
    PackageIndexMap by_filename_stem;
};

std::string identity_key(std::string_view title, std::string_view author) {
    std::string key = std::to_string(title.size());
    key.push_back(':');
    key.append(title).push_back('\x1f');
    key.append(author);
    return key;
}

void index_package_key(PackageIndexMap& map, std::string key, PackagePtr pkg) {
    if (key.empty()) return;
    auto& rows = map[std::move(key)];
    if (std::ranges::find(rows, pkg) == rows.end()) rows.push_back(pkg);
}

CatalogLookupIndex build_catalog_lookup_index(const CatalogSnapshot& snapshot) {
    CatalogLookupIndex index;
    for (const auto& pkg : snapshot.packages) {
        const auto* ptr = &pkg;
        index.by_id[pkg.package_id] = ptr;
        index_package_key(index.by_sha256, std::string(catalog_nro_sha256(pkg)), ptr);
        index_package_key(index.by_target_rel, to_lower_ascii(pkg.default_target_rel), ptr);
        index_package_key(index.by_filename_stem, to_lower_ascii(lower_stem_view(pkg.default_target_rel)), ptr);
        index_package_key(index.by_filename_stem, to_lower_ascii(lower_stem_view(pkg.asset.name)), ptr);
        index_package_key(index.by_nacp_identity,
                          identity_key(pkg.normalized_title, pkg.normalized_author), ptr);
        for (const auto& alias : pkg.identity_aliases) {
            index_package_key(index.by_nacp_identity,
                              identity_key(alias.normalized_title, alias.normalized_author), ptr);
        }
    }
    for (auto* map : {&index.by_sha256, &index.by_nacp_identity, &index.by_target_rel, &index.by_filename_stem}) {
        for (auto& [key, rows] : *map) {
            std::ranges::sort(rows, {}, [](PackagePtr pkg) -> const std::string& { return pkg->package_id; });
        }
    }
    return index;
}

thread_local const CatalogSnapshot* g_index_snapshot = nullptr;
thread_local const CatalogPackageRecord* g_index_data = nullptr;
thread_local std::size_t g_index_size = 0;
thread_local std::uint64_t g_index_schema = 0;
thread_local std::uint64_t g_index_generated = 0;
thread_local CatalogLookupIndex g_catalog_index;

const CatalogLookupIndex& catalog_lookup_index(const CatalogSnapshot& snapshot) {
    const auto* data = snapshot.packages.data();
    if (g_index_snapshot != &snapshot || g_index_data != data ||
        g_index_size != snapshot.packages.size() || g_index_schema != snapshot.schema_version ||
        g_index_generated != snapshot.generated_at_epoch) {
        g_catalog_index = build_catalog_lookup_index(snapshot);
        g_index_snapshot = &snapshot;
        g_index_data = data;
        g_index_size = snapshot.packages.size();
        g_index_schema = snapshot.schema_version;
        g_index_generated = snapshot.generated_at_epoch;
    }
    return g_catalog_index;
}

std::vector<CatalogCandidate> lookup_candidates(const PackageIndexMap& map, std::string_view key) {
    std::vector<CatalogCandidate> out;
    if (key.empty()) return out;
    const auto it = map.find(key);
    if (it == map.end()) return out;
    out.reserve(it->second.size());
    for (const auto* pkg : it->second) out.push_back(*pkg);
    return out;
}

} // namespace

bool SourceBinding::can_restore_upstream() const {
    return !original_package_id.empty() &&
        (package_id != original_package_id || github_repo_id != original_github_repo_id ||
         !equal_ignore_ascii_case(repo_slug, original_repo_slug));
}

bool SourceBindingStore::load(const std::filesystem::path& path, std::string& error) {
    YyjsonDoc doc;
    yyjson_val* rows = nullptr;
    if (!load_rows(path, doc, rows, error)) return false;
    SourceBindingStore loaded;
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(rows, i, count, row) {
        SourceBinding entry;
        for (auto [name, field] : binding_strings) entry.*field = get_str(row, name);
        entry.canonical_target_rel = read_target(row);
        const auto kind = get_str(row, "source_kind");
        if ((entry.canonical_target_rel.empty() || !is_valid_github_repo(entry.repo_slug)) ||
            (kind != "catalog_package" && kind != "custom_repo") ||
            (kind == "catalog_package" && entry.package_id.empty())) {
            error = "Invalid source in bindings.json";
            return false;
        }
        entry.source_kind = kind == "catalog_package" ? SourceKind::CatalogPackage : SourceKind::CustomRepo;
        for (auto [name, field] : binding_numbers) entry.*field = yyjson_get_uint(yyjson_obj_get(row, name));
        for (auto [name, field] : binding_flags) entry.*field = yyjson_get_bool(yyjson_obj_get(row, name));
        loaded.entries.insert_or_assign(entry.canonical_target_rel, std::move(entry));
    }
    if (auto* unbound = yyjson_obj_get(doc.root(), "unbound_targets")) {
        if (!yyjson_is_arr(unbound)) { error = "Invalid unbound targets in bindings.json"; return false; }
        yyjson_arr_foreach(unbound, i, count, row) {
            const auto* raw = yyjson_get_str(row);
            const auto target = raw ? normalize_sdmc_relative_path(std::string_view(raw, yyjson_get_len(row))) : std::nullopt;
            if (!target || loaded.entries.contains(*target)) { error = "Invalid unbound target in bindings.json"; return false; }
            loaded.unbound_targets.insert(*target);
        }
    }
    if (auto* manual = yyjson_obj_get(doc.root(), "manual_update_targets")) {
        if (!yyjson_is_arr(manual)) { error = "Invalid manual update targets in bindings.json"; return false; }
        yyjson_arr_foreach(manual, i, count, row) {
            const auto* raw = yyjson_get_str(row);
            const auto target = raw ? normalize_sdmc_relative_path(std::string_view(raw, yyjson_get_len(row))) : std::nullopt;
            if (!target || !is_authorized_v1_nro_target(*target) || !is_eligible_component(*target)) {
                error = "Invalid manual update target in bindings.json";
                return false;
            }
            loaded.manual_update_targets.insert(*target);
        }
    }
    if (!discard_metadata_predecessor(path, error)) return false;
    *this = std::move(loaded);
    return true;
}

bool SourceBindingStore::save(const std::filesystem::path& path, std::string& error) const {
    YyjsonMutDoc doc = YyjsonMutDoc::create();
    auto* rows = make_rows(doc.get());
    for (const auto& [key, entry] : entries) {
        auto* row = yyjson_mut_arr_add_obj(doc.get(), rows);
        for (auto [name, field] : binding_strings) yyjson_mut_obj_add_strcpy(doc.get(), row, name, (entry.*field).c_str());
        yyjson_mut_obj_add_strcpy(doc.get(), row, "source_kind",
                                 entry.source_kind == SourceKind::CatalogPackage ? "catalog_package" : "custom_repo");
        for (auto [name, field] : binding_numbers) yyjson_mut_obj_add_uint(doc.get(), row, name, entry.*field);
        for (auto [name, field] : binding_flags) yyjson_mut_obj_add_bool(doc.get(), row, name, entry.*field);
    }
    if (!unbound_targets.empty()) {
        auto* unbound = yyjson_mut_obj_add_arr(doc.get(), yyjson_mut_doc_get_root(doc.get()), "unbound_targets");
        for (const auto& target : unbound_targets) yyjson_mut_arr_add_strcpy(doc.get(), unbound, target.c_str());
    }
    if (!manual_update_targets.empty()) {
        auto* manual = yyjson_mut_obj_add_arr(doc.get(), yyjson_mut_doc_get_root(doc.get()), "manual_update_targets");
        for (const auto& target : manual_update_targets) yyjson_mut_arr_add_strcpy(doc.get(), manual, target.c_str());
    }
    return write_json_doc_atomic(path, doc.get(), error);
}

bool CustomRepoStore::load(const std::filesystem::path& path, std::string& error) {
    YyjsonDoc doc;
    yyjson_val* rows = nullptr;
    if (!load_rows(path, doc, rows, error)) return false;
    decltype(entries) loaded;
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(rows, i, count, row) {
        CustomRepoEntry entry;
        for (auto [name, field] : custom_strings) entry.*field = get_str(row, name);
        entry.canonical_target_rel = read_target(row);
        auto type = get_str(row, "type");
        if ((entry.canonical_target_rel.empty() || !is_valid_github_repo(entry.repo)) || entry.name.empty() ||
            (type != "nro" && type != "zip") ||
            (!entry.pinned_tag.empty() && !is_valid_release_tag(entry.pinned_tag))) {
            error = "Invalid entry in custom_repos.json";
            return false;
        }
        entry.id = entry.canonical_target_rel;
        entry.type = type == "nro" ? PackageType::Nro : PackageType::Zip;
        entry.prerelease = yyjson_get_bool(yyjson_obj_get(row, "prerelease"));
        auto key = std::make_pair(entry.canonical_target_rel, entry.repo);
        loaded.insert_or_assign(std::move(key), std::move(entry));
    }
    if (!discard_metadata_predecessor(path, error)) return false;
    entries = std::move(loaded);
    return true;
}

bool CustomRepoStore::save(const std::filesystem::path& path, std::string& error) const {
    YyjsonMutDoc doc = YyjsonMutDoc::create();
    auto* rows = make_rows(doc.get());
    for (const auto& [key, entry] : entries) {
        auto* row = yyjson_mut_arr_add_obj(doc.get(), rows);
        for (auto [name, field] : custom_strings) yyjson_mut_obj_add_strcpy(doc.get(), row, name, (entry.*field).c_str());
        yyjson_mut_obj_add_strcpy(doc.get(), row, "type", entry.type == PackageType::Zip ? "zip" : "nro");
        yyjson_mut_obj_add_bool(doc.get(), row, "prerelease", entry.prerelease);
    }
    return write_json_doc_atomic(path, doc.get(), error);
}

bool simple_scanned_rel(std::string_view rel) {
    return !rel.empty() && std::ranges::none_of(rel, [](unsigned char ch) {
        return ch <= 32 || ch == 127 || ch == '\\' || ch == ':' || ch == '|';
    });
}

std::vector<LocalInventoryItem> discover_local_inventory(
    const std::filesystem::path& root, const std::filesystem::path& hash_cache_path,
    const SourceBindingStore& bindings, const CustomRepoStore& custom_repos,
    const InstallStateStore& state, std::string_view self_nro_rel_path,
    bool force_rehash, const std::function<void(std::size_t, std::size_t)>& progress) {
    std::set<std::string> targets;
    std::map<std::string, std::vector<std::string>> disk_by_lower;
    std::unordered_map<std::string, FileMetadata> disk_meta;
    const auto eligible = [&](const std::string& rel) {
        return is_authorized_v1_nro_target(rel, self_nro_rel_path) && is_eligible_component(rel);
    };
    const auto normalized_self = normalize_sdmc_relative_path(self_nro_rel_path);
    const std::string self_lower = to_lower_ascii(
        normalized_self ? std::string_view(*normalized_self) : self_nro_rel_path);
    const auto scan = [&](const auto& visit, const std::filesystem::path& dir, const std::string& prefix, bool descend) -> void {
        DIR* stream = ::opendir(dir.c_str());
        if (!stream) return;
        std::string probe_error;
        while (dirent* item = ::readdir(stream)) {
            const std::string_view filename(item->d_name);
            if (filename == "." || filename == "..") continue;
            std::string rel = prefix;
            rel.append(filename);
            const bool simple_rel = simple_scanned_rel(rel);
            std::string lower_rel;
            if (simple_rel) {
                lower_rel = to_lower_ascii(rel);
                if (filename.starts_with('.') || is_protected_path_lower(lower_rel, self_lower)) continue;
            } else if (filename.starts_with('.') || is_protected_path(rel, self_nro_rel_path)) {
                continue;
            }

            FileMetadata meta;
            bool type_known = false;
#if defined(__linux__) || defined(__APPLE__)
            type_known = true;
            if (item->d_type == DT_REG) meta.exists = meta.is_regular = true;
            else if (item->d_type == DT_DIR) meta.exists = meta.is_directory = true;
            else if (item->d_type == DT_LNK || item->d_type != DT_UNKNOWN) continue;
            else type_known = false;
#endif
            const auto entry_path = dir / filename;
            if (!type_known || meta.is_regular) { if (!probe_file_metadata(entry_path, meta, probe_error) || !meta.exists || meta.is_symlink) continue; }
            const bool scan_eligible = simple_rel
                ? is_authorized_v1_nro_target_lower(lower_rel, self_lower) && is_eligible_component_lower(lower_rel)
                : eligible(rel);
            if (meta.is_regular && scan_eligible && targets.insert(rel).second) { disk_by_lower[to_lower_ascii(rel)].push_back(rel); disk_meta.emplace(rel, meta); }
            if (descend && meta.is_directory) visit(visit, entry_path, rel + "/", false);
        }
        ::closedir(stream);
    };
    std::string probe_error;
    FileMetadata scan_root_meta;
    if (probe_file_metadata(root / "switch", scan_root_meta, probe_error) && scan_root_meta.exists &&
        scan_root_meta.is_directory && !scan_root_meta.is_symlink) {
        scan(scan, root / "switch", "switch/", true);
    }

    const auto has_case_sibling = [&](const std::string& rel) {
        const auto it = disk_by_lower.find(to_lower_ascii(rel));
        return it != disk_by_lower.end() && it->second.size() > 1;
    };
    const auto is_unbound = [&](const std::string& rel) {
        if (bindings.unbound_targets.contains(rel)) return true;
        if (has_case_sibling(rel)) return false;
        return std::ranges::any_of(bindings.unbound_targets, [&](const auto& u) {
            return equal_ignore_ascii_case(u, rel);
        });
    };
    std::set<std::string> target_lowers;
    for (const auto& t : targets) target_lowers.insert(to_lower_ascii(t));
    const auto add_persisted_target = [&](const std::string& rel) {
        if (targets.contains(rel)) return;
        const std::string low = to_lower_ascii(rel);
        const auto disk_it = disk_by_lower.find(low);
        if (disk_it != disk_by_lower.end()) {
            if (disk_it->second.size() == 1 && !bindings.entries.contains(disk_it->second.front())) return;
            if (disk_it->second.size() > 1) { targets.insert(rel); return; }
        }
        if (target_lowers.contains(low)) return;
        targets.insert(rel);
        target_lowers.insert(low);
    };
    for (const auto& [rel, binding] : bindings.entries) add_persisted_target(rel);
    for (const auto& [key, entry] : custom_repos.entries) {
        if (!is_unbound(key.first)) add_persisted_target(key.first);
    }

    const auto cached = load_hashes(hash_cache_path);
    std::unordered_map<std::string, std::vector<std::string>> cached_by_lower;
    for (const auto& [rel, entry] : *cached) cached_by_lower[to_lower_ascii(rel)].push_back(rel);
    struct HashUse {
        const HashEntry* entry = nullptr;
        std::optional<HashEntry> owned;
    };
    std::vector<HashUse> uses;
    uses.reserve(targets.size());
    std::size_t final_hash_count = 0;
    bool hash_content_changed = false;
    std::vector<LocalInventoryItem> out;
    if (progress) progress(0, targets.size());
    for (const auto& rel : targets) {
        auto& use = uses.emplace_back();
        const bool fold = !has_case_sibling(rel);
        LocalInventoryItem local;
        local.entry.id = rel;
        local.entry.canonical_target_rel = rel;
        local.entry.name = std::filesystem::path(rel).stem().string();
        const auto path = resolve_sdmc_path(rel, root);

        FileMetadata meta;
        if (const auto scanned = disk_meta.find(rel); scanned != disk_meta.end()) {
            meta = scanned->second;
            local.installed = true;
        } else if (eligible(rel)) {
            std::string probe_error;
            local.installed = probe_file_metadata(path, meta, probe_error) && meta.exists &&
                !meta.is_symlink && meta.is_regular && has_safe_sdmc_path(path, root);
        }

        if (local.installed) {
            const HashEntry* previous = nullptr;
            const std::string* previous_key = nullptr;
            if (const auto exact = cached->find(rel); exact != cached->end()) {
                previous = &exact->second;
                previous_key = &exact->first;
            } else if (fold) {
                if (const auto it = cached_by_lower.find(to_lower_ascii(rel));
                    it != cached_by_lower.end() && !it->second.empty()) {
                    previous_key = &it->second.front();
                    previous = &cached->at(*previous_key);
                }
            }
            if (!force_rehash && previous && previous->size == meta.size && previous->mtime == meta.mtime_ticks) {
                use.entry = previous;
                ++final_hash_count;
                hash_content_changed |= *previous_key != rel;
            } else {
                HashEntry entry{meta.size, meta.mtime_ticks, {}, parse_nro_file(path)};
                std::string error;
                if (sha256_file(path, entry.sha256, error)) {
                    hash_content_changed |= !previous || *previous_key != rel || previous->size != entry.size ||
                        previous->mtime != entry.mtime || previous->sha256 != entry.sha256;
                    use.owned = std::move(entry);
                    use.entry = &*use.owned;
                    ++final_hash_count;
                }
            }
            if (use.entry) {
                local.disk_sha256 = use.entry->sha256;
                local.nro = use.entry->nro;
                if (local.nro.valid_nacp) { local.effective_local_version = local.nro.display_version; if (!local.nro.title.empty()) local.entry.name = local.nro.title; }
            }
        }
        if (const auto record = state.find(rel, fold)) {
            local.state_valid = !local.disk_sha256.empty() && record->installed_sha256 == local.disk_sha256;
            local.state_invalidated_externally = !local.state_valid;
            if (local.state_valid) local.record = record;
        }
        out.push_back(std::move(local));
        if (progress) progress(out.size(), targets.size());
    }
    const bool hashes_unchanged = !hash_content_changed && final_hash_count == cached->size();
    if (!hashes_unchanged && (final_hash_count > 0 || !cached->empty())) {
        HashEntries next;
        auto use = uses.begin();
        for (const auto& rel : targets) {
            if (use->entry) { if (use->owned) next.emplace(rel, std::move(*use->owned)); else next.emplace(rel, *use->entry); }
            ++use;
        }
        save_hashes(hash_cache_path, next);
    }
    std::ranges::stable_sort(out, std::greater{}, &LocalInventoryItem::installed);
    return out;
}

const CatalogPackageRecord* find_catalog_package(const CatalogSnapshot* snapshot, std::string_view package_id) {
    if (!snapshot) return nullptr;
    const auto& by_id = catalog_lookup_index(*snapshot).by_id;
    const auto it = by_id.find(package_id);
    return it == by_id.end() ? nullptr : it->second;
}

std::string_view catalog_nro_sha256(const CatalogPackageRecord& pkg) {
    return pkg.zip_nro ? pkg.zip_nro->sha256 : pkg.asset.sha256;
}

const char* catalog_channel_label(CatalogChannel channel) {
    switch (channel) {
    case CatalogChannel::Stable: return "Stable";
    case CatalogChannel::Prerelease: return "Prerelease";
    case CatalogChannel::Rolling: return "Rolling";
    }
    return "";
}

bool binding_externally_changed(const SourceBinding& binding, const LocalInventoryItem& local) {
    return (!binding.confirmed_local_sha256.empty() && local.disk_sha256 != binding.confirmed_local_sha256) ||
           (binding.confirmed_local_sha256.empty() && local.state_invalidated_externally);
}

bool binding_matches_verified_catalog(const SourceBinding& binding, const CatalogPackageRecord& pkg,
                                      const LocalInventoryItem& local) {
    if (binding.github_repo_id != 0 && binding.github_repo_id != pkg.github_repo_id) return false;
    if (local.disk_sha256.empty()) return false;
    if (local.disk_sha256 == catalog_nro_sha256(pkg)) return true;
    return local.state_valid && local.record && !local.record->package_id.empty() &&
           local.record->package_id == pkg.package_id &&
           (local.record->github_repo_id == 0 || local.record->github_repo_id == pkg.github_repo_id);
}

LocalIdentification identify_local_app(const LocalInventoryItem& local, const CatalogSnapshot* snapshot,
                                       const SourceBinding* binding,
                                       std::string_view verified_custom_nro_sha256) {
    LocalIdentification result;
    std::vector<CatalogCandidate> exact;
    std::vector<CatalogCandidate> nacp;
    std::vector<CatalogCandidate> filename;
    if (snapshot && local.installed && local.nro.valid_nro) {
        const auto& index = catalog_lookup_index(*snapshot);
        exact = lookup_candidates(index.by_sha256, local.disk_sha256);
        if (local.nro.valid_nacp && !local.nro.normalized_title.empty()) {
            nacp = lookup_candidates(index.by_nacp_identity,
                                     identity_key(local.nro.normalized_title, local.nro.normalized_author));
        }
        filename = lookup_candidates(index.by_filename_stem,
                                     to_lower_ascii(lower_stem_view(local.entry.canonical_target_rel)));
    }

    if (binding) {
        result.level = IdentificationLevel::PersistedBinding;
        const bool externally_changed = local.installed && binding_externally_changed(*binding, local);
        if (binding->source_kind == SourceKind::CatalogPackage) {
            if (const auto* pkg = find_catalog_package(snapshot, binding->package_id)) {
                result.candidates.push_back(*pkg);
                const bool repo_id_mismatch = binding->github_repo_id != 0 && binding->github_repo_id != pkg->github_repo_id;
                const bool matches_verified_bound = local.installed &&
                    binding_matches_verified_catalog(*binding, *pkg, local);
                result.identity_conflict = repo_id_mismatch ||
                    ((binding->reconfirmation_required || externally_changed) && !matches_verified_bound);
            } else if (binding->reconfirmation_required || externally_changed) {
                result.identity_conflict = true;
            }
        } else {
            const bool matches_verified_bound = local.installed && !local.disk_sha256.empty() &&
                !verified_custom_nro_sha256.empty() && local.disk_sha256 == verified_custom_nro_sha256;
            result.identity_conflict = (binding->reconfirmation_required || externally_changed) && !matches_verified_bound;
            if (result.identity_conflict || !binding->confirmed) {
                CatalogCandidate existing_custom;
                existing_custom.repo_slug = binding->repo_slug;
                existing_custom.canonical_repo_url = "https://github.com/" + binding->repo_slug;
                result.candidates.push_back(std::move(existing_custom));
            }
        }
        if (result.identity_conflict || !binding->confirmed) {
            const auto append_unique = [&](const std::vector<CatalogCandidate>& group) {
                for (const auto& pkg : group) {
                    if (std::ranges::find(result.candidates, pkg.package_id,
                                          &CatalogPackageRecord::package_id) == result.candidates.end()) {
                        result.candidates.push_back(pkg);
                    }
                }
            };
            append_unique(exact);
            append_unique(nacp);
            if (exact.empty() && nacp.empty()) { append_unique(filename); }
        }
        return result;
    }

    if (!exact.empty()) {
        result.candidates = std::move(exact);
        result.level = IdentificationLevel::ExactSha256;
    } else if (!nacp.empty()) {
        result.candidates = std::move(nacp);
        result.level = IdentificationLevel::NacpHeuristic;
    } else if (!filename.empty()) {
        result.candidates = std::move(filename);
        result.level = IdentificationLevel::FilenameSuggestion;
    }
    return result;
}

void set_catalog_source(SourceBinding& binding, const CatalogPackageRecord& pkg) {
    binding.source_kind = SourceKind::CatalogPackage;
    binding.package_id = pkg.package_id;
    binding.github_repo_id = pkg.github_repo_id;
    binding.repo_slug = pkg.repo_slug;
    if (binding.original_package_id.empty()) {
        binding.original_package_id = pkg.package_id;
        binding.original_github_repo_id = pkg.github_repo_id;
        binding.original_repo_slug = pkg.repo_slug;
    }
}

SourceBinding make_catalog_binding(const LocalInventoryItem& local, const CatalogPackageRecord& pkg) {
    SourceBinding binding;
    binding.canonical_target_rel = local.entry.canonical_target_rel;
    set_catalog_source(binding, pkg);
    binding.confirmed = true;
    binding.confirmed_local_sha256 = local.disk_sha256;
    return binding;
}

} // namespace kaiupdater

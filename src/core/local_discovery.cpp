#include "kaiupdater/local_discovery.hpp"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <set>

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/sha256.hpp"
#include "yyjson.h"

namespace kaiupdater {
namespace {

std::string get_string(yyjson_val* obj, const char* key) {
    auto* value = yyjson_obj_get(obj, key);
    return yyjson_is_str(value) ? std::string(yyjson_get_str(value), yyjson_get_len(value)) : std::string{};
}

using Json = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
using MutableJson = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;

bool load_rows(const std::filesystem::path& path, Json& doc, yyjson_val*& rows, std::string& error,
               std::uint32_t schema = 1) {
    const auto reconciled = reconcile_metadata_file(path);
    if (reconciled.presence == MetadataPresence::Absent) return true;
    if (reconciled.presence == MetadataPresence::Unresolved) {
        error = reconciled.error;
        return false;
    }
    std::string bytes;
    if (!read_file_bounded(path, 8u * 1024u * 1024u, bytes, error)) return false;
    doc.reset(yyjson_read(bytes.data(), bytes.size(), 0));
    auto* root = yyjson_doc_get_root(doc.get());
    rows = yyjson_obj_get(root, "entries");
    if (yyjson_get_uint(yyjson_obj_get(root, "schema_version")) != schema || !yyjson_is_arr(rows)) {
        error = "Invalid " + path.filename().string();
        return false;
    }
    return true;
}

bool save_rows(const std::filesystem::path& path, MutableJson& doc, std::string& error) {
    std::size_t size = 0;
    std::unique_ptr<char, decltype(&std::free)> bytes(yyjson_mut_write(doc.get(), YYJSON_WRITE_PRETTY, &size), std::free);
    if (!bytes) {
        error = "Failed to serialize " + path.filename().string();
        return false;
    }
    return write_file_atomic(path, std::string_view(bytes.get(), size), error);
}

yyjson_mut_val* make_rows(yyjson_mut_doc* doc, std::uint32_t schema = 1) {
    auto* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_uint(doc, root, "schema_version", schema);
    return yyjson_mut_obj_add_arr(doc, root, "entries");
}

std::string read_target(yyjson_val* row) {
    return normalize_sdmc_relative_path(get_string(row, "canonical_target_rel")).value_or("");
}

bool valid_source(std::string_view path, std::string_view repo) {
    return !path.empty() && is_valid_github_repo(repo);
}

constexpr std::pair<const char*, std::string SourceBinding::*> binding_strings[] = {
    {"canonical_target_rel", &SourceBinding::canonical_target_rel},
    {"package_id", &SourceBinding::package_id},
    {"repo_slug", &SourceBinding::repo_slug},
    {"confirmed_local_sha256", &SourceBinding::confirmed_local_sha256},
    {"original_package_id", &SourceBinding::original_package_id},
    {"original_repo_slug", &SourceBinding::original_repo_slug},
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

HashEntries load_hashes(const std::filesystem::path& path) {
    Json doc(nullptr, yyjson_doc_free);
    yyjson_val* rows = nullptr;
    std::string error;
    HashEntries out;
    if (!load_rows(path, doc, rows, error, kNroParserVersion)) return out;
    (void)discard_metadata_predecessor(path, error);
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(rows, i, count, row) {
        auto rel = read_target(row);
        auto sha = normalize_sha256_hex(get_string(row, "sha256"));
        if (rel.empty() || !sha) continue;
        auto& hit = out[rel];
        hit.sha256 = std::move(*sha);
        hit.size = yyjson_get_uint(yyjson_obj_get(row, "file_size"));
        hit.mtime = yyjson_get_sint(yyjson_obj_get(row, "mtime_ticks"));
        auto& n = hit.nro;
        for (auto [name, field] : nro_strings) n.*field = get_string(row, name);
        for (auto [name, field] : nro_flags) n.*field = yyjson_get_bool(yyjson_obj_get(row, name));
        for (auto [name, field] : nro_numbers) n.*field = yyjson_get_uint(yyjson_obj_get(row, name));
        n.file_size = hit.size;
        n.icon_offset = yyjson_get_uint(yyjson_obj_get(row, "icon_offset"));
        n.icon_size = yyjson_get_uint(yyjson_obj_get(row, "icon_size"));
        n.platform = static_cast<NroPlatformTarget>(yyjson_get_uint(yyjson_obj_get(row, "platform")));
        n.error_code = static_cast<NroParseErrorCode>(yyjson_get_uint(yyjson_obj_get(row, "error_code")));
        n.nacp_lang_slot = static_cast<int>(yyjson_get_sint(yyjson_obj_get(row, "nacp_lang_slot")));
    }
    return out;
}

void save_hashes(const std::filesystem::path& path, const HashEntries& hashes) {
    MutableJson doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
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
    (void)save_rows(path, doc, error);
}

std::string_view lower_stem_view(std::string_view path) {
    const auto slash = path.find_last_of('/');
    const auto name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0) return name;
    return name.substr(0, dot);
}

bool matches_identity(const NroMetadata& nro, const CatalogPackageRecord& pkg) {
    if (!nro.valid_nacp || nro.normalized_title.empty()) return false;
    const auto matches = [&](std::string_view title, std::string_view author) {
        return nro.normalized_title == title && nro.normalized_author == author;
    };
    return matches(pkg.normalized_title, pkg.normalized_author) ||
        std::ranges::any_of(pkg.identity_aliases, [&](const auto& alias) {
            return matches(alias.normalized_title, alias.normalized_author);
        });
}

} // namespace

bool SourceBinding::can_restore_upstream() const {
    return !original_package_id.empty() &&
           (package_id != original_package_id || github_repo_id != original_github_repo_id ||
            !equal_ignore_ascii_case(repo_slug, original_repo_slug));
}

bool SourceBindingStore::load(const std::filesystem::path& path, std::string& error) {
    Json doc(nullptr, yyjson_doc_free);
    yyjson_val* rows = nullptr;
    if (!load_rows(path, doc, rows, error)) return false;
    SourceBindingStore loaded;
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(rows, i, count, row) {
        SourceBinding entry;
        for (auto [name, field] : binding_strings) entry.*field = get_string(row, name);
        entry.canonical_target_rel = read_target(row);
        const auto kind = get_string(row, "source_kind");
        if (!valid_source(entry.canonical_target_rel, entry.repo_slug) ||
            (kind != "catalog_package" && kind != "custom_repo") ||
            (kind == "catalog_package" && entry.package_id.empty())) {
            error = "Invalid source in bindings.json";
            return false;
        }
        entry.source_kind = kind == "catalog_package" ? SourceKind::CatalogPackage : SourceKind::CustomRepo;
        entry.github_repo_id = yyjson_get_uint(yyjson_obj_get(row, "github_repo_id"));
        entry.original_github_repo_id = yyjson_get_uint(yyjson_obj_get(row, "original_github_repo_id"));
        entry.confirmed = yyjson_get_bool(yyjson_obj_get(row, "confirmed"));
        entry.reconfirmation_required = yyjson_get_bool(yyjson_obj_get(row, "reconfirmation_required"));
        entry.source_switched_pending_install = yyjson_get_bool(yyjson_obj_get(row, "source_switched_pending_install"));
        loaded.entries.insert_or_assign(entry.canonical_target_rel, std::move(entry));
    }
    if (auto* unbound = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "unbound_targets")) {
        if (!yyjson_is_arr(unbound)) {
            error = "Invalid unbound targets in bindings.json";
            return false;
        }
        yyjson_arr_foreach(unbound, i, count, row) {
            const auto* raw = yyjson_get_str(row);
            const auto target = raw ? normalize_sdmc_relative_path(std::string_view(raw, yyjson_get_len(row))) : std::nullopt;
            if (!target || loaded.entries.contains(*target)) {
                error = "Invalid unbound target in bindings.json";
                return false;
            }
            loaded.unbound_targets.insert(*target);
        }
    }
    if (auto* manual = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "manual_update_targets")) {
        if (!yyjson_is_arr(manual)) {
            error = "Invalid manual update targets in bindings.json";
            return false;
        }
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
    MutableJson doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
    auto* rows = make_rows(doc.get());
    for (const auto& [key, entry] : entries) {
        auto* row = yyjson_mut_arr_add_obj(doc.get(), rows);
        for (auto [name, field] : binding_strings) yyjson_mut_obj_add_strcpy(doc.get(), row, name, (entry.*field).c_str());
        yyjson_mut_obj_add_strcpy(doc.get(), row, "source_kind",
                                 entry.source_kind == SourceKind::CatalogPackage ? "catalog_package" : "custom_repo");
        yyjson_mut_obj_add_uint(doc.get(), row, "github_repo_id", entry.github_repo_id);
        yyjson_mut_obj_add_uint(doc.get(), row, "original_github_repo_id", entry.original_github_repo_id);
        yyjson_mut_obj_add_bool(doc.get(), row, "confirmed", entry.confirmed);
        yyjson_mut_obj_add_bool(doc.get(), row, "reconfirmation_required", entry.reconfirmation_required);
        yyjson_mut_obj_add_bool(doc.get(), row, "source_switched_pending_install", entry.source_switched_pending_install);
    }
    if (!unbound_targets.empty()) {
        auto* unbound = yyjson_mut_obj_add_arr(doc.get(), yyjson_mut_doc_get_root(doc.get()), "unbound_targets");
        for (const auto& target : unbound_targets) yyjson_mut_arr_add_strcpy(doc.get(), unbound, target.c_str());
    }
    if (!manual_update_targets.empty()) {
        auto* manual = yyjson_mut_obj_add_arr(doc.get(), yyjson_mut_doc_get_root(doc.get()), "manual_update_targets");
        for (const auto& target : manual_update_targets) yyjson_mut_arr_add_strcpy(doc.get(), manual, target.c_str());
    }
    return save_rows(path, doc, error);
}

bool CustomRepoStore::load(const std::filesystem::path& path, std::string& error) {
    Json doc(nullptr, yyjson_doc_free);
    yyjson_val* rows = nullptr;
    if (!load_rows(path, doc, rows, error)) return false;
    decltype(entries) loaded;
    std::size_t i, count;
    yyjson_val* row;
    yyjson_arr_foreach(rows, i, count, row) {
        CustomRepoEntry entry;
        for (auto [name, field] : custom_strings) entry.*field = get_string(row, name);
        entry.canonical_target_rel = read_target(row);
        auto type = get_string(row, "type");
        if (!valid_source(entry.canonical_target_rel, entry.repo) || entry.name.empty() ||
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
    MutableJson doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
    auto* rows = make_rows(doc.get());
    for (const auto& [key, entry] : entries) {
        auto* row = yyjson_mut_arr_add_obj(doc.get(), rows);
        for (auto [name, field] : custom_strings) yyjson_mut_obj_add_strcpy(doc.get(), row, name, (entry.*field).c_str());
        yyjson_mut_obj_add_strcpy(doc.get(), row, "type", entry.type == PackageType::Zip ? "zip" : "nro");
        yyjson_mut_obj_add_bool(doc.get(), row, "prerelease", entry.prerelease);
    }
    return save_rows(path, doc, error);
}

std::vector<LocalInventoryItem> discover_local_inventory(
    const std::filesystem::path& root, const std::filesystem::path& hash_cache_path,
    const SourceBindingStore& bindings, const CustomRepoStore& custom_repos,
    const InstallStateStore& state, std::string_view self_nro_rel_path,
    bool force_rehash, const std::function<void(std::size_t, std::size_t)>& progress) {
    std::set<std::string> targets;
    std::map<std::string, std::vector<std::string>> disk_by_lower;
    const auto eligible = [&](const std::string& rel) {
        return is_authorized_v1_nro_target(rel, self_nro_rel_path) && is_eligible_component(rel);
    };
    const auto scan = [&](const auto& visit, const std::filesystem::path& dir, const std::string& prefix, bool descend) -> void {
        std::error_code ec;
        if (!std::filesystem::is_directory(std::filesystem::symlink_status(dir, ec))) return;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const auto filename = it->path().filename().string();
            const auto rel = prefix + filename;
            if (filename.starts_with('.') || is_protected_path(rel, self_nro_rel_path)) continue;
            std::error_code entry_ec;
            const auto status = it->symlink_status(entry_ec);
            if (std::filesystem::is_regular_file(status) && eligible(rel)) {
                if (targets.insert(rel).second) {
                    disk_by_lower[ascii_lower_copy(rel)].push_back(rel);
                }
            }
            if (descend && std::filesystem::is_directory(status)) visit(visit, it->path(), rel + "/", false);
        }
    };
    scan(scan, root / "switch", "switch/", true);

    const auto has_case_sibling = [&](const std::string& rel) {
        const auto it = disk_by_lower.find(ascii_lower_copy(rel));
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
    for (const auto& t : targets) target_lowers.insert(ascii_lower_copy(t));
    const auto add_persisted_target = [&](const std::string& rel) {
        if (targets.contains(rel)) return;
        const std::string low = ascii_lower_copy(rel);
        const auto disk_it = disk_by_lower.find(low);
        if (disk_it != disk_by_lower.end()) {
            if (disk_it->second.size() == 1 && !bindings.entries.contains(disk_it->second.front())) {
                // Single physical file on disk with a case-only spelling difference; do not create a duplicate row.
                return;
            }
            if (disk_it->second.size() > 1) {
                // Distinct physical case-variant files coexist on a case-sensitive host; never conflate.
                targets.insert(rel);
                return;
            }
        }
        if (target_lowers.contains(low)) return;
        targets.insert(rel);
        target_lowers.insert(low);
    };
    for (const auto& [rel, binding] : bindings.entries) add_persisted_target(rel);
    for (const auto& [key, entry] : custom_repos.entries) {
        if (!is_unbound(key.first)) add_persisted_target(key.first);
    }

    auto cached = load_hashes(hash_cache_path);
    HashEntries next;
    std::vector<LocalInventoryItem> out;
    if (progress) progress(0, targets.size());
    for (const auto& rel : targets) {
        const bool fold = !has_case_sibling(rel);
        LocalInventoryItem local;
        local.entry.id = rel;
        local.entry.canonical_target_rel = rel;
        local.entry.name = std::filesystem::path(rel).stem().string();
        const auto path = resolve_sdmc_path(rel, root);
        std::error_code ec;
        local.installed = eligible(rel) && has_safe_sdmc_path(path, root) &&
                          std::filesystem::is_regular_file(path, ec);
        if (local.installed) {
            const auto size = std::filesystem::file_size(path, ec);
            if (!ec) {
                const auto time = std::filesystem::last_write_time(path, ec);
                const auto ticks = static_cast<std::int64_t>(time.time_since_epoch().count());
                if (!ec) {
                    auto previous = cached.find(rel);
                    if (previous == cached.end() && fold) {
                        for (auto it = cached.begin(); it != cached.end(); ++it) {
                            if (equal_ignore_ascii_case(it->first, rel)) {
                                previous = it;
                                break;
                            }
                        }
                    }
                    if (!force_rehash && previous != cached.end() &&
                        previous->second.size == size && previous->second.mtime == ticks) {
                        next.emplace(rel, previous->second);
                    } else {
                        HashEntry entry{size, ticks, {}, parse_nro_file(path)};
                        std::string error;
                        if (sha256_file(path, entry.sha256, error)) next.emplace(rel, std::move(entry));
                    }
                }
            }
            if (const auto found = next.find(rel); found != next.end()) {
                local.disk_sha256 = found->second.sha256;
                local.nro = found->second.nro;
                if (local.nro.valid_nacp) {
                    local.effective_local_version = local.nro.display_version;
                    if (!local.nro.title.empty()) local.entry.name = local.nro.title;
                }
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
    const bool hashes_unchanged = next.size() == cached.size() &&
        std::equal(next.begin(), next.end(), cached.begin(), [](const auto& a, const auto& b) {
            return a.first == b.first && a.second.size == b.second.size &&
                   a.second.mtime == b.second.mtime && a.second.sha256 == b.second.sha256;
        });
    if (!hashes_unchanged && (!next.empty() || !cached.empty())) save_hashes(hash_cache_path, next);
    std::ranges::stable_sort(out, std::greater{}, &LocalInventoryItem::installed);
    return out;
}

const CatalogPackageRecord* find_catalog_package(const CatalogSnapshot* snapshot, std::string_view package_id) {
    if (!snapshot) return nullptr;
    const auto it = std::ranges::find(snapshot->packages, package_id, &CatalogPackageRecord::package_id);
    return it == snapshot->packages.end() ? nullptr : &*it;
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
        const auto stem = lower_stem_view(local.entry.canonical_target_rel);
        for (const auto& pkg : snapshot->packages) {
            if (!local.disk_sha256.empty() && local.disk_sha256 == catalog_nro_sha256(pkg)) {
                exact.push_back(pkg);
            }
            if (matches_identity(local.nro, pkg)) {
                nacp.push_back(pkg);
            }
            if (equal_ignore_ascii_case(stem, lower_stem_view(pkg.asset.name)) ||
                equal_ignore_ascii_case(stem, lower_stem_view(pkg.default_target_rel))) {
                filename.push_back(pkg);
            }
        }
        std::ranges::sort(exact, {}, &CatalogPackageRecord::package_id);
        std::ranges::sort(nacp, {}, &CatalogPackageRecord::package_id);
        std::ranges::sort(filename, {}, &CatalogPackageRecord::package_id);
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
            if (exact.empty() && nacp.empty()) {
                append_unique(filename);
            }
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

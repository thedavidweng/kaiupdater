#include "kaiupdater/install_state.hpp"

#include "kaiupdater/fs_utils.hpp"
#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/sha256.hpp"

namespace kaiupdater {

namespace {

std::string target_key(std::string_view key) {
    const auto separator = key.find('|');
    if (separator != std::string_view::npos) key.remove_prefix(separator + 1);
    return normalize_sdmc_relative_path(key).value_or("");
}

constexpr std::pair<const char*, std::string InstallationRecord::*> record_strings[] = {
    {"repo", &InstallationRecord::repo},
    {"target_path", &InstallationRecord::target_path},
    {"package_id", &InstallationRecord::package_id},
    {"nacp_version", &InstallationRecord::nacp_version},
    {"release_tag", &InstallationRecord::release_tag},
    {"asset_name", &InstallationRecord::asset_name},
    {"installed_sha256", &InstallationRecord::installed_sha256},
};

constexpr std::pair<const char*, std::uint64_t InstallationRecord::*> record_numbers[] = {
    {"github_repo_id", &InstallationRecord::github_repo_id},
    {"release_id", &InstallationRecord::release_id},
    {"asset_id", &InstallationRecord::asset_id},
    {"installed_at", &InstallationRecord::installed_at},
};

} // namespace

bool InstallStateStore::load(const std::filesystem::path& path, std::string& out_error) {
    records_.clear();
    needs_migration_ = false;
    const MetadataReconcileResult reconciled = reconcile_metadata_file(path);
    if (reconciled.presence == MetadataPresence::Unresolved) {
        out_error = reconciled.error.empty()
            ? ("Unresolved state recovery metadata for " + path.string())
            : reconciled.error;
        return false;
    }
    if (reconciled.presence == MetadataPresence::Absent) { out_error.clear(); return true; }

    const YyjsonDoc doc = read_json_file_bounded(path, 8u * 1024u * 1024u, out_error, "state.json");
    if (!doc) return false;

    yyjson_val* root = doc.root();
    yyjson_val* recs = yyjson_is_obj(root) ? yyjson_obj_get(root, "records") : nullptr;
    const auto schema = get_u64(root, "schema_version");
    if ((schema != 1 && schema != 2) || !yyjson_is_obj(recs)) { out_error = "Unsupported state.json schema or missing records"; return false; }

    needs_migration_ = schema == 1;
    yyjson_val* key_val = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(recs);
    while ((key_val = yyjson_obj_iter_next(&iter))) {
        yyjson_val* value = yyjson_obj_iter_get_val(key_val);
        if (!yyjson_is_obj(value)) { out_error = "Invalid installation record in state.json"; return false; }
        InstallationRecord rec;
        const std::string_view key(yyjson_get_str(key_val), yyjson_get_len(key_val));
        for (auto [name, field] : record_strings) rec.*field = get_str(value, name);
        for (auto [name, field] : record_numbers) rec.*field = get_u64(value, name);
        if (rec.repo.empty() && key.find('|') != std::string_view::npos) { rec.repo = key.substr(0, key.find('|')); }
        rec.canonical_target_rel = target_key(rec.target_path.empty() ? key : rec.target_path);
        if (rec.canonical_target_rel.empty()) { out_error = "Invalid target in state.json"; return false; }
        needs_migration_ |= key != rec.canonical_target_rel || rec.target_path != rec.canonical_target_rel ||
                            get_str(value, "canonical_target_rel") != rec.canonical_target_rel;

        if (yyjson_val* paths = yyjson_obj_get(value, "installed_paths"); yyjson_is_arr(paths)) {
            std::size_t idx = 0, max = 0;
            yyjson_val* elem = nullptr;
            yyjson_arr_foreach(paths, idx, max, elem) {
                if (yyjson_is_str(elem)) { rec.installed_paths.emplace_back(yyjson_get_str(elem), yyjson_get_len(elem)); }
            }
        }
        const auto previous = records_.find(rec.canonical_target_rel);
        if (previous == records_.end() || rec.installed_at > previous->second.installed_at ||
            (rec.installed_at == previous->second.installed_at &&
             previous->second.installed_sha256.empty() && !rec.installed_sha256.empty())) {
            upsert(std::move(rec));
        }
    }

    if (!discard_metadata_predecessor(path, out_error)) return false;
    out_error.clear();
    return true;
}

bool InstallStateStore::save(const std::filesystem::path& path, std::string& out_error) const {
    if (metadata_sidecar_exists(path)) { out_error = "Unresolved state recovery metadata; refusing to overwrite " + path.string(); return false; }
    InstallStateStore existing;
    std::string existing_err;
    if (!existing.load(path, existing_err)) { out_error = "Refusing to overwrite unreadable state.json: " + existing_err; return false; }

    YyjsonMutDoc doc = YyjsonMutDoc::create();
    if (!doc) { out_error = "Out of memory allocating state.json"; return false; }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_doc_set_root(doc.get(), root);
    yyjson_mut_obj_add_int(doc.get(), root, "schema_version", 2);
    yyjson_mut_val* recs = yyjson_mut_obj_add_obj(doc.get(), root, "records");

    for (const auto& [id, rec] : records_) {
        yyjson_mut_val* obj = yyjson_mut_obj(doc.get());
        yyjson_mut_obj_add(recs, yyjson_mut_strcpy(doc.get(), id.c_str()), obj);
        for (auto [name, field] : record_strings) {
            yyjson_mut_obj_add_strcpy(doc.get(), obj, name, (rec.*field).c_str());
        }
        for (auto [name, field] : record_numbers) {
            yyjson_mut_obj_add_uint(doc.get(), obj, name, rec.*field);
        }
        yyjson_mut_obj_add_strcpy(doc.get(), obj, "canonical_target_rel", id.c_str());
        yyjson_mut_val* arr = yyjson_mut_obj_add_arr(doc.get(), obj, "installed_paths");
        for (const auto& installed : rec.installed_paths) {
            yyjson_mut_arr_add_strcpy(doc.get(), arr, installed.c_str());
        }
    }
    return write_json_doc_atomic(path, doc.get(), out_error);
}

std::optional<InstallationRecord> InstallStateStore::find(const std::string& canonical_target_rel,
                                                          bool allow_case_fold) const {
    const std::string key = target_key(canonical_target_rel);
    const auto it = records_.find(key);
    if (it != records_.end()) return it->second;
    if (!allow_case_fold || key.empty()) return std::nullopt;
    const InstallationRecord* match = nullptr;
    for (const auto& [stored_key, rec] : records_) {
        if (equal_ignore_ascii_case(stored_key, key)) { if (match != nullptr) return std::nullopt; match = &rec; }
    }
    return match ? std::optional<InstallationRecord>(*match) : std::nullopt;
}

void InstallStateStore::upsert(InstallationRecord record, bool replace_case_equivalent) {
    const std::string id = target_key(record.canonical_target_rel.empty() ? record.target_path :
                                     record.canonical_target_rel);
    if (id.empty()) return;
    if (replace_case_equivalent) {
        std::erase_if(records_, [&](const auto& item) {
            return item.first != id && equal_ignore_ascii_case(item.first, id);
        });
    }
    record.canonical_target_rel = id;
    record.target_path = id;
    records_.insert_or_assign(id, std::move(record));
}

void InstallStateStore::remove(const std::string& canonical_target_rel, bool remove_case_equivalent) {
    const std::string key = target_key(canonical_target_rel);
    records_.erase(key);
    if (remove_case_equivalent && !key.empty()) {
        std::erase_if(records_, [&](const auto& item) {
            return equal_ignore_ascii_case(item.first, key);
        });
    }
}

void InstallStateStore::merge_missing_from(const InstallStateStore& other) {
    for (const auto& [id, rec] : other.records_) {
        if (records_.find(id) == records_.end()) records_.emplace(id, rec);
    }
}

std::vector<LocalInventoryItem> inspect_local_inventory(
    const std::vector<RepositoryEntry>& entries,
    InstallStateStore& state,
    const std::filesystem::path& sdmc_root,
    bool persist_invalidations) {
    std::vector<LocalInventoryItem> out;
    out.reserve(entries.size());

    for (const auto& entry : entries) {
        LocalInventoryItem item;
        item.entry = entry;

        const std::filesystem::path local_path =
            resolve_sdmc_path(entry.canonical_target_rel, sdmc_root);
        std::error_code ec;
        item.installed = std::filesystem::is_regular_file(local_path, ec);

        const auto stored = state.find(entry.canonical_target_rel);
        if (!item.installed) {
            if (stored.has_value()) { item.state_invalidated_externally = true; if (persist_invalidations) state.remove(entry.canonical_target_rel); }
            out.push_back(std::move(item));
            continue;
        }

        item.nro = parse_nro_file(local_path);
        std::string hash_err;
        (void)sha256_file(local_path, item.disk_sha256, hash_err);

        if (stored.has_value()) {
            if (!item.disk_sha256.empty() &&
                !stored->installed_sha256.empty() &&
                item.disk_sha256 == stored->installed_sha256) {
                item.state_valid = true;
                item.record = stored;
            } else {
                item.state_invalidated_externally = true;
                if (persist_invalidations) state.remove(entry.canonical_target_rel);
            }
        }

        if (item.nro.valid_nacp) item.effective_local_version = item.nro.display_version;
        out.push_back(std::move(item));
    }

    return out;
}

} // namespace kaiupdater

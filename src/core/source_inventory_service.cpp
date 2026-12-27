#include "kaiupdater/source_inventory_service.hpp"

#include <algorithm>
#include <ctime>
#include <unordered_set>
#include <utility>

#include "kaiupdater/json_helpers.hpp"

namespace kaiupdater {

class SourceInventoryService::CaseFoldCache {
public:
    bool allow_case_fold(const std::filesystem::path& sdmc_root, std::string_view canonical_rel) {
        const std::string memo_key = to_lower_ascii(canonical_rel);
        if (const auto it = fold_memo_.find(memo_key); it != fold_memo_.end()) return it->second;
        const bool allow = count_matches(sdmc_root, canonical_rel) <= 1;
        fold_memo_.emplace(memo_key, allow);
        return allow;
    }

private:
    struct DirEntry {
        std::string name;
        bool is_dir = false;
        bool is_regular = false;
    };

    const std::vector<DirEntry>& directory_entries(const std::filesystem::path& dir) {
        const auto key = dir.lexically_normal().string();
        if (const auto it = directories_.find(key); it != directories_.end()) return it->second;
        auto& out = directories_.try_emplace(key).first->second;
        std::error_code ec;
        const auto dir_status = std::filesystem::symlink_status(dir, ec);
        if (ec || !std::filesystem::is_directory(dir_status)) return out;
        for (std::filesystem::directory_iterator it_dir(dir, ec), end; !ec && it_dir != end; it_dir.increment(ec)) {
            std::error_code entry_ec;
            const auto st = it_dir->symlink_status(entry_ec);
            if (entry_ec || std::filesystem::is_symlink(st)) continue;
            out.push_back({it_dir->path().filename().string(),
                           std::filesystem::is_directory(st), std::filesystem::is_regular_file(st)});
        }
        return out;
    }

    std::size_t count_matches(const std::filesystem::path& sdmc_root, std::string_view canonical_rel) {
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
            for (const auto& entry : directory_entries(dir)) {
                if (!equal_ignore_ascii_case(entry.name, segs[depth])) continue;
                if (depth + 1 == segs.size()) {
                    if (entry.is_regular) ++count;
                } else if (entry.is_dir) {
                    self(self, dir / entry.name, depth + 1);
                }
            }
        };
        walk(walk, sdmc_root, 0);
        return count;
    }

    std::unordered_map<std::string, std::vector<DirEntry>> directories_;
    std::unordered_map<std::string, bool> fold_memo_;
};

class SourceInventoryService::InventoryLookupIndex {
public:
    InventoryLookupIndex(const SourceBindingStore& bindings, const CustomRepoStore& custom_repos) {
        bindings_exact_.reserve(bindings.entries.size());
        bindings_lower_.reserve(bindings.entries.size());
        for (const auto& [key, binding] : bindings.entries) {
            bindings_exact_.emplace(key, &binding);
            bindings_lower_[to_lower_ascii(key)].push_back({&key, &binding});
        }
        unbound_ = build_target_index(bindings.unbound_targets);
        manual_ = build_target_index(bindings.manual_update_targets);
        rebuild_custom(custom_repos);
    }

    const SourceBinding* find_binding(const std::string& rel, bool allow_case_fold) const {
        if (const auto it = bindings_exact_.find(rel); it != bindings_exact_.end()) return it->second;
        if (!allow_case_fold) return nullptr;
        const auto rows = bindings_lower_.find(to_lower_ascii(rel));
        if (rows == bindings_lower_.end() || rows->second.size() != 1) return nullptr;
        return rows->second.front().value;
    }

    bool target_in_unbound(const std::string& rel, bool allow_case_fold) const {
        return target_in(unbound_, rel, allow_case_fold);
    }

    bool target_in_manual(const std::string& rel, bool allow_case_fold) const {
        return target_in(manual_, rel, allow_case_fold);
    }

    const CustomRepoEntry* find_custom(const std::string& rel, std::string_view repo_slug,
                                       bool allow_case_fold) const {
        if (const auto exact = custom_exact_.find(custom_exact_key(rel, repo_slug));
            exact != custom_exact_.end()) {
            return exact->second;
        }
        const auto rows = custom_lower_.find(to_lower_ascii(rel));
        if (rows == custom_lower_.end()) return nullptr;
        const CustomRepoEntry* match = nullptr;
        for (const auto& row : rows->second) {
            const bool target_match = row.key->first == rel ||
                (allow_case_fold && equal_ignore_ascii_case(row.key->first, rel));
            if (!target_match || !equal_ignore_ascii_case(row.key->second, repo_slug)) continue;
            if (match != nullptr) return nullptr;
            match = row.value;
        }
        return match;
    }

    bool has_custom_target(const std::string& rel, bool allow_case_fold) const {
        const auto rows = custom_lower_.find(to_lower_ascii(rel));
        if (rows == custom_lower_.end()) return false;
        if (allow_case_fold) return !rows->second.empty();
        return std::ranges::any_of(rows->second, [&](const auto& row) { return row.key->first == rel; });
    }

    bool has_custom_case_variant(const std::string& rel) const {
        const auto rows = custom_lower_.find(to_lower_ascii(rel));
        return rows != custom_lower_.end() &&
            std::ranges::any_of(rows->second, [&](const auto& row) { return row.key->first != rel; });
    }

    void rebuild_custom(const CustomRepoStore& custom_repos) {
        custom_exact_.clear();
        custom_lower_.clear();
        custom_exact_.reserve(custom_repos.entries.size());
        custom_lower_.reserve(custom_repos.entries.size());
        for (const auto& [key, entry] : custom_repos.entries) {
            custom_exact_.emplace(custom_exact_key(key.first, key.second), &entry);
            custom_lower_[to_lower_ascii(key.first)].push_back({&key, &entry});
        }
    }

    void erase_unbound_target(std::set<std::string>& targets, const std::string& rel, bool allow_case_fold) {
        erase_target(targets, unbound_, rel, allow_case_fold);
    }

    void canonicalize_manual_target(std::set<std::string>& targets, const std::string& rel) {
        if (!target_in(manual_, rel, true)) return;
        for (const auto& key : matching_target_keys(manual_, rel, true)) erase_target_key(targets, manual_, key);
        insert_target_key(targets, manual_, rel);
    }

    void erase_binding_case_variants(SourceBindingStore& bindings, const std::string& rel) {
        const auto rows = bindings_lower_.find(to_lower_ascii(rel));
        if (rows == bindings_lower_.end()) return;
        std::vector<std::string> keys;
        for (const auto& row : rows->second) {
            if (*row.key != rel) keys.push_back(*row.key);
        }
        for (const auto& key : keys) erase_binding_key(bindings, key);
    }

    void upsert_binding(SourceBindingStore& bindings, const std::string& rel, const SourceBinding& binding) {
        auto [it, inserted] = bindings.entries.insert_or_assign(rel, binding);
        if (!inserted) {
            bindings_exact_[rel] = &it->second;
            auto& rows = bindings_lower_[to_lower_ascii(rel)];
            if (std::ranges::none_of(rows, [&](const auto& row) { return *row.key == rel; })) {
                rows.push_back({&it->first, &it->second});
            }
            return;
        }
        bindings_exact_.emplace(rel, &it->second);
        bindings_lower_[to_lower_ascii(rel)].push_back({&it->first, &it->second});
    }

private:
    struct BindingRow {
        const std::string* key = nullptr;
        const SourceBinding* value = nullptr;
    };
    struct CustomRow {
        const std::pair<std::string, std::string>* key = nullptr;
        const CustomRepoEntry* value = nullptr;
    };
    struct TargetSetIndex {
        std::unordered_set<std::string> exact;
        std::unordered_map<std::string, std::vector<const std::string*>> lower;
    };

    static TargetSetIndex build_target_index(const std::set<std::string>& targets) {
        TargetSetIndex index;
        index.exact.reserve(targets.size());
        index.lower.reserve(targets.size());
        for (const auto& target : targets) {
            index.exact.insert(target);
            index.lower[to_lower_ascii(target)].push_back(&target);
        }
        return index;
    }

    static bool target_in(const TargetSetIndex& index, const std::string& rel, bool allow_case_fold) {
        if (index.exact.contains(rel)) return true;
        return allow_case_fold && index.lower.contains(to_lower_ascii(rel));
    }

    static std::vector<std::string> matching_target_keys(const TargetSetIndex& index, const std::string& rel,
                                                         bool allow_case_fold) {
        std::vector<std::string> keys;
        if (!allow_case_fold) {
            if (index.exact.contains(rel)) keys.push_back(rel);
            return keys;
        }
        if (const auto rows = index.lower.find(to_lower_ascii(rel)); rows != index.lower.end()) {
            keys.reserve(rows->second.size());
            for (const auto* key : rows->second) keys.push_back(*key);
        }
        return keys;
    }

    static void erase_target_key(std::set<std::string>& targets, TargetSetIndex& index, const std::string& key) {
        index.exact.erase(key);
        if (const auto rows = index.lower.find(to_lower_ascii(key)); rows != index.lower.end()) {
            std::erase_if(rows->second, [&](const std::string* row) { return *row == key; });
            if (rows->second.empty()) index.lower.erase(rows);
        }
        targets.erase(key);
    }

    static void erase_target(std::set<std::string>& targets, TargetSetIndex& index, const std::string& rel,
                             bool allow_case_fold) {
        for (const auto& key : matching_target_keys(index, rel, allow_case_fold)) {
            erase_target_key(targets, index, key);
        }
    }

    static void insert_target_key(std::set<std::string>& targets, TargetSetIndex& index, const std::string& key) {
        auto [it, inserted] = targets.insert(key);
        if (!inserted) return;
        index.exact.insert(key);
        index.lower[to_lower_ascii(key)].push_back(&*it);
    }

    static std::string custom_exact_key(std::string_view rel, std::string_view repo_slug) {
        std::string key = std::to_string(rel.size());
        key.push_back(':');
        key.append(rel);
        key.push_back('\x1f');
        key.append(repo_slug);
        return key;
    }

    void erase_binding_key(SourceBindingStore& bindings, const std::string& key) {
        bindings_exact_.erase(key);
        if (const auto rows = bindings_lower_.find(to_lower_ascii(key)); rows != bindings_lower_.end()) {
            std::erase_if(rows->second, [&](const auto& row) { return *row.key == key; });
            if (rows->second.empty()) bindings_lower_.erase(rows);
        }
        bindings.entries.erase(key);
    }

    std::unordered_map<std::string, const SourceBinding*> bindings_exact_;
    std::unordered_map<std::string, std::vector<BindingRow>> bindings_lower_;
    TargetSetIndex unbound_;
    TargetSetIndex manual_;
    std::unordered_map<std::string, const CustomRepoEntry*> custom_exact_;
    std::unordered_map<std::string, std::vector<CustomRow>> custom_lower_;
};

namespace {

std::string format_rate_limit(const RateLimitInfo& rl) {
    if (rl.limit <= 0 || rl.remaining < 0) return {};
    return std::to_string(rl.remaining) + " / " + std::to_string(rl.limit) + " left";
}

bool catalog_matches_repo(const CatalogPackageRecord& pkg, std::string_view repo) {
    const auto source = parse_github_source(pkg.repo_slug);
    return source && source->repo_slug == repo;
}

bool custom_target_eligible(const RepositoryEntry& entry, std::string_view self) {
    return is_eligible_repo(entry.repo) && is_eligible_component(entry.canonical_target_rel) &&
           is_authorized_v1_nro_target(entry.canonical_target_rel, self);
}

template<typename Associative, typename KeyOf>
std::size_t erase_case_folded_keys(Associative& entries, const std::string& rel, bool include_exact, KeyOf key_of) {
    return std::erase_if(entries, [&](const auto& item) {
        const auto& key = key_of(item);
        return (include_exact || key != rel) && equal_ignore_ascii_case(key, rel);
    });
}

const SourceBinding* find_binding_entry(const SourceBindingStore& store, const std::string& rel, bool allow_case_fold) {
    if (const auto it = store.entries.find(rel); it != store.entries.end()) return &it->second;
    if (!allow_case_fold) return nullptr;
    const SourceBinding* match = nullptr;
    for (const auto& [k, entry] : store.entries) {
        if (equal_ignore_ascii_case(k, rel)) {
            if (match != nullptr) return nullptr;
            match = &entry;
        }
    }
    return match;
}

bool target_in_set(const std::set<std::string>& targets, const std::string& rel, bool allow_case_fold) {
    if (targets.contains(rel)) return true;
    if (!allow_case_fold) return false;
    return std::ranges::any_of(targets, [&](const auto& k) { return equal_ignore_ascii_case(k, rel); });
}

std::size_t erase_target_from_set(std::set<std::string>& targets, const std::string& rel, bool allow_case_fold) {
    if (!allow_case_fold) return targets.erase(rel);
    return erase_case_folded_keys(targets, rel, true, [](const auto& key) -> const auto& { return key; });
}

using CustomRepoEntries = std::map<std::pair<std::string, std::string>, CustomRepoEntry>;

bool rekey_custom_entries_to_target(CustomRepoEntries& entries, const std::string& rel) {
    std::vector<CustomRepoEntry> rekeyed;
    for (auto it = entries.begin(); it != entries.end();) {
        if (it->first.first != rel && equal_ignore_ascii_case(it->first.first, rel)) {
            CustomRepoEntry moved = std::move(it->second);
            moved.canonical_target_rel = rel;
            moved.id = rel;
            moved.target = rel;
            rekeyed.push_back(std::move(moved));
            it = entries.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& moved : rekeyed) entries.try_emplace({rel, moved.repo}, std::move(moved));
    return !rekeyed.empty();
}

std::size_t erase_custom_entries_for_target(CustomRepoEntries& entries, const std::string& rel,
                                            bool allow_case_fold) {
    if (!allow_case_fold) {
        return std::erase_if(entries, [&](const auto& item) { return item.first.first == rel; });
    }
    return erase_case_folded_keys(entries, rel, true,
                                  [](const auto& item) -> const auto& { return item.first.first; });
}

auto find_custom_entry_it(auto& entries, const std::string& rel, std::string_view repo_slug, bool allow_case_fold) {
    if (const auto exact = entries.find({rel, std::string(repo_slug)}); exact != entries.end()) return exact;
    auto match = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const bool target_match = it->first.first == rel ||
            (allow_case_fold && equal_ignore_ascii_case(it->first.first, rel));
        if (target_match && equal_ignore_ascii_case(it->first.second, repo_slug)) {
            if (match != entries.end()) return entries.end();
            match = it;
        }
    }
    return match;
}

const CatalogPackageRecord* find_unique_catalog_package_by_repo(const CatalogSnapshot* snapshot,
                                                                std::string_view repo_slug, std::string& out_error) {
    const CatalogPackageRecord* pkg = nullptr;
    if (!snapshot) return nullptr;
    for (const auto& candidate : snapshot->packages) {
        if (!catalog_matches_repo(candidate, repo_slug)) continue;
        if (pkg) {
            out_error = "Multiple catalog packages use that repository.";
            return pkg;
        }
        pkg = &candidate;
    }
    return pkg;
}

DownloadProgressFn make_install_progress_cb(std::size_t step, std::size_t total_steps, std::string app_name,
                                            std::atomic<bool>* cancel, std::function<void(WorkerEvent)> sink) {
    return [step, total_steps, app_name = std::move(app_name), cancel, sink = std::move(sink)](
               std::uint64_t bytes, std::uint64_t total) {
        WorkerEvent progress;
        progress.kind = WorkerEvent::Kind::InstallProgress;
        progress.index = step;
        progress.total_count = total_steps;
        progress.bytes = bytes;
        progress.total_bytes = total;
        progress.text = app_name;
        sink(std::move(progress));
        return !cancel->load(std::memory_order_relaxed);
    };
}

} // namespace

SourceInventoryService::SourceInventoryService(HttpClient& http, std::filesystem::path sdmc_root,
                                               IconDecoderFn icon_decoder, std::string self_nro_rel_path,
                                               std::function<std::uint64_t()> clock_fn,
                                               std::atomic<bool>* cancel_requested, EventSink sink)
    : http_(http), sdmc_root_(std::move(sdmc_root)), icon_decoder_(std::move(icon_decoder)),
      self_nro_rel_path_(std::move(self_nro_rel_path)), clock_fn_(std::move(clock_fn)),
      cancel_requested_(cancel_requested), sink_(std::move(sink)), catalog_(http, config_path("")) {}

std::uint64_t SourceInventoryService::now_epoch() const {
    if (clock_fn_) return clock_fn_();
    const std::time_t now = std::time(nullptr);
    return now > 0 ? static_cast<std::uint64_t>(now) : 0;
}

std::filesystem::path SourceInventoryService::config_path(std::string_view filename) const {
    return resolve_sdmc_path("config/kaiupdater", sdmc_root_) / filename;
}

const CatalogSnapshot* SourceInventoryService::snapshot() const {
    return catalog_.snapshot() ? &*catalog_.snapshot() : nullptr;
}

bool SourceInventoryService::load_sources(std::string& error) {
    if (!bindings_.load(config_path("bindings.json"), error) ||
        !custom_repos_.load(config_path("custom_repos.json"), error)) return false;
    CaseFoldCache case_cache;
    if (std::erase_if(custom_repos_.entries, [&](const auto& item) {
            const bool fold = case_cache.allow_case_fold(sdmc_root_, item.first.first);
            return target_in_set(bindings_.unbound_targets, item.first.first, fold);
        }) != 0 && !custom_repos_.save(config_path("custom_repos.json"), error)) return false;
    std::error_code ec;
    const auto legacy = config_path("repos.json");
    if (!std::filesystem::exists(legacy, ec)) {
        if (ec) error = "Couldn't read your saved app sources: " + ec.message();
        return !ec;
    }

    std::vector<RepositoryEntry> entries;
    if (!load_repos_json(legacy, entries, error)) return false;
    bool custom_changed = false;
    bool bindings_changed = false;
    for (const auto& entry : entries) {
        const auto& rel = entry.canonical_target_rel;
        const bool fold = case_cache.allow_case_fold(sdmc_root_, rel);
        if (find_binding_entry(bindings_, rel, fold) != nullptr ||
            target_in_set(bindings_.unbound_targets, rel, fold)) continue;
        custom_changed |= custom_repos_.entries.try_emplace({rel, entry.repo}, entry).second;
        SourceBinding binding;
        binding.canonical_target_rel = rel;
        binding.repo_slug = entry.repo;
        binding.confirmed = true;
        if (const auto rec = state_.find(rel, fold);
            rec && equal_ignore_ascii_case(rec->repo, entry.repo) && !rec->installed_sha256.empty()) {
            binding.confirmed_local_sha256 = rec->installed_sha256;
        }
        bindings_changed |= bindings_.entries.emplace(rel, std::move(binding)).second;
    }
    // Publish definitions before bindings so an interrupted migration can be retried.
    return (!custom_changed || custom_repos_.save(config_path("custom_repos.json"), error)) &&
           (!bindings_changed || bindings_.save(config_path("bindings.json"), error));
}

bool SourceInventoryService::set_binding(const SourceBinding& binding, const CustomRepoEntry* custom,
                                         std::string& error,
                                         CaseFoldCache* case_cache,
                                         InventoryLookupIndex* lookup_index) {
    const auto& rel = binding.canonical_target_rel;
    const bool fold = case_cache ? case_cache->allow_case_fold(sdmc_root_, rel)
                                 : count_physical_case_matches(sdmc_root_, rel) <= 1;
    bool custom_rekey_needed = false;
    if (fold) {
        custom_rekey_needed = lookup_index ? lookup_index->has_custom_case_variant(rel)
            : std::ranges::any_of(custom_repos_.entries, [&](const auto& item) {
                return item.first.first != rel && equal_ignore_ascii_case(item.first.first, rel);
            });
    }
    if (custom_rekey_needed || custom) {
        auto updated = custom_repos_;
        bool changed = false;
        if (custom_rekey_needed) changed = rekey_custom_entries_to_target(updated.entries, rel);
        if (custom) {
            std::erase_if(updated.entries, [&](const auto& item) {
                return item.first.first == rel && equal_ignore_ascii_case(item.first.second, custom->repo);
            });
            CustomRepoEntry stored = *custom;
            stored.canonical_target_rel = rel;
            stored.id = rel;
            stored.target = rel;
            updated.entries.insert_or_assign({rel, stored.repo}, std::move(stored));
            changed = true;
        }
        if (changed) {
            if (!updated.save(config_path("custom_repos.json"), error)) return false;
            custom_repos_ = std::move(updated);
            if (lookup_index) lookup_index->rebuild_custom(custom_repos_);
        }
    }

    if (defer_binding_saves_) {
        if (lookup_index) {
            lookup_index->erase_unbound_target(bindings_.unbound_targets, rel, fold);
            if (fold) {
                lookup_index->erase_binding_case_variants(bindings_, rel);
                lookup_index->canonicalize_manual_target(bindings_.manual_update_targets, rel);
            }
            lookup_index->upsert_binding(bindings_, rel, binding);
        } else {
            erase_target_from_set(bindings_.unbound_targets, rel, fold);
            if (fold) {
                erase_case_folded_keys(bindings_.entries, rel, false,
                                       [](const auto& item) -> const auto& { return item.first; });
                if (erase_target_from_set(bindings_.manual_update_targets, rel, true) != 0) {
                    bindings_.manual_update_targets.insert(rel);
                }
            }
            bindings_.entries.insert_or_assign(rel, binding);
        }
        bindings_dirty_ = true;
        return true;
    }

    auto updated = bindings_;
    erase_target_from_set(updated.unbound_targets, rel, fold);
    if (fold) {
        erase_case_folded_keys(updated.entries, rel, false,
                               [](const auto& item) -> const auto& { return item.first; });
        if (erase_target_from_set(updated.manual_update_targets, rel, true) != 0) {
            updated.manual_update_targets.insert(rel);
        }
    }
    updated.entries.insert_or_assign(rel, binding);
    if (!updated.save(config_path("bindings.json"), error)) return false;
    bindings_ = std::move(updated);
    return true;
}

bool SourceInventoryService::flush_bindings(std::string& error) {
    if (!bindings_dirty_) return true;
    if (!bindings_.save(config_path("bindings.json"), error)) return false;
    bindings_dirty_ = false;
    return true;
}

void SourceInventoryService::publish_inventory(WorkerEvent::Kind kind, bool ok, std::string text,
                                               std::optional<std::size_t> focus_index) {
    WorkerEvent event;
    event.kind = kind;
    event.focus_index = focus_index;
    event.ok = ok;
    event.text = std::move(text);
    event.rate_limit_label = format_rate_limit(cache_.rate_limit());
    event.recovery_required = recovery_required_;
    event.apps = apps_;
    event.icons = icons_;
    sink_(std::move(event));
}

void SourceInventoryService::handle_load_inventory() {
    std::string error;
    (void)load_app_config_json(config_path("config.json"), config_, error);
    (void)cache_.load(config_path("cache.json"), error);
    const auto state_path = config_path("state.json");
    const bool state_loaded = state_.load(state_path, error);
    std::string state_error = state_loaded ? "" : error;
    TransactionInstaller installer(sdmc_root_, self_nro_rel_path_);
    const auto recovery = installer.recover_pending_transactions(&state_, &state_path);
    recovery_required_ = !state_loaded || recovery.recovery_required || installer.has_unresolved_journal();
    if (!recovery_required_ && state_.needs_migration() && !state_.save(state_path, state_error)) {
        recovery_required_ = true;
    }
    (void)catalog_.load_best_available_snapshot();
    sources_loaded_ = load_sources(error);
    if (sources_loaded_) {
        rebuild_inventory(false, false, {}, false, true);
    } else {
        apps_.clear();
        icons_.clear();
    }
    std::string banner = !sources_loaded_ ? error : recovery.summary;
    if (recovery_required_) banner = "Recovery needed: " + (state_error.empty() ? recovery.error : state_error);
    publish_inventory(WorkerEvent::Kind::InventoryLoaded, sources_loaded_, std::move(banner));
}

SourceInventoryService::CustomResolution SourceInventoryService::resolve_custom_release(
    const LocalInventoryItem& local, const SourceBinding* binding, bool check_custom, bool force_refresh,
    bool user_manual, const CatalogManualUpdate* manual_policy, bool invalid_local, bool fold,
    std::unordered_map<std::string, ReleaseFetchResult>& fetches, const ManagedAppStatus& base,
    const InventoryLookupIndex& lookup_index) {
    CustomResolution out;
    const auto& rel = local.entry.canonical_target_rel;
    if (invalid_local || !binding || binding->source_kind != SourceKind::CustomRepo) return out;
    const auto* custom_entry = lookup_index.find_custom(rel, binding->repo_slug, fold);
    if (!custom_entry) return out;
    auto configured = local;
    configured.entry = *custom_entry;
    configured.entry.canonical_target_rel = rel;
    configured.entry.id = rel;
    configured.entry.target = rel;
    if (local.installed && !local.nro.title.empty()) configured.entry.name = local.entry.name;
    ManagedAppStatus custom_status;
    custom_status.local = configured;
    custom_status.protected_target = base.protected_target;
    custom_status.unauthorized_target = base.unauthorized_target;
    custom_status.auto_batch_eligible = false;
    const auto key = GitHubClient::make_cache_key(configured.entry);
    if (!custom_target_eligible(configured.entry, self_nro_rel_path_)) {
        custom_status = resolve_app_status(configured, {}, self_nro_rel_path_);
    } else if (const auto fetched = fetches.find(key); fetched != fetches.end()) {
        custom_status = resolve_app_status(configured, fetched->second, self_nro_rel_path_);
    } else if (check_custom && !user_manual && !manual_policy &&
               !cancel_requested_->load(std::memory_order_relaxed)) {
        GitHubClient gh(http_);
        const auto fetch = gh.fetch_release(configured.entry, config_, cache_, now_epoch(), force_refresh, cancel_requested_);
        fetches.emplace(key, fetch);
        custom_status = resolve_app_status(configured, fetch, self_nro_rel_path_);
    } else if (const auto cached = cache_.find(key)) {
        ReleaseFetchResult fetch;
        fetch.status = ReleaseFetchStatus::NotModifiedFromCache;
        fetch.freshness = ReleaseFreshness::StaleCache;
        fetch.from_cache = true;
        fetch.release = cached->release;
        custom_status = resolve_app_status(configured, fetch, self_nro_rel_path_);
    } else {
        custom_status.catalog_status = CatalogAppStatus::UpdateCheckFailed;
        custom_status.status_detail = "Press X to check this custom repository.";
    }
    if (custom_status.selected_asset && custom_status.local.entry.type == PackageType::Nro &&
        !custom_status.selected_asset->sha256_digest.empty()) {
        out.verified_nro_sha256 = custom_status.selected_asset->sha256_digest;
    }
    out.status = std::move(custom_status);
    return out;
}

const SourceBinding* SourceInventoryService::reconcile_binding_identity(
    const LocalInventoryItem& local, const SourceBinding* binding, bool invalid_local, bool fold,
    const LocalIdentification& identified, const CustomResolution& custom, std::string& binding_error,
    CaseFoldCache& case_cache,
    InventoryLookupIndex& lookup_index) {
    const auto& rel = local.entry.canonical_target_rel;
    if (!binding && !lookup_index.target_in_unbound(rel, fold) &&
        identified.level == IdentificationLevel::ExactSha256 && identified.candidates.size() == 1) {
        const auto exact = make_catalog_binding(local, identified.candidates.front());
        if (set_binding(exact, nullptr, binding_error, &case_cache, &lookup_index)) {
            binding = lookup_index.find_binding(rel, fold);
        }
    }

    if (!invalid_local && binding && local.installed) {
        const auto* bound_pkg = binding->source_kind == SourceKind::CatalogPackage
            ? find_catalog_package(snapshot(), binding->package_id) : nullptr;
        const bool matches_verified_bound = binding->source_kind == SourceKind::CatalogPackage
            ? (bound_pkg && binding_matches_verified_catalog(*binding, *bound_pkg, local))
            : (!custom.verified_nro_sha256.empty() && local.disk_sha256 == custom.verified_nro_sha256);
        const bool externally_changed = binding_externally_changed(*binding, local);

        if (identified.identity_conflict && externally_changed && !binding->reconfirmation_required) {
            auto updated = *binding;
            updated.canonical_target_rel = rel;
            updated.reconfirmation_required = true;
            if (set_binding(updated, nullptr, binding_error, &case_cache, &lookup_index)) {
                binding = lookup_index.find_binding(rel, fold);
            }
        } else if (!identified.identity_conflict && matches_verified_bound &&
                   (binding->reconfirmation_required || binding->confirmed_local_sha256 != local.disk_sha256 ||
                    binding->source_switched_pending_install)) {
            auto updated = *binding;
            updated.canonical_target_rel = rel;
            updated.reconfirmation_required = false;
            updated.source_switched_pending_install = false;
            updated.confirmed_local_sha256 = local.disk_sha256;
            if (set_binding(updated, nullptr, binding_error, &case_cache, &lookup_index)) {
                binding = lookup_index.find_binding(rel, fold);
            }
        }
    }
    return binding;
}

void SourceInventoryService::finalize_app_status(ManagedAppStatus& app, const LocalInventoryItem& local,
                                                 const SourceBinding* binding, bool fold,
                                                 bool user_manual, const CatalogManualUpdate* manual_policy,
                                                 const LocalIdentification& identified, CustomResolution& custom,
                                                 const std::string& binding_error,
                                                 const InventoryLookupIndex& lookup_index) {
    const auto& rel = local.entry.canonical_target_rel;
    if (app.unauthorized_target || !is_eligible_component(rel)) {
        app.catalog_status = CatalogAppStatus::UnsupportedPackageOrAsset;
        app.status_detail = "Protected or ineligible destination";
    } else if (local.installed && (!local.nro.valid_nro || local.disk_sha256.empty() ||
                                    local.nro.platform != NroPlatformTarget::Switch2)) {
        app.catalog_status = CatalogAppStatus::UnsupportedPackageOrAsset;
        app.status_detail = local.disk_sha256.empty() ? "Couldn't read this app file." :
            !local.nro.valid_nro ? local.nro.error : "Local NRO does not target Switch 2";
    } else if (local.installed && !local.nro.valid_nacp) {
        app.catalog_status = binding ? CatalogAppStatus::UnsupportedPackageOrAsset : CatalogAppStatus::Unidentified;
        app.status_detail = binding ? "This app has no name or version info." :
            "This app has no name or version info. Press A to bind a source.";
    } else if (identified.identity_conflict || (!binding && !identified.candidates.empty()) ||
               (binding && !binding->confirmed)) {
        app.catalog_status = CatalogAppStatus::SourceConfirmationRequired;
        if (identified.identity_conflict) {
            const auto* bound_pkg = (binding && binding->source_kind == SourceKind::CatalogPackage)
                ? find_catalog_package(snapshot(), binding->package_id) : nullptr;
            const bool repo_id_mismatch = bound_pkg && binding->github_repo_id != 0 &&
                binding->github_repo_id != bound_pkg->github_repo_id;
            app.status_detail = repo_id_mismatch
                ? "Catalog repository identity changed for " + binding->repo_slug + ". Reconfirm source before updating."
                : "Local NRO was modified externally and does not match a verified " +
                  (binding ? binding->repo_slug : std::string("bound")) + " artifact. Reconfirm source.";
        } else {
            app.status_detail = identified.level == IdentificationLevel::FilenameSuggestion
                ? "Suggested by filename." : "Choose the GitHub repository this app should track.";
        }
        if (!binding_error.empty()) app.status_detail += " " + binding_error;
    } else if (!binding) {
        app.catalog_status = CatalogAppStatus::Unidentified;
        app.status_detail = "No matching source. Press A to bind a source.";
    } else if (binding->source_kind == SourceKind::CatalogPackage) {
        if (identified.candidates.empty()) {
            app.catalog_status = CatalogAppStatus::UpdateCheckFailed;
            app.status_detail = "The bound package is absent from the catalog.";
        } else {
            const auto& pkg = identified.candidates.front();
            app = resolve_catalog_status(local, pkg, catalog_.is_package_fresh_for_batch(pkg));
        }
    } else {
        if (!custom.status) {
            app.catalog_status = CatalogAppStatus::UpdateCheckFailed;
            app.status_detail = "Custom source definition is missing.";
        } else {
            app = std::move(*custom.status);
        }
    }
    if (binding) {
        app.binding = *binding;
        if (app.local.entry.repo.empty()) app.local.entry.repo = binding->repo_slug;
        if (binding->source_switched_pending_install && app.selected_asset && !app.configured_checksum_missing) {
            app.status = local.installed ? UpdateStatus::UpdateAvailable : UpdateStatus::NotInstalled;
            app.catalog_status = app.freshness == ReleaseFreshness::StaleCache &&
                                 binding->source_kind == SourceKind::CatalogPackage
                ? CatalogAppStatus::StaleMetadata : CatalogAppStatus::UpdateAvailable;
            app.status_detail = "Replace this app with the selected source. Versions from these sources are not compared.";
            if (!app.has_cryptographic_verification) app.status_detail += " | " + std::string(kLocalHashOnlyLabel);
            app.auto_batch_eligible = false;
            app.explicit_install_confirmation = true;
        }
    }
    app.has_custom_source = !lookup_index.target_in_unbound(rel, fold) &&
                            lookup_index.has_custom_target(rel, fold);
    app.identification_level = identified.level;
    app.catalog_candidates = std::move(identified.candidates);
    app.identity_conflict = identified.identity_conflict;
    app.manual_update_by_user = user_manual;
    app.manual_update_by_catalog = manual_policy != nullptr;
    if (!app.unauthorized_target && (manual_policy || user_manual)) {
        app.catalog_status = CatalogAppStatus::ManualUpdate;
        app.status = UpdateStatus::NotChecked;
        app.auto_batch_eligible = false;
        app.candidate_assets.clear();
        app.status_detail = manual_policy ? manual_policy->reason : "You chose to update this app manually.";
        if (manual_policy) {
            if (app.local.entry.repo.empty()) app.local.entry.repo = manual_policy->repo_slug;
            app.status_detail += "\nUpstream: https://github.com/" + manual_policy->repo_slug;
        }
    }
}

ManagedAppStatus SourceInventoryService::plan_app(
    const LocalInventoryItem& local, bool check_custom, bool force_refresh,
    std::unordered_map<std::string, ReleaseFetchResult>& fetches,
    CaseFoldCache& case_cache,
    InventoryLookupIndex& lookup_index) {
    const auto& rel = local.entry.canonical_target_rel;
    const bool fold = case_cache.allow_case_fold(sdmc_root_, rel);
    const SourceBinding* binding = lookup_index.find_binding(rel, fold);

    ManagedAppStatus app;
    app.local = local;
    app.protected_target = is_protected_path(rel, self_nro_rel_path_);
    app.unauthorized_target = !is_authorized_v1_nro_target(rel, self_nro_rel_path_);
    app.auto_batch_eligible = false;

    const bool invalid_local = app.unauthorized_target || !is_eligible_component(rel) ||
        (local.installed && (!local.nro.valid_nro || local.disk_sha256.empty() ||
                             local.nro.platform != NroPlatformTarget::Switch2 || !local.nro.valid_nacp));

    const bool user_manual = lookup_index.target_in_manual(rel, fold);
    const auto* manual_policy = find_manual_update(snapshot(), rel, binding ? binding->repo_slug : std::string_view{},
                                                   binding ? binding->github_repo_id : 0);
    auto custom = resolve_custom_release(local, binding, check_custom, force_refresh, user_manual, manual_policy,
                                         invalid_local, fold, fetches, app, lookup_index);
    auto identified = identify_local_app(local, snapshot(), binding, custom.verified_nro_sha256);
    std::string binding_error;
    binding = reconcile_binding_identity(local, binding, invalid_local, fold, identified, custom, binding_error,
                                         case_cache, lookup_index);
    finalize_app_status(app, local, binding, fold, user_manual, manual_policy, identified, custom,
                        binding_error, lookup_index);
    return app;
}

std::shared_ptr<const DecodedIcon> SourceInventoryService::decode_icon_cached(const LocalInventoryItem& local) {
    if (!icon_decoder_ || !local.installed || !local.nro.valid_aset || local.nro.icon_size == 0) return nullptr;
    std::string key = local.entry.canonical_target_rel;
    key.push_back('\x1f');
    key += local.disk_sha256;
    auto [it, inserted] = icon_cache_.try_emplace(std::move(key));
    it->second.generation = icon_generation_;
    if (!inserted) return it->second.icon;
    std::shared_ptr<const DecodedIcon> icon;
    std::vector<std::uint8_t> jpeg;
    const auto path = resolve_sdmc_path(local.entry.canonical_target_rel, sdmc_root_);
    if (read_nro_icon_bytes(path, local.nro, jpeg)) icon = icon_decoder_(jpeg);
    it->second.icon = icon;
    return icon;
}

void SourceInventoryService::rebuild_inventory(bool check_custom, bool force_refresh, std::string_view custom_target,
                                               bool force_rehash, bool report_loading) {
    const auto report_progress = [&](std::size_t completed, std::size_t app_count, const char* phase) {
        WorkerEvent progress;
        progress.kind = WorkerEvent::Kind::InventoryProgress;
        progress.index = completed;
        progress.total_count = app_count * 2;
        progress.text = phase;
        sink_(std::move(progress));
    };
    std::function<void(std::size_t, std::size_t)> scan_progress;
    if (report_loading) {
        scan_progress = [&](std::size_t completed, std::size_t total) {
            report_progress(completed, total, "Reading installed apps");
        };
    }
    const auto inventory = discover_local_inventory(sdmc_root_, config_path("local_hashes.json"),
                                                     bindings_, custom_repos_, state_, self_nro_rel_path_,
                                                     force_rehash, scan_progress);
    apps_.clear();
    icons_.clear();
    apps_.reserve(inventory.size());
    icons_.reserve(inventory.size());
    ++icon_generation_;
    CaseFoldCache case_cache;
    InventoryLookupIndex lookup_index(bindings_, custom_repos_);
    std::unordered_map<std::string, ReleaseFetchResult> fetches;
    const bool custom_fold = !custom_target.empty() && case_cache.allow_case_fold(sdmc_root_, custom_target);
    const bool prev_defer = defer_binding_saves_;
    defer_binding_saves_ = true;
    if (report_loading) report_progress(inventory.size(), inventory.size(), "Preparing app list");
    for (const auto& local : inventory) {
        const bool check = check_custom && (custom_target.empty() ||
            local.entry.canonical_target_rel == custom_target ||
            (custom_fold && equal_ignore_ascii_case(local.entry.canonical_target_rel, custom_target)));
        apps_.push_back(plan_app(local, check, force_refresh, fetches, case_cache, lookup_index));
        icons_.push_back(decode_icon_cached(local));
        if (report_loading) {
            report_progress(inventory.size() + icons_.size(), inventory.size(), "Preparing app list");
        }
    }
    defer_binding_saves_ = prev_defer;
    if (!prev_defer) {
        std::string error;
        (void)flush_bindings(error);
    }
    for (auto it = icon_cache_.begin(); it != icon_cache_.end();) {
        if (it->second.generation != icon_generation_) it = icon_cache_.erase(it);
        else ++it;
    }
}

void SourceInventoryService::handle_check_all(bool force_refresh) {
    const auto refresh = catalog_.refresh_catalog(cancel_requested_);
    if (sources_loaded_) rebuild_inventory(true, force_refresh, {}, true);
    std::string error;
    if (sources_loaded_ && !cache_.save(config_path("cache.json"), error)) error = " | " + error;
    const auto count = std::ranges::count_if(apps_, [](const auto& app) {
        return app.catalog_status == CatalogAppStatus::UpdateAvailable && app.local.installed;
    });
    std::string message = cancel_requested_->load(std::memory_order_relaxed) ? "Update check cancelled" :
        "Checked " + std::to_string(apps_.size()) + " apps, " + std::to_string(count) + " updates";
    if (!refresh.error.empty()) message += " | " + refresh.error;
    publish_inventory(WorkerEvent::Kind::CheckFinished, sources_loaded_, message + error);
}

InstallResult SourceInventoryService::install_app(const ManagedAppStatus& app, DownloadProgressFn progress) {
    InstallResult result;
    if (recovery_required_ || !sources_loaded_) {
        result.recovery_required = recovery_required_;
        result.error = "Resolve inventory or recovery errors before installing.";
        return result;
    }
    if (!can_install_app(app)) {
        result.error = app.catalog_status == CatalogAppStatus::ManualUpdate ? app.status_detail :
            "This app does not have an eligible, confirmed release to install.";
        return result;
    }
    TransactionInstaller installer(sdmc_root_, self_nro_rel_path_);
    GitHubClient gh(http_);
    result = installer.install_nro(app, gh, config_, state_, config_path("state.json"),
                                   std::move(progress), cancel_requested_, now_epoch());
    recovery_required_ |= result.recovery_required;
    return result;
}

void SourceInventoryService::handle_install_indices(const std::vector<std::size_t>& indices, bool batch) {
    WorkerEvent done;
    done.kind = WorkerEvent::Kind::BatchFinished;
    for (std::size_t step = 0; step < indices.size(); ++step) {
        if (cancel_requested_->load(std::memory_order_relaxed)) {
            done.cancelled = true;
            break;
        }
        const auto index = indices[step];
        if (index >= apps_.size()) continue;
        const auto& app = apps_[index];
        InstallResult result;
        if (batch) {
            const auto* pkg = app.binding ? find_catalog_package(snapshot(), app.binding->package_id) : nullptr;
            if (select_batch_update_indices(std::span(&app, 1)).empty() || !pkg ||
                !catalog_.is_package_fresh_for_batch(*pkg)) {
                result.error = "Batch eligibility or catalog freshness changed. Check again before updating.";
            }
        }
        if (result.error.empty()) {
            result = install_app(app, make_install_progress_cb(step, indices.size(), app.local.entry.name,
                                                               cancel_requested_, sink_));
        }
        if (result.ok && app.binding) {
            auto binding = *app.binding;
            binding.reconfirmation_required = false;
            binding.confirmed_local_sha256 = result.installed_sha256;
            binding.source_switched_pending_install = false;
            if (!set_binding(binding, nullptr, result.error)) {
                result.error = "App installed, but the source binding could not be saved: " + result.error;
                result.ok = false;
            }
        }
        done.succeeded += result.ok;
        done.failed += !result.ok && !result.cancelled;
        done.cancelled = result.cancelled;

        WorkerEvent item;
        item.kind = WorkerEvent::Kind::InstallItemDone;
        item.index = index;
        item.ok = result.ok;
        item.cancelled = result.cancelled;
        item.text = std::move(result.error);
        item.single_app = app;
        item.recovery_required = recovery_required_;
        sink_(std::move(item));
        if (done.cancelled || recovery_required_) break;
    }
    rebuild_inventory(false);
    publish_inventory(WorkerEvent::Kind::InventoryChanged, true, {});
    done.recovery_required = recovery_required_;
    done.text = done.cancelled ? "Update cancelled" :
        "Installed " + std::to_string(done.succeeded) + " apps, " + std::to_string(done.failed) + " failed";
    sink_(std::move(done));
}

void SourceInventoryService::handle_source_change(SourceAction action, std::size_t index, const std::string& text) {
    std::string error;
    if (!sources_loaded_ || index >= apps_.size()) {
        publish_inventory(WorkerEvent::Kind::SourceChanged, false, "No app selected.");
        return;
    }
    const auto& app = apps_[index];
    const auto& rel = app.local.entry.canonical_target_rel;
    auto binding = app.binding.value_or(SourceBinding{});
    const auto previous = binding;
    binding.canonical_target_rel = rel;
    const CatalogPackageRecord* pkg = nullptr;
    std::optional<CustomRepoEntry> custom;
    if (!is_authorized_v1_nro_target(rel, self_nro_rel_path_) || !is_eligible_component(rel)) {
        error = "This destination is protected or ineligible.";
    } else if (action == SourceAction::Confirm) {
        const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
        if (text.empty() && app.binding && app.binding->source_kind == SourceKind::CustomRepo) {
            const auto existing = find_custom_entry_it(custom_repos_.entries, rel, app.binding->repo_slug, fold);
            if (existing != custom_repos_.entries.end()) custom = existing->second;
            else error = "Custom source definition is missing.";
        } else {
            const auto candidate = std::ranges::find_if(app.catalog_candidates, [&](const auto& c) {
                return !c.package_id.empty() && c.package_id == text;
            });
            if (candidate != app.catalog_candidates.end()) pkg = &*candidate;
            else error = "The selected catalog source is no longer available.";
        }
    } else if (action == SourceAction::Restore) {
        if (binding.can_restore_upstream()) pkg = find_catalog_package(snapshot(), binding.original_package_id);
        if (!pkg || pkg->github_repo_id != binding.original_github_repo_id) {
            error = "The original repository identity is unavailable in the catalog.";
        }
    } else {
        const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
        const auto source = parse_github_source(text);
        if (!source || !is_eligible_repo(source->repo_slug)) {
            error = "Enter an eligible GitHub owner/repo or release URL.";
        } else {
            if (snapshot() && source->pinned_tag.empty()) {
                std::string dup;
                pkg = find_unique_catalog_package_by_repo(snapshot(), source->repo_slug, dup);
                if (!dup.empty()) error = dup + " Choose a suggested package or provide a release tag.";
            }
            if (!pkg && error.empty()) {
                const auto existing = find_custom_entry_it(custom_repos_.entries, rel, source->repo_slug, fold);
                if (existing != custom_repos_.entries.end()) custom = existing->second;
                else {
                    custom.emplace();
                    custom->name = app.local.entry.name;
                    custom->repo = source->repo_slug;
                    custom->asset = "*";
                    custom->target = rel;
                    custom->canonical_target_rel = rel;
                    custom->id = rel;
                }
                custom->pinned_tag = source->pinned_tag;
                binding.source_kind = SourceKind::CustomRepo;
                binding.package_id.clear();
                binding.github_repo_id = 0;
                binding.repo_slug = source->repo_slug;
            }
        }
    }
    if (error.empty()) {
        if (pkg) set_catalog_source(binding, *pkg);
        const bool changed = !previous.repo_slug.empty() &&
            (!equal_ignore_ascii_case(binding.repo_slug, previous.repo_slug) || binding.package_id != previous.package_id ||
             binding.github_repo_id != previous.github_repo_id || binding.source_kind != previous.source_kind ||
             (custom && custom->pinned_tag != app.local.entry.pinned_tag));
        const bool exact_verified_installed = app.local.installed && !app.local.disk_sha256.empty() &&
            pkg && app.local.disk_sha256 == catalog_nro_sha256(*pkg);
        binding.confirmed = true;
        binding.reconfirmation_required = false;
        binding.confirmed_local_sha256 = app.local.disk_sha256;
        if (exact_verified_installed) {
            binding.source_switched_pending_install = false;
        } else {
            binding.source_switched_pending_install |= (changed || app.identity_conflict);
        }
        if (set_binding(binding, custom ? &*custom : nullptr, error)) {
            rebuild_inventory(custom.has_value(), false, binding.canonical_target_rel);
            std::string cache_error;
            if (custom) (void)cache_.save(config_path("cache.json"), cache_error);
            publish_inventory(WorkerEvent::Kind::SourceChanged, true, "Tracking " + binding.repo_slug);
            return;
        }
    }
    publish_inventory(WorkerEvent::Kind::SourceChanged, false, std::move(error));
}

void SourceInventoryService::handle_edit_source(SourceAction action, std::size_t index, const std::string& text) {
    std::string error;
    if (!sources_loaded_ || index >= apps_.size()) {
        publish_inventory(WorkerEvent::Kind::SourceChanged, false, "No app selected.");
        return;
    }
    const auto& app = apps_[index];
    const auto rel = app.local.entry.canonical_target_rel;
    const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
    auto definitions = custom_repos_;
    const bool unbind = action == SourceAction::Unbind;
    std::string message;
    if (action == SourceAction::ToggleManual) {
        auto bindings = bindings_;
        if (app.unauthorized_target || app.protected_target || app.manual_update_by_catalog) {
            error = "This app's update mode cannot be changed.";
        } else {
            if (erase_target_from_set(bindings.manual_update_targets, rel, fold) == 0) {
                bindings.manual_update_targets.insert(rel);
                message = "Manual update enabled";
            } else {
                message = "KaiUpdater updates resumed";
            }
            if (bindings.save(config_path("bindings.json"), error)) bindings_ = std::move(bindings);
        }
    } else if (unbind && (app.binding || app.has_custom_source)) {
        auto bindings = bindings_;
        if (fold) {
            erase_case_folded_keys(bindings.entries, rel, true,
                                   [](const auto& item) -> const auto& { return item.first; });
            erase_target_from_set(bindings.unbound_targets, rel, true);
        } else {
            bindings.entries.erase(rel);
        }
        bindings.unbound_targets.insert(rel);
        if (bindings.save(config_path("bindings.json"), error)) {
            bindings_ = std::move(bindings);
            if (erase_custom_entries_for_target(definitions.entries, rel, fold) == 0 ||
                definitions.save(config_path("custom_repos.json"), error)) {
                custom_repos_ = std::move(definitions);
                message = "Source removed";
            }
        }
    } else if (app.binding && app.binding->source_kind == SourceKind::CustomRepo) {
        const auto it = find_custom_entry_it(definitions.entries, rel, app.binding->repo_slug, fold);
        if (it == definitions.entries.end()) {
            error = "Custom source definition is missing.";
        } else if (action == SourceAction::ToggleChannel) {
            it->second.pinned_tag.clear();
            it->second.prerelease = !it->second.prerelease;
            message = it->second.prerelease ? "Tracking prereleases" : "Tracking stable releases";
        } else if (action == SourceAction::SelectAsset && std::ranges::find(app.candidate_assets, text) != app.candidate_assets.end()) {
            it->second.asset = text;
            message = "Selected " + text;
        } else {
            error = "The selected source action is unavailable.";
        }
        if (error.empty() && definitions.save(config_path("custom_repos.json"), error)) {
            custom_repos_ = std::move(definitions);
        }
    } else {
        error = "No saved source for this action.";
    }
    if (error.empty() || unbind) {
        const bool check_custom = error.empty() && (action == SourceAction::ToggleChannel ||
            (action == SourceAction::ToggleManual && !target_in_set(bindings_.manual_update_targets, rel, fold)));
        rebuild_inventory(check_custom, false, rel);
        if (check_custom) (void)cache_.save(config_path("cache.json"), error);
    }
    publish_inventory(WorkerEvent::Kind::SourceChanged, error.empty(), error.empty() ? message : error);
}

void SourceInventoryService::handle_add_app(std::string_view input) {
    const auto fail = [&](std::string error) {
        publish_inventory(WorkerEvent::Kind::SourceChanged, false, std::move(error));
    };
    if (!sources_loaded_ || recovery_required_) {
        fail("Resolve inventory or recovery errors before installing.");
        return;
    }
    const auto source = parse_github_source(input);
    if (!source || !is_eligible_repo(source->repo_slug)) {
        fail("Enter an eligible GitHub owner/repo or release URL.");
        return;
    }
    if (const auto* policy = find_manual_update(snapshot(), {}, source->repo_slug)) {
        fail(policy->reason);
        return;
    }
    const CatalogPackageRecord* pkg = nullptr;
    if (snapshot() && source->pinned_tag.empty()) {
        std::string dup;
        pkg = find_unique_catalog_package_by_repo(snapshot(), source->repo_slug, dup);
        if (!dup.empty()) {
            fail(dup + " Specify a release tag.");
            return;
        }
    }

    LocalInventoryItem local;
    auto& entry = local.entry;
    SourceBinding binding;
    std::optional<CustomRepoEntry> custom;
    ManagedAppStatus app;
    if (pkg) {
        entry.canonical_target_rel = pkg->default_target_rel;
        app = resolve_catalog_status(local, *pkg, catalog_.is_package_fresh_for_batch(*pkg));
        binding = make_catalog_binding(local, *pkg);
    } else {
        entry.repo = source->repo_slug;
        entry.pinned_tag = source->pinned_tag;
        entry.name = source->repo_slug.substr(source->repo_slug.find('/') + 1);
        entry.asset = "*";
        GitHubClient gh(http_);
        const auto fetch = gh.fetch_release(entry, config_, cache_, now_epoch(), false, cancel_requested_);
        std::string cache_error;
        (void)cache_.save(config_path("cache.json"), cache_error);
        if (!fetch.release || fetch.status == ReleaseFetchStatus::Error || fetch.status == ReleaseFetchStatus::Cancelled) {
            fail(fetch.error.empty() ? "A GitHub release could not be resolved." : fetch.error);
            return;
        }
        const auto match = match_custom_release_assets(entry, fetch.release->assets, self_nro_rel_path_);
        if (match.status == AssetMatchStatus::NotFound) {
            fail("Release has no eligible NRO or Single-NRO ZIP asset.");
            return;
        }
        entry.canonical_target_rel = "switch/" + entry.name + "/" +
            (match.asset && is_authorized_v1_nro_target("switch/" + match.asset->name, self_nro_rel_path_)
                ? match.asset->name : entry.name + ".nro");
        entry.id = entry.canonical_target_rel;
        entry.target = entry.canonical_target_rel;
        if (match.asset) entry.asset = match.asset->name;
        app = resolve_app_status(local, fetch, self_nro_rel_path_);
        binding.canonical_target_rel = entry.canonical_target_rel;
        binding.repo_slug = entry.repo;
        custom = entry;
    }
    const auto& rel = entry.canonical_target_rel;
    if (!is_authorized_v1_nro_target(rel, self_nro_rel_path_) || !is_eligible_component(rel)) {
        fail("The app destination is protected or ineligible.");
        return;
    }
    if (const auto* policy = find_manual_update(snapshot(), rel, entry.repo, binding.github_repo_id)) {
        fail(policy->reason);
        return;
    }
    if (target_in_set(bindings_.manual_update_targets, rel, true)) {
        fail("You chose to update this app manually.");
        return;
    }
    if (std::ranges::any_of(bindings_.entries, [&](const auto& item) {
            return equal_ignore_ascii_case(item.first, rel);
        }) || std::ranges::any_of(apps_, [&](const auto& existing) {
            return equal_ignore_ascii_case(existing.local.entry.canonical_target_rel, rel);
        })) {
        fail("That destination is already in the inventory. Select the app and use Manage Sources.");
        return;
    }
    if (custom && (!app.candidate_assets.empty() || (can_install_app(app) && !app.has_cryptographic_verification))) {
        binding.confirmed = true;
        std::string error;
        if (!set_binding(binding, &*custom, error)) {
            fail(error);
            return;
        }
        rebuild_inventory(false);
        const auto found = std::ranges::find_if(apps_, [&](const auto& row) {
            return row.local.entry.canonical_target_rel == rel;
        });
        publish_inventory(WorkerEvent::Kind::SourceChanged, true, "Tracking " + binding.repo_slug,
                          static_cast<std::size_t>(found - apps_.begin()));
        return;
    }
    if (!can_install_app(app)) {
        fail(app.status_detail);
        return;
    }

    const auto result = install_app(app, make_install_progress_cb(0, 1, app.local.entry.name,
                                                                  cancel_requested_, sink_));
    if (!result.ok) {
        fail(result.error);
        return;
    }
    binding.confirmed = true;
    binding.confirmed_local_sha256 = result.installed_sha256;
    std::string error;
    const bool saved = set_binding(binding, custom ? &*custom : nullptr, error);
    rebuild_inventory(false);
    publish_inventory(WorkerEvent::Kind::SourceChanged, saved,
                      saved ? "Installed " + app.local.entry.name : "Installed, but source binding could not be saved: " + error);
}

void SourceInventoryService::handle_release_notes(std::size_t index) {
    WorkerEvent event;
    event.kind = WorkerEvent::Kind::ReleaseNotesLoaded;
    event.index = index;
    if (index >= apps_.size() || !apps_[index].release) {
        event.text = "no release selected";
    } else if (const auto& app = apps_[index]; !app.release->body.empty()) {
        event.ok = true;
        event.text = app.release->body;
    } else {
        auto entry = app.local.entry;
        entry.pinned_tag = app.release->tag_name;
        GitHubClient gh(http_);
        const auto fetch = gh.fetch_release(entry, config_, cache_, now_epoch(), false, cancel_requested_);
        std::string error;
        (void)cache_.save(config_path("cache.json"), error);
        event.ok = fetch.status == ReleaseFetchStatus::Ok || fetch.status == ReleaseFetchStatus::NotModifiedFromCache;
        event.text = event.ok ? fetch.release->body : fetch.error;
    }
    sink_(std::move(event));
}

void SourceInventoryService::handle_kaihen_diagnostics() {
    WorkerEvent event;
    event.kind = WorkerEvent::Kind::KaihenDiagnosticsLoaded;
    event.ok = true;
    event.recovery_required = recovery_required_;
    event.kaihen_sd = inspect_kaihen_sd_diagnostics(sdmc_root_);
    sink_(std::move(event));
}

} // namespace kaiupdater

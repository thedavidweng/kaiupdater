#include "kaiupdater/async_worker.hpp"

#include <algorithm>
#include <ctime>
#include <utility>

namespace kaiupdater {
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
    return std::erase_if(targets, [&](const auto& k) { return equal_ignore_ascii_case(k, rel); });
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

bool has_custom_entry_for_target(const CustomRepoStore& store, const std::string& rel, bool allow_case_fold) {
    return std::ranges::any_of(store.entries, [&](const auto& item) {
        return item.first.first == rel || (allow_case_fold && equal_ignore_ascii_case(item.first.first, rel));
    });
}

} // namespace

AsyncWorker::AsyncWorker(HttpClient& http, std::filesystem::path sdmc_root,
                         IconDecoderFn icon_decoder, std::string self_nro_rel_path,
                         std::function<std::uint64_t()> clock_fn)
    : http_(http), sdmc_root_(std::move(sdmc_root)), icon_decoder_(std::move(icon_decoder)),
      self_nro_rel_path_(std::move(self_nro_rel_path)), clock_fn_(std::move(clock_fn)),
      catalog_(http, config_path("")), thread_(&AsyncWorker::thread_loop, this) {}

AsyncWorker::~AsyncWorker() {
    shutdown();
}

void AsyncWorker::shutdown() {
    std::thread to_join;
    {
        std::lock_guard lock(mutex_);
        if (shutdown_called_) return;
        shutdown_called_ = true;
        stop_ = true;
        request_cancel();
        to_join = std::move(thread_);
    }
    cv_.notify_all();
    if (to_join.joinable()) to_join.join();
}

void AsyncWorker::enqueue(Task task) {
    {
        std::lock_guard lock(mutex_);
        if (stop_) return;
        if (task.kind != Task::Kind::ResetNetwork) cancel_requested_.store(false, std::memory_order_relaxed);
        tasks_.push(std::move(task));
    }
    cv_.notify_one();
}

void AsyncWorker::start_load_inventory() { enqueue({.kind = Task::Kind::LoadInventory}); }
void AsyncWorker::start_check_all(bool force) { enqueue({.kind = Task::Kind::CheckAll, .force_refresh = force}); }
void AsyncWorker::start_install_indices(std::vector<std::size_t> indices) {
    enqueue({.kind = Task::Kind::InstallIndices, .indices = std::move(indices)});
}
void AsyncWorker::start_batch_install(std::vector<std::size_t> indices) {
    enqueue({.kind = Task::Kind::BatchInstall, .indices = std::move(indices)});
}
void AsyncWorker::start_confirm_source(std::size_t index, std::string package_id) {
    enqueue({.kind = Task::Kind::ConfirmSource, .index = index, .text = std::move(package_id)});
}
void AsyncWorker::start_bind_source(std::size_t index, std::string input) {
    enqueue({.kind = Task::Kind::BindSource, .index = index, .text = std::move(input)});
}
void AsyncWorker::start_restore_upstream(std::size_t index) {
    enqueue({.kind = Task::Kind::RestoreUpstream, .index = index});
}
void AsyncWorker::start_add_app(std::string input) {
    enqueue({.kind = Task::Kind::AddApp, .text = std::move(input)});
}
void AsyncWorker::start_toggle_custom_channel(std::size_t index) {
    enqueue({.kind = Task::Kind::ToggleChannel, .index = index});
}
void AsyncWorker::start_unbind_source(std::size_t index) {
    enqueue({.kind = Task::Kind::UnbindSource, .index = index});
}
void AsyncWorker::start_toggle_manual_update(std::size_t index) {
    enqueue({.kind = Task::Kind::ToggleManualUpdate, .index = index});
}
void AsyncWorker::start_select_asset(std::size_t index, std::string name) {
    enqueue({.kind = Task::Kind::SelectAsset, .index = index, .text = std::move(name)});
}
void AsyncWorker::start_release_notes(std::size_t index) {
    enqueue({.kind = Task::Kind::ReleaseNotes, .index = index});
}
void AsyncWorker::start_kaihen_diagnostics() {
    enqueue({.kind = Task::Kind::InspectKaihen});
}
void AsyncWorker::request_network_reset() { enqueue({.kind = Task::Kind::ResetNetwork}); }

void AsyncWorker::request_cancel() {
    cancel_requested_.store(true, std::memory_order_relaxed);
}

void AsyncWorker::poll_events(std::vector<WorkerEvent>& out_events) {
    std::lock_guard lock(mutex_);
    out_events.insert(out_events.end(), std::make_move_iterator(events_.begin()), std::make_move_iterator(events_.end()));
    events_.clear();
}

void AsyncWorker::push_event(WorkerEvent ev) {
    std::lock_guard lock(mutex_);
    events_.push_back(std::move(ev));
}

std::uint64_t AsyncWorker::now_epoch() const {
    if (clock_fn_) return clock_fn_();
    const std::time_t now = std::time(nullptr);
    return now > 0 ? static_cast<std::uint64_t>(now) : 0;
}

std::filesystem::path AsyncWorker::config_path(std::string_view filename) const {
    return resolve_sdmc_path("config/kaiupdater", sdmc_root_) / filename;
}

const CatalogSnapshot* AsyncWorker::snapshot() const {
    return catalog_.snapshot() ? &*catalog_.snapshot() : nullptr;
}

void AsyncWorker::thread_loop() {
    for (;;) {
        Task task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
            if (stop_) return;
            task = std::move(tasks_.front());
            tasks_.pop();
        }
        switch (task.kind) {
        case Task::Kind::LoadInventory: handle_load_inventory(); break;
        case Task::Kind::CheckAll: handle_check_all(task.force_refresh); break;
        case Task::Kind::InstallIndices: handle_install_indices(task.indices, false); break;
        case Task::Kind::BatchInstall: handle_install_indices(task.indices, true); break;
        case Task::Kind::ConfirmSource:
        case Task::Kind::BindSource:
        case Task::Kind::RestoreUpstream: handle_source_change(task); break;
        case Task::Kind::ToggleChannel:
        case Task::Kind::UnbindSource:
        case Task::Kind::ToggleManualUpdate:
        case Task::Kind::SelectAsset: handle_edit_source(task); break;
        case Task::Kind::AddApp: handle_add_app(task.text); break;
        case Task::Kind::ReleaseNotes: handle_release_notes(task.index); break;
        case Task::Kind::InspectKaihen: handle_kaihen_diagnostics(); break;
        case Task::Kind::ResetNetwork: {
            http_.reset_network_state();
            WorkerEvent event;
            event.kind = WorkerEvent::Kind::NetworkResetDone;
            event.ok = true;
            event.recovery_required = recovery_required_;
            push_event(std::move(event));
            break;
        }
        }
    }
}

bool AsyncWorker::load_sources(std::string& error) {
    if (!bindings_.load(config_path("bindings.json"), error) ||
        !custom_repos_.load(config_path("custom_repos.json"), error)) return false;
    if (std::erase_if(custom_repos_.entries, [&](const auto& item) {
            const bool fold = count_physical_case_matches(sdmc_root_, item.first.first) <= 1;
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
        const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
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

bool AsyncWorker::set_binding(const SourceBinding& binding, const CustomRepoEntry* custom, std::string& error) {
    const auto& rel = binding.canonical_target_rel;
    const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
    {
        auto updated = custom_repos_;
        bool changed = false;
        if (fold) {
            std::vector<CustomRepoEntry> rekeyed;
            for (auto it = updated.entries.begin(); it != updated.entries.end(); ) {
                if (it->first.first != rel && equal_ignore_ascii_case(it->first.first, rel)) {
                    CustomRepoEntry moved = std::move(it->second);
                    moved.canonical_target_rel = rel;
                    moved.id = rel;
                    moved.target = rel;
                    rekeyed.push_back(std::move(moved));
                    it = updated.entries.erase(it);
                    changed = true;
                } else {
                    ++it;
                }
            }
            for (auto& moved : rekeyed) {
                updated.entries.try_emplace({rel, moved.repo}, std::move(moved));
            }
        }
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
        }
    }
    auto updated = bindings_;
    erase_target_from_set(updated.unbound_targets, rel, fold);
    if (fold) {
        std::erase_if(updated.entries, [&](const auto& item) {
            return item.first != rel && equal_ignore_ascii_case(item.first, rel);
        });
        if (erase_target_from_set(updated.manual_update_targets, rel, true) != 0) {
            updated.manual_update_targets.insert(rel);
        }
    }
    updated.entries.insert_or_assign(rel, binding);
    if (!updated.save(config_path("bindings.json"), error)) return false;
    bindings_ = std::move(updated);
    return true;
}

void AsyncWorker::publish_inventory(WorkerEvent::Kind kind, bool ok, std::string text,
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
    push_event(std::move(event));
}

void AsyncWorker::handle_load_inventory() {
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

ManagedAppStatus AsyncWorker::plan_app(const LocalInventoryItem& local, bool check_custom, bool force_refresh,
                                       std::unordered_map<std::string, ReleaseFetchResult>& fetches) {
    const auto& rel = local.entry.canonical_target_rel;
    const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
    const SourceBinding* binding = find_binding_entry(bindings_, rel, fold);

    ManagedAppStatus app;
    app.local = local;
    app.protected_target = is_protected_path(rel, self_nro_rel_path_);
    app.unauthorized_target = !is_authorized_v1_nro_target(rel, self_nro_rel_path_);
    app.auto_batch_eligible = false;

    const bool invalid_local = app.unauthorized_target || !is_eligible_component(rel) ||
        (local.installed && (!local.nro.valid_nro || local.disk_sha256.empty() ||
                             local.nro.platform != NroPlatformTarget::Switch2 || !local.nro.valid_nacp));

    const bool user_manual = target_in_set(bindings_.manual_update_targets, rel, fold);
    const auto* manual_policy = find_manual_update(snapshot(), rel, binding ? binding->repo_slug : std::string_view{},
                                                   binding ? binding->github_repo_id : 0);
    std::optional<ManagedAppStatus> resolved_custom;
    std::string verified_custom_nro_sha256;
    if (!invalid_local && binding && binding->source_kind == SourceKind::CustomRepo) {
        auto custom = find_custom_entry_it(custom_repos_.entries, rel, binding->repo_slug, fold);
        if (custom != custom_repos_.entries.end()) {
            auto configured = local;
            configured.entry = custom->second;
            configured.entry.canonical_target_rel = rel;
            configured.entry.id = rel;
            configured.entry.target = rel;
            if (local.installed && !local.nro.title.empty()) configured.entry.name = local.entry.name;
            ManagedAppStatus custom_status;
            custom_status.local = configured;
            custom_status.protected_target = app.protected_target;
            custom_status.unauthorized_target = app.unauthorized_target;
            custom_status.auto_batch_eligible = false;
            const auto key = GitHubClient::make_cache_key(configured.entry);
            if (!custom_target_eligible(configured.entry, self_nro_rel_path_)) {
                custom_status = resolve_app_status(configured, {}, self_nro_rel_path_);
            } else if (const auto fetched = fetches.find(key); fetched != fetches.end()) {
                custom_status = resolve_app_status(configured, fetched->second, self_nro_rel_path_);
            } else if (check_custom && !user_manual && !manual_policy &&
                       !cancel_requested_.load(std::memory_order_relaxed)) {
                GitHubClient gh(http_);
                const auto fetch = gh.fetch_release(configured.entry, config_, cache_, now_epoch(), force_refresh, &cancel_requested_);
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
                verified_custom_nro_sha256 = custom_status.selected_asset->sha256_digest;
            }
            resolved_custom = std::move(custom_status);
        }
    }

    auto identified = identify_local_app(local, snapshot(), binding, verified_custom_nro_sha256);
    std::string binding_error;
    if (!binding && !target_in_set(bindings_.unbound_targets, rel, fold) && identified.level == IdentificationLevel::ExactSha256 && identified.candidates.size() == 1) {
        const auto exact = make_catalog_binding(local, identified.candidates.front());
        if (set_binding(exact, nullptr, binding_error)) binding = find_binding_entry(bindings_, rel, fold);
    }

    if (!invalid_local && binding && local.installed) {
        const auto* bound_pkg = binding->source_kind == SourceKind::CatalogPackage
            ? find_catalog_package(snapshot(), binding->package_id) : nullptr;
        const bool repo_id_mismatch = bound_pkg && binding->github_repo_id != 0 &&
            binding->github_repo_id != bound_pkg->github_repo_id;
        const bool externally_changed =
            (!binding->confirmed_local_sha256.empty() && local.disk_sha256 != binding->confirmed_local_sha256) ||
            (binding->confirmed_local_sha256.empty() && local.state_invalidated_externally);
        const bool matches_verified_bound = !repo_id_mismatch && !local.disk_sha256.empty() &&
            (binding->source_kind == SourceKind::CatalogPackage
                ? (bound_pkg && (local.disk_sha256 == catalog_nro_sha256(*bound_pkg) ||
                                 (local.state_valid && local.record && !local.record->package_id.empty() &&
                                  local.record->package_id == bound_pkg->package_id &&
                                  (local.record->github_repo_id == 0 || local.record->github_repo_id == bound_pkg->github_repo_id))))
                : (!verified_custom_nro_sha256.empty() && local.disk_sha256 == verified_custom_nro_sha256));

        if (identified.identity_conflict && externally_changed && !binding->reconfirmation_required) {
            auto updated = *binding;
            updated.canonical_target_rel = rel;
            updated.reconfirmation_required = true;
            if (set_binding(updated, nullptr, binding_error)) binding = find_binding_entry(bindings_, rel, fold);
        } else if (!identified.identity_conflict && matches_verified_bound &&
                   (binding->reconfirmation_required || binding->confirmed_local_sha256 != local.disk_sha256 ||
                    binding->source_switched_pending_install)) {
            auto updated = *binding;
            updated.canonical_target_rel = rel;
            updated.reconfirmation_required = false;
            updated.source_switched_pending_install = false;
            updated.confirmed_local_sha256 = local.disk_sha256;
            if (set_binding(updated, nullptr, binding_error)) binding = find_binding_entry(bindings_, rel, fold);
        }
    }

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
        if (!resolved_custom) {
            app.catalog_status = CatalogAppStatus::UpdateCheckFailed;
            app.status_detail = "Custom source definition is missing.";
        } else {
            app = std::move(*resolved_custom);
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
    app.has_custom_source = !target_in_set(bindings_.unbound_targets, rel, fold) &&
                            has_custom_entry_for_target(custom_repos_, rel, fold);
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
    return app;
}

void AsyncWorker::rebuild_inventory(bool check_custom, bool force_refresh, std::string_view custom_target,
                                    bool force_rehash, bool report_loading) {
    const auto report_progress = [&](std::size_t completed, std::size_t app_count, const char* phase) {
        WorkerEvent progress;
        progress.kind = WorkerEvent::Kind::InventoryProgress;
        progress.index = completed;
        progress.total_count = app_count * 2;
        progress.text = phase;
        push_event(std::move(progress));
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
    std::unordered_map<std::string, ReleaseFetchResult> fetches;
    if (report_loading) report_progress(inventory.size(), inventory.size(), "Preparing app list");
    for (const auto& local : inventory) {
        const bool fold_check = !custom_target.empty() && count_physical_case_matches(sdmc_root_, custom_target) <= 1;
        const bool check = check_custom && (custom_target.empty() ||
            local.entry.canonical_target_rel == custom_target ||
            (fold_check && equal_ignore_ascii_case(local.entry.canonical_target_rel, custom_target)));
        apps_.push_back(plan_app(local, check, force_refresh, fetches));
        std::shared_ptr<const DecodedIcon> icon;
        if (icon_decoder_ && local.installed && local.nro.valid_aset && local.nro.icon_size > 0) {
            std::vector<std::uint8_t> jpeg;
            const auto path = resolve_sdmc_path(local.entry.canonical_target_rel, sdmc_root_);
            if (read_nro_icon_bytes(path, local.nro, jpeg)) icon = icon_decoder_(jpeg);
        }
        icons_.push_back(std::move(icon));
        if (report_loading) {
            report_progress(inventory.size() + icons_.size(), inventory.size(), "Preparing app list");
        }
    }
}

void AsyncWorker::handle_check_all(bool force_refresh) {
    const auto refresh = catalog_.refresh_catalog(&cancel_requested_);
    if (sources_loaded_) rebuild_inventory(true, force_refresh, {}, true);
    std::string error;
    if (sources_loaded_ && !cache_.save(config_path("cache.json"), error)) error = " | " + error;
    const auto count = std::ranges::count_if(apps_, [](const auto& app) {
        return app.catalog_status == CatalogAppStatus::UpdateAvailable && app.local.installed;
    });
    std::string message = cancel_requested_.load(std::memory_order_relaxed) ? "Update check cancelled" :
        "Checked " + std::to_string(apps_.size()) + " apps, " + std::to_string(count) + " updates";
    if (!refresh.error.empty()) message += " | " + refresh.error;
    publish_inventory(WorkerEvent::Kind::CheckFinished, sources_loaded_, message + error);
}

InstallResult AsyncWorker::install_app(const ManagedAppStatus& app, DownloadProgressFn progress) {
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
                                   std::move(progress), &cancel_requested_, now_epoch());
    recovery_required_ |= result.recovery_required;
    return result;
}

void AsyncWorker::handle_install_indices(const std::vector<std::size_t>& indices, bool batch) {
    WorkerEvent done;
    done.kind = WorkerEvent::Kind::BatchFinished;
    for (std::size_t step = 0; step < indices.size(); ++step) {
        if (cancel_requested_.load(std::memory_order_relaxed)) {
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
            result = install_app(app, [&](std::uint64_t bytes, std::uint64_t total) {
                WorkerEvent progress;
                progress.kind = WorkerEvent::Kind::InstallProgress;
                progress.index = step;
                progress.total_count = indices.size();
                progress.bytes = bytes;
                progress.total_bytes = total;
                progress.text = app.local.entry.name;
                push_event(std::move(progress));
                return !cancel_requested_.load(std::memory_order_relaxed);
            });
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
        push_event(std::move(item));
        if (done.cancelled || recovery_required_) break;
    }
    rebuild_inventory(false);
    publish_inventory(WorkerEvent::Kind::InventoryChanged, true, {});
    done.recovery_required = recovery_required_;
    done.text = done.cancelled ? "Update cancelled" :
        "Installed " + std::to_string(done.succeeded) + " apps, " + std::to_string(done.failed) + " failed";
    push_event(std::move(done));
}

void AsyncWorker::handle_source_change(const Task& task) {
    std::string error;
    if (!sources_loaded_ || task.index >= apps_.size()) {
        publish_inventory(WorkerEvent::Kind::SourceChanged, false, "No app selected.");
        return;
    }
    const auto& app = apps_[task.index];
    const auto& rel = app.local.entry.canonical_target_rel;
    auto binding = app.binding.value_or(SourceBinding{});
    const auto previous = binding;
    binding.canonical_target_rel = rel;
    const CatalogPackageRecord* pkg = nullptr;
    std::optional<CustomRepoEntry> custom;
    if (!is_authorized_v1_nro_target(rel, self_nro_rel_path_) || !is_eligible_component(rel)) {
        error = "This destination is protected or ineligible.";
    } else if (task.kind == Task::Kind::ConfirmSource) {
        const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
        if (task.text.empty() && app.binding && app.binding->source_kind == SourceKind::CustomRepo) {
            const auto existing = find_custom_entry_it(custom_repos_.entries, rel, app.binding->repo_slug, fold);
            if (existing != custom_repos_.entries.end()) custom = existing->second;
            else error = "Custom source definition is missing.";
        } else {
            const auto candidate = std::ranges::find_if(app.catalog_candidates, [&](const auto& c) {
                return !c.package_id.empty() && c.package_id == task.text;
            });
            if (candidate != app.catalog_candidates.end()) pkg = &*candidate;
            else error = "The selected catalog source is no longer available.";
        }
    } else if (task.kind == Task::Kind::RestoreUpstream) {
        if (binding.can_restore_upstream()) pkg = find_catalog_package(snapshot(), binding.original_package_id);
        if (!pkg || pkg->github_repo_id != binding.original_github_repo_id) {
            error = "The original repository identity is unavailable in the catalog.";
        }
    } else {
        const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
        const auto source = parse_github_source(task.text);
        if (!source || !is_eligible_repo(source->repo_slug)) {
            error = "Enter an eligible GitHub owner/repo or release URL.";
        } else {
            if (snapshot() && source->pinned_tag.empty()) {
                for (const auto& candidate : snapshot()->packages) {
                    if (!catalog_matches_repo(candidate, source->repo_slug)) continue;
                    if (pkg) {
                        error = "Multiple catalog packages use that repository. Choose a suggested package or provide a release tag.";
                        break;
                    }
                    pkg = &candidate;
                }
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

void AsyncWorker::handle_edit_source(const Task& task) {
    std::string error;
    if (!sources_loaded_ || task.index >= apps_.size()) {
        publish_inventory(WorkerEvent::Kind::SourceChanged, false, "No app selected.");
        return;
    }
    const auto& app = apps_[task.index];
    const auto rel = app.local.entry.canonical_target_rel;
    const bool fold = count_physical_case_matches(sdmc_root_, rel) <= 1;
    auto definitions = custom_repos_;
    const bool unbind = task.kind == Task::Kind::UnbindSource;
    std::string message;
    if (task.kind == Task::Kind::ToggleManualUpdate) {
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
            std::erase_if(bindings.entries, [&](const auto& item) {
                return equal_ignore_ascii_case(item.first, rel);
            });
            erase_target_from_set(bindings.unbound_targets, rel, true);
        } else {
            bindings.entries.erase(rel);
        }
        bindings.unbound_targets.insert(rel);
        if (bindings.save(config_path("bindings.json"), error)) {
            bindings_ = std::move(bindings);
            if (std::erase_if(definitions.entries, [&](const auto& item) {
                    return item.first.first == rel || (fold && equal_ignore_ascii_case(item.first.first, rel));
                }) == 0 || definitions.save(config_path("custom_repos.json"), error)) {
                custom_repos_ = std::move(definitions);
                message = "Source removed";
            }
        }
    } else if (app.binding && app.binding->source_kind == SourceKind::CustomRepo) {
        const auto it = find_custom_entry_it(definitions.entries, rel, app.binding->repo_slug, fold);
        if (it == definitions.entries.end()) {
            error = "Custom source definition is missing.";
        } else if (task.kind == Task::Kind::ToggleChannel) {
            it->second.pinned_tag.clear();
            it->second.prerelease = !it->second.prerelease;
            message = it->second.prerelease ? "Tracking prereleases" : "Tracking stable releases";
        } else if (task.kind == Task::Kind::SelectAsset && std::ranges::find(app.candidate_assets, task.text) != app.candidate_assets.end()) {
            it->second.asset = task.text;
            message = "Selected " + task.text;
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
        const bool check_custom = error.empty() && (task.kind == Task::Kind::ToggleChannel ||
            (task.kind == Task::Kind::ToggleManualUpdate && !target_in_set(bindings_.manual_update_targets, rel, fold)));
        rebuild_inventory(check_custom, false, rel);
        if (check_custom) (void)cache_.save(config_path("cache.json"), error);
    }
    publish_inventory(WorkerEvent::Kind::SourceChanged, error.empty(), error.empty() ? message : error);
}

void AsyncWorker::handle_add_app(std::string_view input) {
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
        for (const auto& candidate : snapshot()->packages) {
            if (!catalog_matches_repo(candidate, source->repo_slug)) continue;
            if (pkg) {
                fail("Multiple catalog packages use that repository. Specify a release tag.");
                return;
            }
            pkg = &candidate;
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
        const auto fetch = gh.fetch_release(entry, config_, cache_, now_epoch(), false, &cancel_requested_);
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

    const auto result = install_app(app, [&](std::uint64_t bytes, std::uint64_t total) {
        WorkerEvent progress;
        progress.kind = WorkerEvent::Kind::InstallProgress;
        progress.text = app.local.entry.name;
        progress.total_count = 1;
        progress.bytes = bytes;
        progress.total_bytes = total;
        push_event(std::move(progress));
        return !cancel_requested_.load(std::memory_order_relaxed);
    });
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

void AsyncWorker::handle_release_notes(std::size_t index) {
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
        const auto fetch = gh.fetch_release(entry, config_, cache_, now_epoch(), false, &cancel_requested_);
        std::string error;
        (void)cache_.save(config_path("cache.json"), error);
        event.ok = fetch.status == ReleaseFetchStatus::Ok || fetch.status == ReleaseFetchStatus::NotModifiedFromCache;
        event.text = event.ok ? fetch.release->body : fetch.error;
    }
    push_event(std::move(event));
}

void AsyncWorker::handle_kaihen_diagnostics() {
    WorkerEvent event;
    event.kind = WorkerEvent::Kind::KaihenDiagnosticsLoaded;
    event.ok = true;
    event.recovery_required = recovery_required_;
    event.kaihen_sd = inspect_kaihen_sd_diagnostics(sdmc_root_);
    push_event(std::move(event));
}

} // namespace kaiupdater

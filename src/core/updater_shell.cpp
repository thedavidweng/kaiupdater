#include "kaiupdater/updater_shell.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <unordered_set>
#include <utility>

namespace kaiupdater {

namespace {

constexpr std::string_view kDiagnosticsMenuItem = "kaiHEN System Diagnostics (Read-Only)";
constexpr std::string_view kNotesMenuItem = "View Release Notes";
constexpr std::string_view kAssetMenuItem = "Select Release Asset";
constexpr std::string_view kUnbindMenuItem = "Unbind / Remove Custom Source";
constexpr std::string_view kSetManualUpdate = "Update Manually";
constexpr std::string_view kResumeManagedUpdates = "Resume KaiUpdater Updates";
constexpr std::string_view kChannelMenuPrefix = "Switch Channel: ";

struct ScopedTeardowns {
    PlatformServices& platform;
    std::vector<void (PlatformServices::*)()> steps;

    ~ScopedTeardowns() {
        for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
            (platform.*(*it))();
        }
    }
};

UiAppRow to_ui_row(const ManagedAppStatus& st, std::shared_ptr<const DecodedIcon> icon) {
    UiAppRow r;
    r.id = st.local.entry.id;
    r.name = st.local.entry.name;
    r.repo = st.local.entry.repo;
    r.target_rel = st.local.entry.canonical_target_rel;
    r.local_version = st.local.effective_local_version;
    r.installed = st.local.installed;
    if (st.release.has_value()) {
        r.remote_version = st.release->tag_name;
    }
    if (!st.remote_nacp_version.empty()) r.remote_version = st.remote_nacp_version;
    r.status = st.status;
    r.catalog_status = st.catalog_status;
    r.identification_level = st.identification_level;
    r.status_detail = st.status_detail;
    r.freshness = st.freshness;
    r.protected_target = st.protected_target;
    r.unauthorized_target = st.unauthorized_target;
    r.has_cryptographic_verification = st.has_cryptographic_verification;
    r.from_cache = st.from_cache;
    r.local_hash_only = st.selected_asset.has_value() && !st.configured_checksum_missing &&
                        !st.has_cryptographic_verification;
    r.can_select_asset = !st.candidate_assets.empty();
    r.icon = std::move(icon);
    return r;
}

bool matches_bound_source(const ManagedAppStatus& app, const CatalogCandidate& option) {
    if (!app.binding || app.binding->repo_slug.empty()) return false;
    if (option.package_id.empty()) {
        return app.binding->source_kind == SourceKind::CustomRepo &&
               option.repo_slug == app.binding->repo_slug;
    }
    return app.binding->source_kind == SourceKind::CatalogPackage &&
           option.package_id == app.binding->package_id;
}

std::string format_source_candidate_body(const ManagedAppStatus& app,
                                         const UiAppRow& row,
                                         const CatalogCandidate& candidate,
                                         std::size_t candidate_index) {
    std::size_t capacity = 128 + row.name.size() + row.local_version.size() +
                           candidate.canonical_repo_url.size() + app.status_detail.size();
    if (app.binding) capacity += app.binding->repo_slug.size() + 32;
    for (const auto& option : app.catalog_candidates) {
        capacity += option.repo_slug.size() + 64;
    }
    std::string body;
    body.reserve(capacity);
    body.append("Installed app: ").append(row.name).append(" (");
    if (row.local_version.empty()) body.append("version unavailable");
    else body.append(row.local_version);
    body.append(")\n");
    if (app.binding && !app.binding->repo_slug.empty()) {
        body.append("Current binding: ").append(app.binding->repo_slug);
        body.append(app.binding->source_kind == SourceKind::CustomRepo ? " (custom source)\n" : "\n");
    }
    body.append(candidate.canonical_repo_url).append(1, '\n');
    if (candidate.package_id.empty()) body.append("Source type: Custom repository");
    else body.append("Channel: ").append(catalog_channel_label(candidate.channel));
    if (matches_bound_source(app, candidate)) body.append(" (current binding)");
    body.append(1, '\n').append(app.status_detail);
    if (app.catalog_candidates.size() > 1) {
        body.append("\nSource ").append(std::to_string(candidate_index + 1)).append(1, '/')
            .append(std::to_string(app.catalog_candidates.size()))
            .append("   Up / Down to browse all sources");
        for (const auto& option : app.catalog_candidates) {
            body.append(1, '\n').append(option.repo_slug).append(" (")
                .append(option.package_id.empty() ? "Custom" : catalog_channel_label(option.channel))
                .append(matches_bound_source(app, option) ? ", current binding)" : ")");
        }
    }
    return body;
}

std::string format_single_install_body(const ManagedAppStatus& app, const UiAppRow& row) {
    std::size_t capacity = 256 + app.status_detail.size() + row.repo.size() + row.target_rel.size();
    if (app.release) capacity += app.release->tag_name.size();
    if (app.selected_asset) capacity += app.selected_asset->name.size();
    std::string body;
    body.reserve(capacity);
    if (!app.has_cryptographic_verification &&
        app.status_detail.find(kLocalHashOnlyLabel) == std::string::npos) {
        body.append(kLocalHashOnlyLabel).append(1, '\n');
    }
    body.append(app.status_detail);
    body.append("\nSource: ").append(row.repo)
        .append("\nTarget: sdmc:/").append(row.target_rel)
        .append("\nRelease: ").append(app.release->tag_name)
        .append("\nAsset: ").append(app.selected_asset->name);
    if (app.catalog_status == CatalogAppStatus::StaleMetadata ||
        (app.binding && app.binding->source_kind == SourceKind::CatalogPackage &&
         app.freshness == ReleaseFreshness::StaleCache)) {
        body.append("\nWARNING: Catalog metadata freshness could not be verified.");
    }
    if (app.has_cryptographic_verification) {
        body.append("\nThe download will be checked against a known SHA-256 checksum.");
    }
    return body;
}

std::string format_batch_confirm_body(const std::vector<ManagedAppStatus>& apps,
                                      const std::vector<std::size_t>& indices) {
    std::size_t capacity = 64;
    for (const auto& app : apps) {
        capacity += app.local.entry.name.size() + 96;
        if (app.catalog_status == CatalogAppStatus::ManualUpdate) {
            capacity += std::string_view(app.status_detail).substr(0, app.status_detail.find('\n')).size();
        }
    }
    std::string body;
    body.reserve(capacity);
    body.append(std::to_string(indices.size())).append(" eligible apps");
    std::size_t index_cursor = 0;
    for (std::size_t i = 0; i < apps.size(); ++i) {
        while (index_cursor < indices.size() && indices[index_cursor] < i) ++index_cursor;
        if (index_cursor < indices.size() && indices[index_cursor] == i) continue;
        const auto& app = apps[i];
        std::string_view reason = app_status_label(app);
        if (app.catalog_status == CatalogAppStatus::ManualUpdate) {
            reason = std::string_view(app.status_detail).substr(0, app.status_detail.find('\n'));
        } else if (app.binding && app.binding->source_switched_pending_install) {
            reason = "Source replacement requires confirmation";
        } else if (app.status == UpdateStatus::NotInstalled) {
            reason = "Separate installation required";
        } else if (app.status == UpdateStatus::UpdateAvailable) {
            if (app.catalog_status == CatalogAppStatus::StaleMetadata) reason = "Stale metadata";
            else if (!app.has_cryptographic_verification) reason = kLocalHashOnlyLabel;
            else if (!app.auto_batch_eligible) reason = "Manual confirmation required";
        }
        body.append(1, '\n').append(app.local.entry.name).append(": ").append(reason);
    }
    return body;
}

std::string format_diagnostics_body(const KaihenDiagnosticsReport& report) {
    constexpr std::string_view kRuntimeHeader = "# Live libkaihen Runtime\n";
    constexpr std::string_view kSystemJsonHeader = "\n\n# Shared Libraries\n";
    constexpr std::string_view kFooter =
        "\n\nRead-only diagnostic: KaiUpdater never modifies kaiHEN, hbmenu, plugins, or bootstrap.bin.";
    const std::string runtime = report.format_runtime_summary();
    const std::string system_json = report.format_system_json_summary();
    std::string body;
    body.reserve(kRuntimeHeader.size() + runtime.size() + kSystemJsonHeader.size() +
                 system_json.size() + kFooter.size());
    body.append(kRuntimeHeader).append(runtime)
        .append(kSystemJsonHeader).append(system_json)
        .append(kFooter);
    return body;
}

std::string format_recovery_blocked_body(std::string_view blocked, std::string_view recovery_detail) {
    constexpr std::string_view kPrefix = "Recovery needed: ";
    constexpr std::string_view kBlockedSuffix = " are blocked because a previous update didn't finish cleanly.";
    constexpr std::string_view kDetailsPrefix = "\nDetails: ";
    constexpr std::string_view kRecoveryFooter =
        "\nRestart KaiUpdater to retry recovery. If it is still blocked, journal.json or state.json in "
        "sdmc:/config/kaiupdater/ may be damaged; check them and the files in sdmc:/config/kaiupdater/tmp/.";
    if (recovery_detail.starts_with(kPrefix)) recovery_detail.remove_prefix(kPrefix.size());
    std::string body;
    body.reserve(blocked.size() + kBlockedSuffix.size() +
                 (recovery_detail.empty() ? 0 : kDetailsPrefix.size() + recovery_detail.size()) +
                 kRecoveryFooter.size());
    body.append(blocked).append(kBlockedSuffix);
    if (!recovery_detail.empty()) body.append(kDetailsPrefix).append(recovery_detail);
    body.append(kRecoveryFooter);
    return body;
}

bool row_visible(const ManagedAppStatus& app, InventoryFilter filter) {
    switch (filter) {
    case InventoryFilter::Updates: return app.status == UpdateStatus::UpdateAvailable;
    case InventoryFilter::UpToDate: return app.status == UpdateStatus::UpToDate;
    case InventoryFilter::Unidentified:
        return !app.manual_update_by_catalog && (!app.binding || app.identity_conflict || !app.binding->confirmed ||
            (app.local.installed && !app.local.nro.valid_nacp));
    default: return true;
    }
}

} // namespace

UpdaterController::UpdaterController(WorkerBackend& worker,
                                     std::uint32_t viewport_w,
                                     std::uint32_t viewport_h,
                                     bool dark_theme,
                                     bool network_connected)
    : worker_(worker), layout_(compute_ui_layout(viewport_w, viewport_h)) {
    view_.viewport_w = viewport_w;
    view_.viewport_h = viewport_h;
    view_.dark_theme = dark_theme;
    view_.network_connected = network_connected;
    view_.modal = ModalKind::LoadingInventory;
    view_.modal_title = "Loading apps";
    view_.modal_body = "Scanning the SD card";
    view_.busy = true;
    view_.visible_rows = layout_.visible_rows;
    worker_.start_load_inventory();
}

void UpdaterController::set_viewport(std::uint32_t w, std::uint32_t h) {
    view_.viewport_w = w;
    view_.viewport_h = h;
    layout_ = compute_ui_layout(w, h);
    view_.visible_rows = layout_.visible_rows;
    ensure_selection_visible();
}

void UpdaterController::set_network_connected(bool connected) {
    view_.network_connected = connected;
}

void UpdaterController::set_theme(bool dark) {
    view_.dark_theme = dark;
}

void UpdaterController::set_kaihen_runtime(const KaihenRuntimeStatus& runtime) {
    view_.kaihen_diagnostics.runtime = runtime;
    if (view_.modal == ModalKind::Diagnostics) render_diagnostics_modal();
}

const char* inventory_filter_label(InventoryFilter filter) {
    switch (filter) {
    case InventoryFilter::All: return "All";
    case InventoryFilter::Updates: return "Updates";
    case InventoryFilter::UpToDate: return "Up to date";
    case InventoryFilter::Unidentified: return "Unidentified";
    case InventoryFilter::Count: break;
    }
    return "";
}

void UpdaterController::update_duplicate_name_flags() {
    duplicate_name_flags_.assign(raw_apps_.size(), false);
    std::unordered_set<std::string_view> seen_names;
    seen_names.reserve(raw_apps_.size());
    std::optional<std::unordered_set<std::string_view>> repeated_names;
    for (const auto& app : raw_apps_) {
        const auto& name = app.local.entry.name;
        if (!seen_names.insert(name).second) {
            if (!repeated_names) repeated_names.emplace();
            repeated_names->insert(name);
        }
    }
    if (!repeated_names) return;
    for (std::size_t i = 0; i < raw_apps_.size(); ++i) {
        duplicate_name_flags_[i] = repeated_names->contains(raw_apps_[i].local.entry.name);
    }
}

void UpdaterController::replace_inventory(std::vector<ManagedAppStatus> apps,
                                          std::vector<std::shared_ptr<const DecodedIcon>> icons,
                                          bool rebuild_rows) {
    raw_apps_ = std::move(apps);
    icons_ = std::move(icons);
    update_duplicate_name_flags();
    if (rebuild_rows) refresh_rows();
}

void UpdaterController::refresh_rows() {
    const std::string selected_id = view_.selected < view_.rows.size() ? view_.rows[view_.selected].id : "";
    view_.total_count = raw_apps_.size();
    view_.update_count = 0;
    view_.rows.clear();
    view_.rows.reserve(raw_apps_.size());
    row_indices_.clear();
    row_indices_.reserve(raw_apps_.size());
    for (std::size_t i = 0; i < raw_apps_.size(); ++i) {
        const auto& app = raw_apps_[i];
        const bool update = app.status == UpdateStatus::UpdateAvailable;
        view_.update_count += update;
        if (row_visible(app, view_.active_filter)) {
            if (app.local.entry.id == selected_id) view_.selected = view_.rows.size();
            view_.rows.push_back(to_ui_row(app, i < icons_.size() ? icons_[i] : nullptr));
            view_.rows.back().show_target_in_list = i < duplicate_name_flags_.size() && duplicate_name_flags_[i];
            row_indices_.push_back(i);
        }
    }
    ensure_selection_visible();
}

void UpdaterController::set_filter(InventoryFilter filter) {
    view_.active_filter = filter;
    view_.selected = 0;
    view_.scroll_offset = 0;
    view_.rows.clear();
    refresh_rows();
}

void UpdaterController::apply_app_update(std::size_t idx, ManagedAppStatus st) {
    if (idx >= raw_apps_.size()) return;
    const bool was_visible = row_visible(raw_apps_[idx], view_.active_filter);
    const bool was_update = raw_apps_[idx].status == UpdateStatus::UpdateAvailable;
    const bool is_update = st.status == UpdateStatus::UpdateAvailable;
    const bool now_visible = row_visible(st, view_.active_filter);
    raw_apps_[idx] = std::move(st);
    if (was_visible != now_visible) {
        refresh_rows();
        return;
    }
    if (is_update != was_update) {
        view_.update_count += is_update ? 1 : -1;
    }
    if (!now_visible) return;
    const auto it = std::lower_bound(row_indices_.begin(), row_indices_.end(), idx);
    if (it == row_indices_.end() || *it != idx) {
        refresh_rows();
        return;
    }
    const auto pos = static_cast<std::size_t>(it - row_indices_.begin());
    view_.rows[pos] = to_ui_row(raw_apps_[idx], idx < icons_.size() ? icons_[idx] : nullptr);
    view_.rows[pos].show_target_in_list = idx < duplicate_name_flags_.size() && duplicate_name_flags_[idx];
}

bool UpdaterController::handle_worker_events() {
    std::vector<WorkerEvent> events;
    worker_.poll_events(events);
    if (events.empty()) {
        return false;
    }

    for (auto& ev : events) {
        if (ev.kaihen_sd) {
            view_.kaihen_diagnostics.sd = *ev.kaihen_sd;
            if (view_.modal == ModalKind::Diagnostics) render_diagnostics_modal();
        }
        switch (ev.kind) {
        case WorkerEvent::Kind::InventoryProgress:
            if (view_.modal == ModalKind::LoadingInventory) {
                view_.progress_step = ev.index;
                view_.progress_steps = ev.total_count;
                view_.modal_body = ev.text;
            }
            break;

        case WorkerEvent::Kind::InventoryLoaded:
            if (view_.modal == ModalKind::LoadingInventory) close_modal();
            view_.busy = false;
            view_.recovery_required = ev.recovery_required;
            if (!ev.rate_limit_label.empty()) {
                view_.rate_limit_label = ev.rate_limit_label;
            }
            if (!ev.ok) {
                replace_inventory({}, {}, true);
                view_.banner = ev.text;
            } else {
                replace_inventory(std::move(ev.apps), std::move(ev.icons), true);
                view_.banner = ev.text.empty() ? "Press X to check for updates" : ev.text;
            }
            if (view_.recovery_required) {
                recovery_detail_ = ev.text;
                view_.modal = ModalKind::Error;
                view_.modal_title = "Recovery Required";
                view_.modal_body = ev.text +
                    "\nNew installations are blocked until unresolved recovery artifacts under "
                    "sdmc:/config/kaiupdater/tmp/ are inspected or cleared.";
            }
            break;

        case WorkerEvent::Kind::CheckProgress:
            apply_app_update(ev.index, std::move(ev.single_app));
            if (!ev.rate_limit_label.empty()) {
                view_.rate_limit_label = ev.rate_limit_label;
            }
            view_.banner = "Checking releases (" + std::to_string(ev.index + 1) + "/" +
                           std::to_string(ev.total_count) + ")...";
            break;

        case WorkerEvent::Kind::CheckFinished:
            view_.busy = false;
            if (ev.ok) {
                replace_inventory(std::move(ev.apps), std::move(ev.icons), true);
            }
            if (!ev.rate_limit_label.empty()) {
                view_.rate_limit_label = ev.rate_limit_label;
            }
            view_.banner = ev.text;
            break;

        case WorkerEvent::Kind::InstallProgress:
            view_.modal = ModalKind::Progress;
            view_.modal_title = "Installing " + ev.text;
            view_.progress_step = ev.index + 1;
            view_.progress_steps = ev.total_count;
            view_.progress_bytes = ev.bytes;
            view_.progress_total = ev.total_bytes;
            view_.modal_body = "Step " + std::to_string(view_.progress_step) + "/" +
                               std::to_string(view_.progress_steps);
            break;

        case WorkerEvent::Kind::InstallItemDone:
            apply_app_update(ev.index, std::move(ev.single_app));
            if (ev.recovery_required) {
                view_.recovery_required = true;
                if (!ev.text.empty()) recovery_detail_ = ev.text;
            }
            if (!ev.ok && !ev.cancelled && !ev.text.empty()) {
                view_.modal = ModalKind::Error;
                view_.modal_title = ev.recovery_required ? "Recovery Required" : "Install Failed";
                view_.modal_body = ev.text;
            }
            break;

        case WorkerEvent::Kind::BatchFinished:
            view_.busy = false;
            if (ev.recovery_required) {
                view_.recovery_required = true;
            }
            if (view_.modal == ModalKind::Progress) {
                view_.modal = ModalKind::None;
            }
            view_.banner = ev.text;
            break;

        case WorkerEvent::Kind::SourceChanged:
            view_.busy = false;
            view_.recovery_required = ev.recovery_required;
            view_.banner = ev.text;
            view_.modal = ev.ok ? ModalKind::None : ModalKind::Error;
            if (!ev.ok) {
                view_.modal_title = "Source Action Failed";
                view_.modal_body = ev.text;
            }
            [[fallthrough]];
        case WorkerEvent::Kind::InventoryChanged: {
            const bool focus_valid = ev.ok && ev.focus_index && *ev.focus_index < ev.apps.size();
            replace_inventory(std::move(ev.apps), std::move(ev.icons), false);
            if (focus_valid) view_.active_filter = InventoryFilter::All;
            refresh_rows();
            if (focus_valid) {
                const auto row = std::lower_bound(row_indices_.begin(), row_indices_.end(), *ev.focus_index);
                if (row != row_indices_.end() && *row == *ev.focus_index) {
                    view_.selected = static_cast<std::size_t>(row - row_indices_.begin());
                    ensure_selection_visible();
                    open_primary_action();
                }
            }
            break;
        }

        case WorkerEvent::Kind::ReleaseNotesLoaded:
            if (view_.modal == ModalKind::ReleaseNotes && notes_index_ == ev.index) {
                view_.modal_body = ev.ok ? (ev.text.empty() ? "This release has no notes." : ev.text) :
                    "Release notes unavailable (" + ev.text +
                    "). Package metadata and updates remain available from catalog.";
                view_.notes_scroll = 0;
            }
            break;

        case WorkerEvent::Kind::KaihenDiagnosticsLoaded:
            view_.busy = false;
            if (ev.recovery_required) {
                view_.recovery_required = true;
            }
            break;

        case WorkerEvent::Kind::NetworkResetDone:
            if (ev.recovery_required) {
                view_.recovery_required = true;
            }
            break;
        }
    }
    return true;
}

void UpdaterController::ensure_selection_visible() {
    if (view_.rows.empty()) {
        view_.selected = 0;
        view_.scroll_offset = 0;
        return;
    }
    if (view_.selected >= view_.rows.size()) {
        view_.selected = view_.rows.size() - 1;
    }
    if (view_.selected < view_.scroll_offset) {
        view_.scroll_offset = view_.selected;
    } else if (view_.selected >= view_.scroll_offset + view_.visible_rows) {
        view_.scroll_offset = view_.selected - view_.visible_rows + 1;
    }
}

void UpdaterController::close_modal() {
    view_.modal = ModalKind::None;
    pending_action_ = PendingAction::None;
    pending_indices_.clear();
    notes_index_.reset();
    view_.notes_scroll = 0;
}

void UpdaterController::open_sources_menu() {
    view_.modal = ModalKind::SourceMenu;
    view_.modal_title = "Manage Sources";
    view_.menu_selected = 0;
    view_.menu_items = {"Add App from GitHub URL"};
    menu_actions_ = {MenuAction::AddApp};
    if (!row_indices_.empty()) {
        const auto& app = raw_apps_[row_indices_[view_.selected]];
        if (!app.protected_target && !app.unauthorized_target) {
            view_.menu_items.push_back("Bind / Switch Source for Selected App");
            menu_actions_.push_back(MenuAction::BindSource);
            if (app.binding && app.binding->can_restore_upstream()) {
                view_.menu_items.push_back("Restore Upstream Source");
                menu_actions_.push_back(MenuAction::RestoreUpstream);
            }
            if (app.has_custom_source && app.binding && app.binding->source_kind == SourceKind::CustomRepo) {
                view_.menu_items.push_back(std::string(kChannelMenuPrefix) +
                    (app.local.entry.prerelease ? "Prerelease -> Stable" : "Stable -> Prerelease") +
                    (app.local.entry.pinned_tag.empty() ? "" : " (Unpin Tag)"));
                menu_actions_.push_back(MenuAction::ToggleChannel);
            }
            if (app.binding || app.has_custom_source) {
                view_.menu_items.emplace_back(kUnbindMenuItem);
                menu_actions_.push_back(MenuAction::Unbind);
            }
            if (!app.candidate_assets.empty()) {
                view_.menu_items.emplace_back(kAssetMenuItem);
                menu_actions_.push_back(MenuAction::SelectAsset);
            }
            if (!app.manual_update_by_catalog) {
                view_.menu_items.emplace_back(app.manual_update_by_user ? kResumeManagedUpdates : kSetManualUpdate);
                menu_actions_.push_back(MenuAction::ToggleManualUpdate);
            }
        }
        if (app.release) {
            view_.menu_items.emplace_back(kNotesMenuItem);
            menu_actions_.push_back(MenuAction::ViewNotes);
        }
    }
    view_.menu_items.emplace_back(kDiagnosticsMenuItem);
    menu_actions_.push_back(MenuAction::Diagnostics);
}

void UpdaterController::select_menu_item() {
    if (view_.modal == ModalKind::AssetPicker) {
        const auto item = view_.menu_items[view_.menu_selected];
        const auto index = pending_indices_.front();
        close_modal();
        view_.busy = true;
        worker_.start_select_asset(index, item);
        return;
    }
    const auto action = menu_actions_[view_.menu_selected];
    close_modal();
    switch (action) {
    case MenuAction::Diagnostics:
        open_diagnostics();
        break;
    case MenuAction::ViewNotes:
        open_notes_modal();
        break;
    case MenuAction::SelectAsset:
        open_asset_picker(row_indices_[view_.selected]);
        break;
    case MenuAction::ToggleManualUpdate:
        view_.busy = true;
        worker_.start_toggle_manual_update(row_indices_[view_.selected]);
        break;
    case MenuAction::RestoreUpstream:
        view_.busy = true;
        worker_.start_restore_upstream(row_indices_[view_.selected]);
        break;
    case MenuAction::Unbind:
        view_.busy = true;
        worker_.start_unbind_source(row_indices_[view_.selected]);
        break;
    case MenuAction::ToggleChannel:
        view_.busy = true;
        worker_.start_toggle_custom_channel(row_indices_[view_.selected]);
        break;
    case MenuAction::AddApp:
        request_source_keyboard(false);
        break;
    case MenuAction::BindSource:
        request_source_keyboard(true);
        break;
    }
}

void UpdaterController::request_source_keyboard(bool bind) {
    keyboard_bind_index_ = bind ? std::optional(row_indices_[view_.selected]) : std::nullopt;
    keyboard_request_ = SwkbdRequest{bind ? "Bind / Switch Source" : "Add App from GitHub URL",
                                     "Enter owner/repo or a GitHub release URL",
                                     bind ? view_.rows[view_.selected].repo : "https://github.com/"};
}

void UpdaterController::render_diagnostics_modal() {
    view_.modal = ModalKind::Diagnostics;
    view_.modal_title = kDiagnosticsMenuItem;
    view_.modal_body = format_diagnostics_body(view_.kaihen_diagnostics);
}

void UpdaterController::open_diagnostics() {
    view_.notes_scroll = 0;
    view_.kaihen_diagnostics.sd = KaihenSdDiagnostics{};
    render_diagnostics_modal();
    view_.busy = true;
    worker_.start_kaihen_diagnostics();
}

void UpdaterController::open_asset_picker(std::size_t index) {
    view_.modal = ModalKind::AssetPicker;
    view_.modal_title = kAssetMenuItem;
    view_.menu_items = raw_apps_[index].candidate_assets;
    view_.menu_selected = 0;
    pending_indices_ = {index};
}

std::optional<SwkbdRequest> UpdaterController::take_keyboard_request() {
    return std::exchange(keyboard_request_, std::nullopt);
}

void UpdaterController::on_keyboard_submitted(const SwkbdResult& result) {
    tracker_.suppress();
    if (!result.submitted || result.text.empty()) return;
    view_.busy = true;
    if (keyboard_bind_index_) {
        worker_.start_bind_source(*keyboard_bind_index_, result.text);
    } else {
        view_.modal = ModalKind::Progress;
        view_.modal_title = "Looking up GitHub release";
        view_.modal_body = "Preparing installation";
        view_.progress_bytes = 0;
        view_.progress_total = 0;
        worker_.start_add_app(result.text);
    }
}

void UpdaterController::show_source_candidate() {
    const auto& app = raw_apps_[pending_indices_.front()];
    view_.modal_body = format_source_candidate_body(app, view_.rows[view_.selected],
                                                    app.catalog_candidates[candidate_index_], candidate_index_);
}

void UpdaterController::open_primary_action() {
    if (row_indices_.empty()) return;
    const auto index = row_indices_[view_.selected];
    const auto& app = raw_apps_[index];
    const auto& row = view_.rows[view_.selected];
    if (app.catalog_status == CatalogAppStatus::Unidentified) {
        request_source_keyboard(true);
        return;
    }
    if (app.catalog_status == CatalogAppStatus::SourceConfirmationRequired && !app.catalog_candidates.empty()) {
        pending_action_ = PendingAction::ConfirmSource;
        pending_indices_ = {index};
        candidate_index_ = 0;
        view_.notes_scroll = 0;
        view_.modal = ModalKind::ConfirmAction;
        view_.modal_title = "Confirm Source";
        view_.modal_confirm_label = "Confirm Source";
        view_.modal_focus_confirm = !app.identity_conflict;
        show_source_candidate();
        return;
    }
    if (!app.protected_target && !app.unauthorized_target && !app.candidate_assets.empty()) {
        open_asset_picker(index);
        return;
    }
    if (app.status == UpdateStatus::UpToDate) {
        open_notes_modal();
        return;
    }
    if (view_.recovery_required) {
        view_.modal = ModalKind::Error;
        view_.modal_title = "Recovery Required";
        view_.modal_body = format_recovery_blocked_body("Installs", recovery_detail_);
        return;
    }
    if (!can_install_app(app)) {
        view_.modal = ModalKind::Error;
        view_.modal_title = app_status_label(app);
        view_.modal_body = app.status_detail;
        return;
    }

    pending_action_ = PendingAction::SingleInstall;
    pending_indices_ = {index};
    view_.notes_scroll = 0;
    view_.modal = ModalKind::ConfirmAction;
    const bool unusual_version = app.status == UpdateStatus::LocalNewer || app.status == UpdateStatus::UnknownVersion;
    const bool switch_source = app.binding && app.binding->source_switched_pending_install;
    const bool reinstall = app.status == UpdateStatus::AssetChanged;
    view_.modal_focus_confirm = !app.explicit_install_confirmation && !unusual_version && !switch_source &&
                                !reinstall && app.has_cryptographic_verification;
    view_.modal_confirm_label = switch_source ? "Replace App" :
        reinstall ? "Reinstall Latest" : unusual_version ? "Overwrite" :
        app.status == UpdateStatus::NotInstalled ? "Install" : "Update";
    view_.modal_title = view_.modal_confirm_label + " " + row.name;
    view_.modal_body = format_single_install_body(app, row);
}

void UpdaterController::open_batch_confirm() {
    if (view_.recovery_required) {
        view_.modal = ModalKind::Error;
        view_.modal_title = "Recovery Required";
        view_.modal_body = format_recovery_blocked_body("Batch updates", recovery_detail_);
        return;
    }
    const auto indices = select_batch_update_indices(raw_apps_);
    view_.notes_scroll = 0;
    view_.modal_body = format_batch_confirm_body(raw_apps_, indices);
    if (indices.empty()) {
        view_.modal = ModalKind::ReleaseNotes;
        view_.modal_title = "No Eligible Batch Updates";
        notes_index_.reset();
        return;
    }
    pending_action_ = PendingAction::BatchInstall;
    pending_indices_ = indices;
    view_.modal = ModalKind::ConfirmAction;
    view_.modal_focus_confirm = true;
    view_.modal_title = "Batch Update (" + std::to_string(indices.size()) + " apps)";
    view_.modal_confirm_label = "Update All";
}

void UpdaterController::open_notes_modal() {
    if (view_.rows.empty() || view_.selected >= view_.rows.size()) {
        return;
    }
    const auto& row = view_.rows[view_.selected];
    view_.modal = ModalKind::ReleaseNotes;
    view_.notes_scroll = 0;
    view_.modal_title = row.name + (row.remote_version.empty() ? "" : (" " + row.remote_version));
    notes_index_ = row_indices_[view_.selected];
    const auto& release = raw_apps_[*notes_index_].release;
    view_.modal_body = release ? release->body : "";
    if (view_.modal_body.empty()) {
        if (release) {
            view_.modal_body = "Loading release notes from GitHub...";
            worker_.start_release_notes(*notes_index_);
        } else {
            view_.modal_body = "No release notes available.";
        }
    }
}

void UpdaterController::confirm_pending_action() {
    if (pending_indices_.empty()) {
        view_.modal = ModalKind::None;
        return;
    }
    view_.busy = true;
    if (pending_action_ == PendingAction::ConfirmSource) {
        const auto index = pending_indices_.front();
        const auto package_id = raw_apps_[index].catalog_candidates[candidate_index_].package_id;
        close_modal();
        worker_.start_confirm_source(index, package_id);
        return;
    }
    view_.modal = ModalKind::Progress;
    view_.progress_bytes = 0;
    view_.progress_total = 0;
    view_.progress_step = 1;
    view_.progress_steps = pending_indices_.size();
    view_.modal_title = "Preparing download...";
    view_.modal_body = "Step 1/" + std::to_string(view_.progress_steps);
    if (pending_action_ == PendingAction::BatchInstall) worker_.start_batch_install(pending_indices_);
    else worker_.start_install_indices(pending_indices_);
    pending_action_ = PendingAction::None;
    pending_indices_.clear();
}

bool UpdaterController::step_modal(bool dirty) {
    const auto& gesture = tracker_.touch();
    const bool up_step = tracker_.up_step();
    const bool down_step = tracker_.down_step();
    const bool a_down = tracker_.pressed(Button::A);
    const bool b_down = tracker_.pressed(Button::B);
    const bool x_down = tracker_.pressed(Button::X);
    const bool l_down = tracker_.pressed(Button::L);
    const bool r_down = tracker_.pressed(Button::R);
    const bool left_down = tracker_.pressed(Button::Left);
    const bool right_down = tracker_.pressed(Button::Right);
    const bool minus_down = tracker_.pressed(Button::Minus);

    if (view_.modal == ModalKind::LoadingInventory) return dirty;
    if (view_.modal == ModalKind::Progress) {
        if (b_down) {
            worker_.request_cancel();
            view_.modal_body = "Cancelling...";
            dirty = true;
        }
        return dirty;
    }
    if (view_.modal == ModalKind::SourceMenu || view_.modal == ModalKind::AssetPicker) {
        const auto count = view_.menu_items.size();
        if (up_step || down_step) {
            view_.menu_selected = (view_.menu_selected + (up_step ? count - 1 : 1)) % count;
            dirty = true;
        }
        if (b_down || minus_down || (gesture.tap && layout_.modal_close_btn.contains(gesture.tap_x, gesture.tap_y))) {
            close_modal();
            return true;
        }
        if (a_down) {
            select_menu_item();
            return true;
        }
        const auto first = view_.menu_selected / UiLayout::menu_capacity * UiLayout::menu_capacity;
        for (std::size_t i = 0; gesture.tap && i < UiLayout::menu_capacity && first + i < count; ++i) {
            if (layout_.source_menu_item_rect(i).contains(gesture.tap_x, gesture.tap_y)) {
                view_.menu_selected = first + i;
                select_menu_item();
                return true;
            }
        }
        return dirty;
    }
    if (view_.modal == ModalKind::ConfirmAction) {
        if (up_step || down_step) {
            if (pending_action_ == PendingAction::ConfirmSource) {
                const auto count = raw_apps_[pending_indices_.front()].catalog_candidates.size();
                candidate_index_ = (candidate_index_ + (up_step ? count - 1 : 1)) % count;
                show_source_candidate();
            } else {
                view_.notes_scroll = std::max(0, view_.notes_scroll + (up_step ? -1 : 1));
            }
            dirty = true;
        }
        if (left_down || right_down) {
            view_.modal_focus_confirm = !view_.modal_focus_confirm;
            dirty = true;
        }
        if ((a_down && view_.modal_focus_confirm) ||
            (gesture.tap && layout_.modal_confirm_btn.contains(gesture.tap_x, gesture.tap_y))) {
            confirm_pending_action();
            return true;
        }
        if (b_down || a_down || (gesture.tap && layout_.modal_cancel_btn.contains(gesture.tap_x, gesture.tap_y))) {
            close_modal();
            return true;
        }
        return dirty;
    }
    if (view_.modal == ModalKind::ReleaseNotes || view_.modal == ModalKind::Diagnostics) {
        if (up_step && view_.notes_scroll > 0) {
            --view_.notes_scroll;
            dirty = true;
        } else if (down_step) {
            ++view_.notes_scroll;
            dirty = true;
        } else if (view_.modal == ModalKind::Diagnostics && x_down && !view_.busy) {
            open_diagnostics();
            dirty = true;
        }
        if (b_down || l_down || r_down ||
            (gesture.tap && layout_.notes_close_btn.contains(gesture.tap_x, gesture.tap_y))) {
            close_modal();
            dirty = true;
        }
        return dirty;
    }
    if (b_down || a_down ||
        (gesture.tap && layout_.modal_close_btn.contains(gesture.tap_x, gesture.tap_y))) {
        view_.modal = ModalKind::None;
        dirty = true;
    }
    return dirty;
}

bool UpdaterController::step_main_list(bool dirty) {
    const auto& gesture = tracker_.touch();
    const bool up_step = tracker_.up_step();
    const bool down_step = tracker_.down_step();
    const bool a_down = tracker_.pressed(Button::A);
    const bool b_down = tracker_.pressed(Button::B);
    const bool x_down = tracker_.pressed(Button::X);
    const bool y_down = tracker_.pressed(Button::Y);
    const bool l_down = tracker_.pressed(Button::L);
    const bool r_down = tracker_.pressed(Button::R);
    const bool minus_down = tracker_.pressed(Button::Minus);

    const int filter_count = static_cast<int>(InventoryFilter::Count);
    if (l_down || r_down) {
        const int active = static_cast<int>(view_.active_filter);
        set_filter(static_cast<InventoryFilter>((active + (l_down ? filter_count - 1 : 1)) % filter_count));
        return true;
    }
    if (gesture.tap) {
        for (int i = 0; i < filter_count; ++i) {
            if (layout_.filter_rect(i).contains(gesture.tap_x, gesture.tap_y)) {
                set_filter(static_cast<InventoryFilter>(i));
                return true;
            }
        }
    }

    if (!view_.rows.empty()) {
        if (up_step) {
            if (view_.selected > 0) {
                --view_.selected;
            } else {
                view_.selected = view_.rows.size() - 1;
            }
            ensure_selection_visible();
            dirty = true;
        } else if (down_step) {
            view_.selected = (view_.selected + 1) % view_.rows.size();
            ensure_selection_visible();
            dirty = true;
        }
    }

    if (!view_.busy) {
        if (x_down) {
            view_.busy = true;
            view_.banner = "Checking GitHub releases...";
            worker_.start_check_all(false);
            dirty = true;
        } else if (y_down) {
            open_batch_confirm();
            dirty = true;
        } else if (a_down) {
            open_primary_action();
            dirty = true;
        } else if (minus_down) {
            open_sources_menu();
            dirty = true;
        }
    } else if (b_down) {
        worker_.request_cancel();
        view_.banner = "Cancelling...";
        dirty = true;
    }

    if (gesture.tap && !view_.rows.empty()) {
        for (std::size_t vi = 0; vi < layout_.visible_rows; ++vi) {
            const std::size_t idx = view_.scroll_offset + vi;
            if (idx >= view_.rows.size()) break;
            if (layout_.row_rect(vi).contains(gesture.tap_x, gesture.tap_y)) {
                if (view_.selected == idx && !view_.busy) {
                    open_primary_action();
                } else {
                    view_.selected = idx;
                }
                dirty = true;
                break;
            }
        }
    }

    return dirty;
}

bool UpdaterController::step(const InputSnapshot& input, bool& out_exit_requested) {
    out_exit_requested = false;
    bool dirty = handle_worker_events();

    tracker_.update(input);

    if (tracker_.pressed(Button::Plus)) {
        worker_.request_cancel();
        out_exit_requested = true;
        return dirty;
    }

    if (view_.modal != ModalKind::None) {
        return step_modal(dirty);
    }
    return step_main_list(dirty);
}

AppShell::AppShell(PlatformServices& platform, WorkerBackend& worker)
    : platform_(platform), worker_(worker) {}

ShellOutcome AppShell::run() {
    ScopedTeardowns teardowns{platform_, {}};
    struct WorkerShutdownGuard {
        WorkerBackend& worker;
        ~WorkerShutdownGuard() {
            worker.request_cancel();
            worker.shutdown();
        }
    } worker_guard{worker_};

    struct InitStep {
        const char* name;
        ServiceResult (PlatformServices::*init)();
        void (PlatformServices::*exit)();
        bool fatal_if_failed;
    };

    const InitStep steps[] = {
        {"exit_lock", &PlatformServices::init_exit_lock, &PlatformServices::exit_exit_lock, true},
        {"display", &PlatformServices::init_display, &PlatformServices::exit_display, true},
        {"input", &PlatformServices::init_input, &PlatformServices::exit_input, true},
        {"shared_font", &PlatformServices::init_shared_font, &PlatformServices::exit_shared_font, false},
        {"network", &PlatformServices::init_network, &PlatformServices::exit_network, false},
    };

    bool display_ready = false;
    bool network_ok = false;
    for (const auto& step : steps) {
        const ServiceResult res = (platform_.*step.init)();
        if (!res.ok) {
            if (step.fatal_if_failed) {
                if (display_ready) {
                    UpdaterView err_view;
                    err_view.viewport_w = platform_.viewport_width();
                    err_view.viewport_h = platform_.viewport_height();
                    err_view.init_error = true;
                    err_view.init_error_stage = step.name;
                    err_view.init_error_code = res.code;
                    platform_.render(err_view);
                    bool prev_plus = false;
                    for (;;) {
                        const InputSnapshot s = platform_.poll_frame();
                        if (!s.applet_running) break;
                        const bool p_down = s.plus_held && !prev_plus && !s.boundary_reset;
                        prev_plus = s.plus_held;
                        if (p_down) break;
                    }
                }
                return ShellOutcome{ShellExitReason::InitFailed, step.name, res.code};
            }
            continue;
        }
        teardowns.steps.push_back(step.exit);
        if (std::string_view(step.name) == "display") {
            display_ready = true;
        }
        if (std::string_view(step.name) == "network") {
            network_ok = true;
        }
    }

    UpdaterController controller(worker_,
                                 platform_.viewport_width(),
                                 platform_.viewport_height(),
                                 platform_.read_dark_theme(),
                                 network_ok && platform_.is_network_connected());
    platform_.render(controller.view());
    controller.set_kaihen_runtime(platform_.query_kaihen_runtime());

    for (;;) {
        const InputSnapshot snap = platform_.poll_frame();
        if (!snap.applet_running) {
            worker_.request_cancel();
            return ShellOutcome{ShellExitReason::AppletExit, {}, 0};
        }

        bool resized = false;
        if (snap.resolution_changed) {
            const ServiceResult resize_res = platform_.resize_display();
            if (!resize_res.ok) {
                worker_.request_cancel();
                return ShellOutcome{ShellExitReason::InitFailed, "display_resize", resize_res.code};
            }
            controller.set_viewport(platform_.viewport_width(), platform_.viewport_height());
            controller.set_theme(platform_.read_dark_theme());
            resized = true;
        }

        if (snap.network_resumed) {
            worker_.request_network_reset();
            controller.set_network_connected(platform_.is_network_connected());
            resized = true;
        }

        bool exit_req = false;
        bool dirty = controller.step(snap, exit_req);
        if (exit_req) {
            return ShellOutcome{ShellExitReason::UserPlus, {}, 0};
        }
        if (const auto request = controller.take_keyboard_request()) {
            controller.on_keyboard_submitted(platform_.prompt_software_keyboard(*request));
            dirty = true;
        }
        if (dirty || resized) {
            platform_.render(controller.view());
        }
    }
}

} // namespace kaiupdater

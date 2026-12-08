#include "kaiupdater/updater_shell.hpp"

#include <algorithm>
#include <cstdlib>
#include <unordered_set>
#include <utility>

#include "kaiupdater/ui_layout.hpp"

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
        r.release_notes = st.release->body;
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

} // namespace

UpdaterController::UpdaterController(WorkerBackend& worker,
                                     std::uint32_t viewport_w,
                                     std::uint32_t viewport_h,
                                     bool dark_theme,
                                     bool network_connected)
    : worker_(worker) {
    view_.viewport_w = viewport_w;
    view_.viewport_h = viewport_h;
    view_.dark_theme = dark_theme;
    view_.network_connected = network_connected;
    view_.modal = ModalKind::LoadingInventory;
    view_.modal_title = "Loading apps";
    view_.modal_body = "Scanning the SD card";
    view_.busy = true;
    const UiLayout layout = compute_ui_layout(viewport_w, viewport_h);
    view_.visible_rows = layout.visible_rows;
    worker_.start_load_inventory();
}

void UpdaterController::set_viewport(std::uint32_t w, std::uint32_t h) {
    view_.viewport_w = w;
    view_.viewport_h = h;
    const UiLayout layout = compute_ui_layout(w, h);
    view_.visible_rows = layout.visible_rows;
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

void UpdaterController::refresh_rows() {
    const std::string selected_id = view_.selected < view_.rows.size() ? view_.rows[view_.selected].id : "";
    view_.total_count = raw_apps_.size();
    view_.update_count = 0;
    view_.rows.clear();
    row_indices_.clear();
    std::unordered_set<std::string_view> seen_names;
    std::unordered_set<std::string_view> repeated_names;
    for (const auto& app : raw_apps_) {
        const auto& name = app.local.entry.name;
        if (!seen_names.insert(name).second) repeated_names.insert(name);
    }
    for (std::size_t i = 0; i < raw_apps_.size(); ++i) {
        const auto& app = raw_apps_[i];
        const bool update = app.status == UpdateStatus::UpdateAvailable;
        view_.update_count += update;
        bool visible = true;
        switch (view_.active_filter) {
        case InventoryFilter::Updates: visible = update; break;
        case InventoryFilter::UpToDate: visible = app.status == UpdateStatus::UpToDate; break;
        case InventoryFilter::Unidentified:
            visible = !app.manual_update_by_catalog && (!app.binding || app.identity_conflict || !app.binding->confirmed ||
                (app.local.installed && !app.local.nro.valid_nacp));
            break;
        default: break;
        }
        if (visible) {
            if (app.local.entry.id == selected_id) view_.selected = view_.rows.size();
            view_.rows.push_back(to_ui_row(app, i < icons_.size() ? icons_[i] : nullptr));
            view_.rows.back().show_target_in_list = repeated_names.contains(app.local.entry.name);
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

void UpdaterController::apply_app_update(std::size_t idx, const ManagedAppStatus& st) {
    if (idx >= raw_apps_.size()) return;
    raw_apps_[idx] = st;
    refresh_rows();
}

bool UpdaterController::handle_worker_events() {
    std::vector<WorkerEvent> events;
    worker_.poll_events(events);
    if (events.empty()) {
        return false;
    }

    for (const auto& ev : events) {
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
                raw_apps_.clear();
                icons_.clear();
                refresh_rows();
                view_.rows.clear();
                view_.banner = ev.text;
                view_.selected = 0;
                view_.scroll_offset = 0;
            } else {
                raw_apps_ = ev.apps;
                icons_ = ev.icons;
                refresh_rows();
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
            set_viewport(view_.viewport_w, view_.viewport_h);
            break;

        case WorkerEvent::Kind::CheckProgress:
            apply_app_update(ev.index, ev.single_app);
            if (!ev.rate_limit_label.empty()) {
                view_.rate_limit_label = ev.rate_limit_label;
            }
            view_.banner = "Checking releases (" + std::to_string(ev.index + 1) + "/" +
                           std::to_string(ev.total_count) + ")...";
            break;

        case WorkerEvent::Kind::CheckFinished:
            view_.busy = false;
            if (ev.ok) {
                raw_apps_ = ev.apps;
                icons_ = ev.icons;
                refresh_rows();
            }
            if (!ev.rate_limit_label.empty()) {
                view_.rate_limit_label = ev.rate_limit_label;
            }
            view_.banner = ev.text;
            set_viewport(view_.viewport_w, view_.viewport_h);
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
            apply_app_update(ev.index, ev.single_app);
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
            set_viewport(view_.viewport_w, view_.viewport_h);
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
        case WorkerEvent::Kind::InventoryChanged:
            raw_apps_ = ev.apps;
            icons_ = ev.icons;
            refresh_rows();
            if (ev.ok && ev.focus_index && *ev.focus_index < raw_apps_.size()) {
                set_filter(InventoryFilter::All);
                const auto row = std::ranges::find(row_indices_, *ev.focus_index);
                view_.selected = static_cast<std::size_t>(row - row_indices_.begin());
                ensure_selection_visible();
                open_primary_action();
            }
            break;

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
    if (!row_indices_.empty()) {
        const auto& app = raw_apps_[row_indices_[view_.selected]];
        if (!app.protected_target && !app.unauthorized_target) {
            view_.menu_items.push_back("Bind / Switch Source for Selected App");
            if (app.binding && app.binding->can_restore_upstream()) view_.menu_items.push_back("Restore Upstream Source");
            if (app.has_custom_source && app.binding && app.binding->source_kind == SourceKind::CustomRepo) {
                view_.menu_items.push_back(std::string(kChannelMenuPrefix) +
                    (app.local.entry.prerelease ? "Prerelease -> Stable" : "Stable -> Prerelease") +
                    (app.local.entry.pinned_tag.empty() ? "" : " (Unpin Tag)"));
            }
            if (app.binding || app.has_custom_source) view_.menu_items.emplace_back(kUnbindMenuItem);
            if (!app.candidate_assets.empty()) view_.menu_items.emplace_back(kAssetMenuItem);
            if (!app.manual_update_by_catalog) {
                view_.menu_items.emplace_back(app.manual_update_by_user ? kResumeManagedUpdates : kSetManualUpdate);
            }
        }
        if (app.release) view_.menu_items.emplace_back(kNotesMenuItem);
    }
    view_.menu_items.emplace_back(kDiagnosticsMenuItem);
}

void UpdaterController::select_menu_item() {
    const auto item = view_.menu_items[view_.menu_selected];
    if (view_.modal == ModalKind::AssetPicker) {
        const auto index = pending_indices_.front();
        close_modal();
        view_.busy = true;
        worker_.start_select_asset(index, item);
        return;
    }
    close_modal();
    if (item == kDiagnosticsMenuItem) {
        open_diagnostics();
    } else if (item == kNotesMenuItem) {
        open_notes_modal();
    } else if (item == kAssetMenuItem) {
        open_asset_picker(row_indices_[view_.selected]);
    } else if (item == kSetManualUpdate || item == kResumeManagedUpdates) {
        view_.busy = true;
        worker_.start_toggle_manual_update(row_indices_[view_.selected]);
    } else if (item == "Restore Upstream Source" || item == kUnbindMenuItem || item.starts_with(kChannelMenuPrefix)) {
        view_.busy = true;
        const auto index = row_indices_[view_.selected];
        if (item == kUnbindMenuItem) worker_.start_unbind_source(index);
        else if (item.starts_with(kChannelMenuPrefix)) worker_.start_toggle_custom_channel(index);
        else worker_.start_restore_upstream(index);
    } else {
        request_source_keyboard(item == "Bind / Switch Source for Selected App");
    }
}

void UpdaterController::request_source_keyboard(bool bind) {
    keyboard_bind_index_ = bind ? std::optional(row_indices_[view_.selected]) : std::nullopt;
    keyboard_request_ = SwkbdRequest{bind ? "Bind / Switch Source" : "Add App from GitHub URL",
                                     "Enter owner/repo or a GitHub release URL",
                                     bind ? view_.rows[view_.selected].repo : "https://github.com/"};
}

void UpdaterController::render_diagnostics_modal() {
    const auto& report = view_.kaihen_diagnostics;
    view_.modal = ModalKind::Diagnostics;
    view_.modal_title = kDiagnosticsMenuItem;
    view_.modal_body = "# Live libkaihen Runtime\n" + report.format_runtime_summary() +
        "\n\n# Shared Libraries\n" + report.format_system_json_summary() +
        "\n\nRead-only diagnostic: KaiUpdater never modifies kaiHEN, hbmenu, plugins, or bootstrap.bin.";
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
    suppress_until_release_ = true;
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
    const auto& candidate = app.catalog_candidates[candidate_index_];
    const auto& row = view_.rows[view_.selected];
    const auto matches_bound = [&](const CatalogCandidate& option) {
        if (!app.binding || app.binding->repo_slug.empty()) return false;
        if (option.package_id.empty()) {
            return app.binding->source_kind == SourceKind::CustomRepo &&
                   option.repo_slug == app.binding->repo_slug;
        }
        return app.binding->source_kind == SourceKind::CatalogPackage &&
               option.package_id == app.binding->package_id;
    };
    view_.modal_body = "Installed app: " + row.name + " (" +
        (row.local_version.empty() ? "version unavailable" : row.local_version) + ")\n";
    if (app.binding && !app.binding->repo_slug.empty()) {
        view_.modal_body += "Current binding: " + app.binding->repo_slug +
            (app.binding->source_kind == SourceKind::CustomRepo ? " (custom source)\n" : "\n");
    }
    view_.modal_body += candidate.canonical_repo_url + "\n" +
        (candidate.package_id.empty() ? std::string("Source type: Custom repository")
                                      : "Channel: " + std::string(catalog_channel_label(candidate.channel))) +
        (matches_bound(candidate) ? " (current binding)" : "") +
        "\n" + app.status_detail;
    if (app.catalog_candidates.size() > 1) {
        view_.modal_body += "\nSource " + std::to_string(candidate_index_ + 1) + "/" +
            std::to_string(app.catalog_candidates.size()) + "   Up / Down to browse all sources";
        for (const auto& option : app.catalog_candidates) {
            view_.modal_body += "\n" + option.repo_slug + " (" +
                (option.package_id.empty() ? "Custom" : catalog_channel_label(option.channel)) +
                (matches_bound(option) ? ", current binding)" : ")");
        }
    }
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
        view_.modal_body = recovery_blocked_body("Installs");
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
    view_.modal_body = app.status_detail;
    if (!app.has_cryptographic_verification && view_.modal_body.find(kLocalHashOnlyLabel) == std::string::npos) {
        view_.modal_body = std::string(kLocalHashOnlyLabel) + "\n" + view_.modal_body;
    }
    view_.modal_body += "\nSource: " + row.repo + "\nTarget: sdmc:/" + row.target_rel +
                       "\nRelease: " + app.release->tag_name + "\nAsset: " + app.selected_asset->name;
    if (app.catalog_status == CatalogAppStatus::StaleMetadata ||
        (app.binding && app.binding->source_kind == SourceKind::CatalogPackage && app.freshness == ReleaseFreshness::StaleCache)) {
        view_.modal_body += "\nWARNING: Catalog metadata freshness could not be verified.";
    }
    if (app.has_cryptographic_verification) view_.modal_body += "\nThe download will be checked against a known SHA-256 checksum.";
}

std::string UpdaterController::recovery_blocked_body(std::string_view blocked) const {
    constexpr std::string_view kPrefix = "Recovery needed: ";
    std::string detail = recovery_detail_;
    if (detail.starts_with(kPrefix)) detail.erase(0, kPrefix.size());
    std::string body = std::string(blocked) + " are blocked because a previous update didn't finish cleanly.";
    if (!detail.empty()) body += "\nDetails: " + detail;
    body += "\nRestart KaiUpdater to retry recovery. If it is still blocked, journal.json or state.json in "
            "sdmc:/config/kaiupdater/ may be damaged; check them and the files in sdmc:/config/kaiupdater/tmp/.";
    return body;
}

void UpdaterController::open_batch_confirm() {
    if (view_.recovery_required) {
        view_.modal = ModalKind::Error;
        view_.modal_title = "Recovery Required";
        view_.modal_body = recovery_blocked_body("Batch updates");
        return;
    }
    const auto indices = select_batch_update_indices(raw_apps_);
    view_.notes_scroll = 0;
    view_.modal_body = std::to_string(indices.size()) + " eligible apps";
    for (std::size_t i = 0; i < raw_apps_.size(); ++i) {
        if (std::binary_search(indices.begin(), indices.end(), i)) continue;
        const auto& app = raw_apps_[i];
        std::string reason = app_status_label(app);
        if (app.catalog_status == CatalogAppStatus::ManualUpdate) reason = app.status_detail.substr(0, app.status_detail.find('\n'));
        else if (app.binding && app.binding->source_switched_pending_install) reason = "Source replacement requires confirmation";
        else if (app.status == UpdateStatus::NotInstalled) reason = "Separate installation required";
        else if (app.status == UpdateStatus::UpdateAvailable) {
            if (app.catalog_status == CatalogAppStatus::StaleMetadata) reason = "Stale metadata";
            else if (!app.has_cryptographic_verification) reason = kLocalHashOnlyLabel;
            else if (!app.auto_batch_eligible) reason = "Manual confirmation required";
        }
        view_.modal_body += "\n" + app.local.entry.name + ": " + reason;
    }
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
    view_.modal_body = row.release_notes;
    if (view_.modal_body.empty()) {
        if (raw_apps_[*notes_index_].release) {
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
    view_.modal_body = "Starting download...";
    if (pending_action_ == PendingAction::BatchInstall) worker_.start_batch_install(pending_indices_);
    else worker_.start_install_indices(pending_indices_);
    pending_action_ = PendingAction::None;
    pending_indices_.clear();
}

bool UpdaterController::step(const InputSnapshot& input, bool& out_exit_requested) {
    out_exit_requested = false;
    bool dirty = handle_worker_events();

    const bool any_held = input.up_held || input.down_held || input.left_held || input.right_held ||
                          input.a_held || input.b_held || input.x_held || input.y_held ||
                          input.l_held || input.r_held || input.minus_held || input.plus_held || input.touch.active;
    if (input.boundary_reset) {
        suppress_until_release_ = true;
    } else if (suppress_until_release_ && !any_held) {
        suppress_until_release_ = false;
    }

    auto edge = [&](bool now, bool& prev) -> bool {
        const bool fire = !suppress_until_release_ && now && !prev;
        prev = now;
        return fire;
    };

    const bool minus_down = edge(input.minus_held, prev_minus_);
    const bool plus_down = edge(input.plus_held, prev_plus_);
    const bool a_down = edge(input.a_held, prev_a_);
    const bool b_down = edge(input.b_held, prev_b_);
    const bool x_down = edge(input.x_held, prev_x_);
    const bool y_down = edge(input.y_held, prev_y_);
    const bool l_down = edge(input.l_held, prev_l_);
    const bool r_down = edge(input.r_held, prev_r_);
    const bool left_down = edge(input.left_held, prev_left_);
    const bool right_down = edge(input.right_held, prev_right_);
    const bool up_step = up_rep_.step(input.up_held, suppress_until_release_);
    const bool down_step = down_rep_.step(input.down_held, suppress_until_release_);

    if (plus_down) {
        worker_.request_cancel();
        out_exit_requested = true;
        return dirty;
    }

    // Touch handling
    bool touch_tap = false;
    std::int32_t tap_x = 0;
    std::int32_t tap_y = 0;
    if (!suppress_until_release_) {
        if (input.touch.active && !prev_touch_) {
            touch_start_x_ = input.touch.x;
            touch_start_y_ = input.touch.y;
            touch_dragged_ = false;
        } else if (input.touch.active && prev_touch_) {
            if (std::abs(input.touch.y - touch_start_y_) > 18) {
                touch_dragged_ = true;
            }
        } else if (!input.touch.active && prev_touch_ && !touch_dragged_) {
            touch_tap = true;
            tap_x = touch_start_x_;
            tap_y = touch_start_y_;
        }
    }
    prev_touch_ = input.touch.active;

    if (view_.modal != ModalKind::None) {
        if (view_.modal == ModalKind::LoadingInventory) return dirty;
        if (view_.modal == ModalKind::Progress) {
            if (b_down) {
                worker_.request_cancel();
                view_.modal_body = "Cancelling...";
                dirty = true;
            }
            return dirty;
        }
        const UiLayout layout = compute_ui_layout(view_.viewport_w, view_.viewport_h);
        if (view_.modal == ModalKind::SourceMenu || view_.modal == ModalKind::AssetPicker) {
            const auto count = view_.menu_items.size();
            if (up_step || down_step) {
                view_.menu_selected = (view_.menu_selected + (up_step ? count - 1 : 1)) % count;
                dirty = true;
            }
            if (b_down || minus_down || (touch_tap && layout.modal_close_btn.contains(tap_x, tap_y))) {
                close_modal();
                return true;
            }
            if (a_down) {
                select_menu_item();
                return true;
            }
            const auto first = view_.menu_selected / UiLayout::menu_capacity * UiLayout::menu_capacity;
            for (std::size_t i = 0; touch_tap && i < UiLayout::menu_capacity && first + i < count; ++i) {
                if (layout.source_menu_item_rect(i).contains(tap_x, tap_y)) {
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
                (touch_tap && layout.modal_confirm_btn.contains(tap_x, tap_y))) {
                confirm_pending_action();
                return true;
            }
            if (b_down || a_down || (touch_tap && layout.modal_cancel_btn.contains(tap_x, tap_y))) {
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
                (touch_tap && compute_ui_layout(view_.viewport_w, view_.viewport_h)
                                  .notes_close_btn.contains(tap_x, tap_y))) {
                close_modal();
                dirty = true;
            }
            return dirty;
        }
        // ModalKind::Error
        if (b_down || a_down ||
            (touch_tap && compute_ui_layout(view_.viewport_w, view_.viewport_h)
                              .modal_close_btn.contains(tap_x, tap_y))) {
            view_.modal = ModalKind::None;
            dirty = true;
        }
        return dirty;
    }

    const int filter_count = static_cast<int>(InventoryFilter::Count);
    if (l_down || r_down) {
        const int active = static_cast<int>(view_.active_filter);
        set_filter(static_cast<InventoryFilter>((active + (l_down ? filter_count - 1 : 1)) % filter_count));
        return true;
    }
    if (touch_tap) {
        const auto layout = compute_ui_layout(view_.viewport_w, view_.viewport_h);
        for (int i = 0; i < filter_count; ++i) {
            if (layout.filter_rect(i).contains(tap_x, tap_y)) {
                set_filter(static_cast<InventoryFilter>(i));
                return true;
            }
        }
    }

    // Main list interactions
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

    if (touch_tap && !view_.rows.empty()) {
        const UiLayout layout = compute_ui_layout(view_.viewport_w, view_.viewport_h);
        for (std::size_t vi = 0; vi < layout.visible_rows; ++vi) {
            const std::size_t idx = view_.scroll_offset + vi;
            if (idx >= view_.rows.size()) break;
            if (layout.row_rect(vi).contains(tap_x, tap_y)) {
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
        if (std::string(step.name) == "display") {
            display_ready = true;
        }
        if (std::string(step.name) == "network") {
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

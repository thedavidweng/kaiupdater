#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "kaiupdater/input_tracker.hpp"
#include "kaiupdater/platform_services.hpp"
#include "kaiupdater/ui_layout.hpp"

namespace kaiupdater {

enum class ShellExitReason {
    UserPlus,
    AppletExit,
    InitFailed,
};

struct ShellOutcome {
    ShellExitReason reason = ShellExitReason::AppletExit;
    std::string failed_stage;
    std::uint32_t error_code = 0;

    bool succeeded() const { return reason != ShellExitReason::InitFailed; }
};

/// Pure host-testable controller driving UpdaterView from InputSnapshot and WorkerEvents.
class UpdaterController {
public:
    explicit UpdaterController(WorkerBackend& worker,
                               std::uint32_t viewport_w = 1920,
                               std::uint32_t viewport_h = 1080,
                               bool dark_theme = true,
                               bool network_connected = true);

    void set_viewport(std::uint32_t w, std::uint32_t h);
    void set_network_connected(bool connected);
    void set_theme(bool dark);
    void set_kaihen_runtime(const KaihenRuntimeStatus& runtime);

    bool step(const InputSnapshot& input, bool& out_exit_requested);
    std::optional<SwkbdRequest> take_keyboard_request();
    void on_keyboard_submitted(const SwkbdResult& result);
    const UpdaterView& view() const { return view_; }

private:
    enum class PendingAction {
        None,
        SingleInstall,
        BatchInstall,
        ConfirmSource,
    };

    enum class MenuAction {
        AddApp,
        BindSource,
        RestoreUpstream,
        ToggleChannel,
        Unbind,
        SelectAsset,
        ToggleManualUpdate,
        ViewNotes,
        Diagnostics,
    };

    bool handle_worker_events();
    void apply_app_update(std::size_t idx, ManagedAppStatus st);
    void replace_inventory(std::vector<ManagedAppStatus> apps,
                           std::vector<std::shared_ptr<const DecodedIcon>> icons,
                           bool rebuild_rows);
    void refresh_rows();
    void update_duplicate_name_flags();
    bool step_modal(bool dirty);
    bool step_main_list(bool dirty);
    void set_filter(InventoryFilter filter);
    void open_sources_menu();
    void request_source_keyboard(bool bind);
    void select_menu_item();
    void show_source_candidate();
    void close_modal();
    void open_primary_action();
    void open_batch_confirm();
    void open_notes_modal();
    void open_diagnostics();
    void render_diagnostics_modal();
    void open_asset_picker(std::size_t index);
    void confirm_pending_action();
    void ensure_selection_visible();

    WorkerBackend& worker_;
    UpdaterView view_;
    UiLayout layout_;
    std::vector<ManagedAppStatus> raw_apps_;
    std::vector<std::shared_ptr<const DecodedIcon>> icons_;
    std::vector<std::size_t> row_indices_;
    std::vector<bool> duplicate_name_flags_;
    std::vector<MenuAction> menu_actions_;
    std::optional<SwkbdRequest> keyboard_request_;
    std::optional<std::size_t> keyboard_bind_index_;
    std::size_t candidate_index_ = 0;
    std::optional<std::size_t> notes_index_;
    std::string recovery_detail_;

    InputTracker tracker_;

    PendingAction pending_action_ = PendingAction::None;
    std::vector<std::size_t> pending_indices_;
};

class AppShell {
public:
    AppShell(PlatformServices& platform, WorkerBackend& worker);
    ShellOutcome run();

private:
    PlatformServices& platform_;
    WorkerBackend& worker_;
};

} // namespace kaiupdater

#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "kaiupdater/async_worker.hpp"
#include "kaiupdater/input_tracker.hpp"
#include "kaiupdater/sha256.hpp"
#include "kaiupdater/ui_layout.hpp"
#include "kaiupdater/updater_shell.hpp"

namespace {

class MockWorker final : public kaiupdater::WorkerBackend {
public:
    bool load_called = false;
    bool check_called = false;
    bool reset_called = false;
    bool cancel_called = false;
    bool shutdown_called = false;
    std::size_t source_index = 0;
    std::string confirmed_package;
    std::vector<std::size_t> notes_requests;
    std::vector<std::size_t> installed_indices;
    std::vector<kaiupdater::WorkerEvent> queued;

    void start_load_inventory() override { load_called = true; }
    void start_check_all(bool) override { check_called = true; }
    void start_install_indices(std::vector<std::size_t> indices) override {
        installed_indices = std::move(indices);
    }
    void start_confirm_source(std::size_t index, std::string package_id) override {
        source_index = index;
        confirmed_package = std::move(package_id);
    }
    void start_release_notes(std::size_t index) override { notes_requests.push_back(index); }
    void start_restore_upstream(std::size_t index) override { restore_indices.push_back(index); }
    void start_unbind_source(std::size_t index) override { unbind_indices.push_back(index); }
    void start_toggle_custom_channel(std::size_t index) override { channel_indices.push_back(index); }
    void start_toggle_manual_update(std::size_t index) override { manual_indices.push_back(index); }
    void start_kaihen_diagnostics() override { diagnostics_called = true; }
    std::vector<std::size_t> restore_indices;
    std::vector<std::size_t> unbind_indices;
    std::vector<std::size_t> channel_indices;
    std::vector<std::size_t> manual_indices;
    bool diagnostics_called = false;
    void request_network_reset() override { reset_called = true; }
    void request_cancel() override { cancel_called = true; }
    void shutdown() override { shutdown_called = true; }
    void poll_events(std::vector<kaiupdater::WorkerEvent>& out_events) override {
        out_events.insert(out_events.end(),
                          std::make_move_iterator(queued.begin()),
                          std::make_move_iterator(queued.end()));
        queued.clear();
    }
};

kaiupdater::ManagedAppStatus make_item(const char* name,
                                       const char* local_ver,
                                       const char* remote_tag,
                                       kaiupdater::UpdateStatus st,
                                       bool prot = false,
                                       bool verified = true) {
    kaiupdater::ManagedAppStatus m;
    m.local.entry.name = name;
    m.local.entry.repo = std::string("owner/") + name;
    m.local.entry.canonical_target_rel = std::string("switch/") + name + "/" + name + ".nro";
    m.local.entry.id = m.local.entry.repo + "|" + m.local.entry.canonical_target_rel;
    m.local.effective_local_version = local_ver;
    m.status = st;
    m.protected_target = prot;
    m.has_cryptographic_verification = verified;
    if (remote_tag && remote_tag[0]) {
        kaiupdater::ReleaseMetadata rel;
        rel.id = 1;
        rel.tag_name = remote_tag;
        rel.body = "Bug fixes";
        m.release = rel;
        m.selected_asset = kaiupdater::ReleaseAsset{
            10, std::string(name) + ".nro", "https://ex/a.nro", 100,
            verified ? std::string(64, 'a') : std::string{}, ""};
    }
    return m;
}

void test_controller_flow() {
    MockWorker worker;
    kaiupdater::UpdaterController ctrl(worker);
    assert(worker.load_called);
    assert(ctrl.view().busy);
    assert(ctrl.view().modal == kaiupdater::ModalKind::LoadingInventory);

    kaiupdater::WorkerEvent progress;
    progress.kind = kaiupdater::WorkerEvent::Kind::InventoryProgress;
    progress.index = 2;
    progress.total_count = 4;
    progress.text = "Preparing app list";
    worker.queued.push_back(progress);
    bool exit_req = false;
    assert(ctrl.step({}, exit_req));
    assert(ctrl.view().progress_step == 2 && ctrl.view().progress_steps == 4);
    assert(ctrl.view().modal_body == "Preparing app list");

    // Deliver InventoryLoaded with 2 apps
    kaiupdater::WorkerEvent inv;
    inv.kind = kaiupdater::WorkerEvent::Kind::InventoryLoaded;
    inv.ok = true;
    inv.apps = {
        make_item("AppA", "0.1.0", "v0.2.0", kaiupdater::UpdateStatus::UpdateAvailable),
        make_item("AppB", "0.3.0", "v0.2.0", kaiupdater::UpdateStatus::LocalNewer),
    };
    worker.queued.push_back(inv);

    assert(ctrl.step(kaiupdater::InputSnapshot{}, exit_req));
    assert(!ctrl.view().busy);
    assert(ctrl.view().modal == kaiupdater::ModalKind::None);
    assert(ctrl.view().rows.size() == 2);

    // Held-button boundary reset suppresses A until released
    kaiupdater::InputSnapshot held_a;
    held_a.boundary_reset = true;
    held_a.a_held = true;
    (void)ctrl.step(held_a, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::None);
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);

    // Press X to check all
    kaiupdater::InputSnapshot press_x;
    press_x.x_held = true;
    assert(ctrl.step(press_x, exit_req));
    assert(worker.check_called);
    assert(ctrl.view().busy);

    worker.queued.push_back(kaiupdater::WorkerEvent{
        kaiupdater::WorkerEvent::Kind::CheckFinished, 0, 2, 0, 0, true, false, "Checked 2 apps", "59/60", inv.apps, {}, {}, 0, 0});
    assert(ctrl.step(kaiupdater::InputSnapshot{}, exit_req));
    assert(!ctrl.view().busy);

    // Press Y to batch update (only AppA eligible)
    kaiupdater::InputSnapshot press_y;
    press_y.y_held = true;
    assert(ctrl.step(press_y, exit_req));
    assert(ctrl.view().modal == kaiupdater::ModalKind::ConfirmAction);
    assert(ctrl.view().modal_focus_confirm);

    // Press A to confirm batch update
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
    kaiupdater::InputSnapshot press_a;
    press_a.a_held = true;
    assert(ctrl.step(press_a, exit_req));
    assert(worker.installed_indices.size() == 1 && worker.installed_indices[0] == 0);
    assert(ctrl.view().modal == kaiupdater::ModalKind::Progress);

    // Press B to cancel download
    kaiupdater::InputSnapshot press_b;
    press_b.b_held = true;
    (void)ctrl.step(press_b, exit_req);
    assert(worker.cancel_called);

    // Finish batch and cycle to Unidentified via L
    worker.queued.push_back(kaiupdater::WorkerEvent{
        kaiupdater::WorkerEvent::Kind::BatchFinished, 0, 0, 0, 0, false, true, "Cancelled", "", {}, {}, {}, 0, 0});
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::None);

    kaiupdater::InputSnapshot press_l;
    press_l.l_held = true;
    assert(ctrl.step(press_l, exit_req));
    assert(ctrl.view().active_filter == kaiupdater::InventoryFilter::Unidentified);
    assert(ctrl.view().modal == kaiupdater::ModalKind::None);

    // Press Plus to exit
    kaiupdater::InputSnapshot press_plus;
    press_plus.plus_held = true;
    (void)ctrl.step(press_plus, exit_req);
    assert(exit_req);
}

void test_recovery_block_and_unverified_disclosure() {
    MockWorker worker;
    kaiupdater::UpdaterController ctrl(worker);

    kaiupdater::WorkerEvent inv;
    inv.kind = kaiupdater::WorkerEvent::Kind::InventoryLoaded;
    inv.ok = true;
    inv.recovery_required = true;
    inv.text = "Recovery needed: corrupt journal";
    inv.apps = {
        make_item("VerifiedApp", "0.1.0", "v0.2.0", kaiupdater::UpdateStatus::UpdateAvailable, false, true),
        make_item("UnverifiedApp", "0.1.0", "v0.2.0", kaiupdater::UpdateStatus::UpdateAvailable, false, false),
        make_item("ChangedApp", "0.2.0", "v0.2.0", kaiupdater::UpdateStatus::AssetChanged, false, true),
    };
    worker.queued.push_back(inv);

    bool exit_req = false;
    assert(ctrl.step(kaiupdater::InputSnapshot{}, exit_req));
    assert(ctrl.view().recovery_required);
    assert(ctrl.view().modal == kaiupdater::ModalKind::Error);

    // Dismiss Error modal with B
    kaiupdater::InputSnapshot pb;
    pb.b_held = true;
    (void)ctrl.step(pb, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::None);
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);

    // Pressing A or Y while recovery_required is true MUST stay blocked with Error modal
    kaiupdater::InputSnapshot pa;
    pa.a_held = true;
    (void)ctrl.step(pa, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::Error);
    assert(worker.installed_indices.empty());
    assert(ctrl.view().modal_body.find("Details: corrupt journal") != std::string::npos);
    assert(ctrl.view().modal_body.find("journal.json or state.json") != std::string::npos);

    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
    (void)ctrl.step(pb, exit_req);
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);

    kaiupdater::InputSnapshot py;
    py.y_held = true;
    (void)ctrl.step(py, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::Error);
    assert(worker.installed_indices.empty());
}

void write_le32_u(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

void write_le64_u(std::vector<std::uint8_t>& buf, std::size_t off, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

std::vector<std::uint8_t> build_nro(const char* ver) {
    constexpr std::uint32_t kNroSize = 0x200;
    constexpr std::uint32_t kAsetHdr = 0x38;
    constexpr std::uint32_t kNacpSize = 0x4000;
    std::vector<std::uint8_t> buf(kNroSize + kAsetHdr + kNacpSize, 0);
    write_le32_u(buf, 4, 0x80);
    write_le32_u(buf, 0x10, 0x304F524Eu);
    write_le32_u(buf, 0x18, kNroSize);
    write_le32_u(buf, 0x80, 0x30444F4Du);
    write_le32_u(buf, 0x80 + 0x1C, 0x304E554Fu);
    write_le32_u(buf, 0x80 + 0x20, 2);
    write_le32_u(buf, 0x80 + 0x24, 1);
    write_le32_u(buf, kNroSize, 0x54455341u);
    write_le64_u(buf, kNroSize + 24, kAsetHdr);
    write_le64_u(buf, kNroSize + 32, kNacpSize);
    const std::size_t nacp = kNroSize + kAsetHdr;
    std::memcpy(buf.data() + nacp, "WorkerApp", 9);
    std::memcpy(buf.data() + nacp + 0x3060, ver, std::strlen(ver));
    return buf;
}

class AsyncMockHttp final : public kaiupdater::HttpClient {
public:
    std::string release_json;
    std::vector<std::uint8_t> nro_bytes;

    kaiupdater::HttpResponse get(const kaiupdater::HttpRequest&, const std::atomic<bool>*) override {
        kaiupdater::HttpResponse r;
        r.status_code = 200;
        r.body = release_json;
        return r;
    }

    bool download_to_file(const kaiupdater::HttpRequest&,
                          const std::filesystem::path& dest,
                          kaiupdater::DownloadProgressFn,
                          const std::atomic<bool>*,
                          kaiupdater::HttpResponse& out_response) override {
        std::filesystem::create_directories(dest.parent_path());
        std::ofstream ofs(dest, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(nro_bytes.data()),
                  static_cast<std::streamsize>(nro_bytes.size()));
        out_response.status_code = 200;
        return true;
    }
};

void test_async_worker_end_to_end() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_async";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    std::filesystem::create_directories(sdmc / "config/kaiupdater");
    std::filesystem::create_directories(sdmc / "switch/WorkerApp");

    const auto old_nro = build_nro("0.1.0");
    const auto new_nro = build_nro("0.2.0");
    {
        std::ofstream ofs(sdmc / "switch/WorkerApp/WorkerApp.nro", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(old_nro.data()), static_cast<std::streamsize>(old_nro.size()));
    }
    {
        std::ofstream ofs(sdmc / "config/kaiupdater/repos.json");
        ofs << R"({"apps":[{"name":"WorkerApp","repo":"owner/worker","asset":"WorkerApp.nro","target":"sdmc:/switch/WorkerApp/WorkerApp.nro"}]})";
    }

    AsyncMockHttp http;
    http.nro_bytes = new_nro;
    http.release_json = std::string(R"({"id":77,"tag_name":"v0.2.0","body":"Notes","assets":[{"id":9,"name":"WorkerApp.nro","browser_download_url":"https://ex/W.nro","size":)") +
                        std::to_string(new_nro.size()) + R"(,"digest":"sha256:)" +
                        kaiupdater::sha256_hex(new_nro) + R"("}]})";

    kaiupdater::AsyncWorker worker(http, sdmc);
    kaiupdater::UpdaterController ctrl(worker);

    bool exit_req = false;
    for (int i = 0; i < 100 && ctrl.view().busy; ++i) {
        (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(!ctrl.view().busy);
    assert(ctrl.view().rows.size() == 1);
    assert(ctrl.view().rows[0].local_version == "0.1.0");
    assert(!ctrl.view().rows[0].show_target_in_list);

    // Check releases via X
    kaiupdater::InputSnapshot px;
    px.x_held = true;
    (void)ctrl.step(px, exit_req);
    for (int i = 0; i < 100 && ctrl.view().busy; ++i) {
        (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(!ctrl.view().busy);
    assert(ctrl.view().rows[0].status == kaiupdater::UpdateStatus::UpdateAvailable);

    // Trigger update via A -> Confirm A
    kaiupdater::InputSnapshot pa;
    pa.a_held = true;
    (void)ctrl.step(pa, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::ConfirmAction);
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
    (void)ctrl.step(kaiupdater::InputSnapshot{.right_held = true}, exit_req);
    (void)ctrl.step(pa, exit_req);
    for (int i = 0; i < 100 && ctrl.view().busy; ++i) {
        (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(!ctrl.view().busy);
    assert(ctrl.view().rows[0].status == kaiupdater::UpdateStatus::UpToDate);
    assert(ctrl.view().rows[0].local_version == "0.2.0");

    std::filesystem::remove_all(tmp);
}

void test_unidentified_copies_in_inventory() {
    using namespace kaiupdater;
    const auto sdmc = std::filesystem::temp_directory_path() / "kaiupdater_test_unidentified";
    std::filesystem::remove_all(sdmc);
    std::filesystem::create_directories(sdmc / "switch");
    const auto nro = build_nro("0.1.0");
    for (const char* name : {"worker-main.nro", "worker-test.nro"}) {
        std::ofstream file(sdmc / "switch" / name, std::ios::binary);
        file.write(reinterpret_cast<const char*>(nro.data()), static_cast<std::streamsize>(nro.size()));
    }

    AsyncMockHttp http;
    AsyncWorker worker(http, sdmc);
    UpdaterController controller(worker);
    bool exit_requested = false;
    for (int attempt = 0; attempt < 100 && controller.view().busy; ++attempt) {
        controller.step({}, exit_requested);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto& rows = controller.view().rows;
    assert(rows.size() == 2);
    assert(rows[0].target_rel != rows[1].target_rel);
    for (const auto& row : rows) {
        assert(row.local_version == "0.1.0");
        assert(row.show_target_in_list);
        assert(row.catalog_status);
        assert(std::string_view(catalog_app_status_label(*row.catalog_status)) == "Unidentified");
    }
    controller.step({.a_held = true}, exit_requested);
    const auto keyboard = controller.take_keyboard_request();
    assert(keyboard && keyboard->header_text == "Bind / Switch Source");
    std::filesystem::remove_all(sdmc);
}

void test_ui_layout_geometry() {
    auto inside = [](const kaiupdater::Rect& inner, const kaiupdater::Rect& outer) {
        return inner.x >= outer.x && inner.y >= outer.y &&
               inner.x + inner.w <= outer.x + outer.w && inner.y + inner.h <= outer.y + outer.h;
    };
    for (const auto& [w, h] : {std::pair{1920u, 1080u}, std::pair{1280u, 720u}, std::pair{3840u, 2160u}}) {
        const kaiupdater::UiLayout l = kaiupdater::compute_ui_layout(w, h);
        assert(l.visible_rows >= 1);
        assert(inside(l.row_rect(l.visible_rows - 1), l.list_area));
        assert(l.sidebar.x + l.sidebar.w <= l.list_area.x);
        assert(l.list_area.y + l.list_area.h <= l.footer.y);
        assert(inside(l.banner, l.sidebar));
        assert(inside(l.modal_cancel_btn, l.modal_box) && inside(l.modal_confirm_btn, l.modal_box));
        assert(l.modal_cancel_btn.x + l.modal_cancel_btn.w <= l.modal_confirm_btn.x);
        assert(inside(l.notes_close_btn, l.notes_box));
        assert(l.notes_box.y >= 0 && l.notes_box.y + l.notes_box.h <= static_cast<int>(h));
    }
}

void test_filters_fork_confirmation_and_reinstall() {
    using namespace kaiupdater;
    MockWorker worker;
    UpdaterController ctrl(worker);
    WorkerEvent inv;
    inv.ok = true;
    auto up_to_date = make_item("Current", "2.0", "2.0", UpdateStatus::UpToDate);
    up_to_date.binding.emplace().confirmed = true;
    auto different = make_item("Replaced", "1.0", "1.0", UpdateStatus::AssetChanged);
    different.catalog_status = CatalogAppStatus::DifferentBuildReplacedAsset;
    different.binding.emplace().confirmed = true;
    auto update = make_item("Updates", "1.0", "2.0", UpdateStatus::UpdateAvailable);
    update.binding.emplace().confirmed = true;
    auto unknown = make_item("Starship", "1.0", "", UpdateStatus::NotChecked);
    unknown.catalog_status = CatalogAppStatus::SourceConfirmationRequired;
    CatalogCandidate first;
    first.package_id = "first-port";
    first.repo_slug = "team/first-port";
    first.canonical_repo_url = "https://github.com/team/first-port";
    CatalogCandidate second = first;
    second.package_id = "second-port";
    second.repo_slug = "fork/second-port";
    second.canonical_repo_url = "https://github.com/fork/second-port";
    second.channel = CatalogChannel::Prerelease;
    unknown.catalog_candidates = {first, second};
    inv.apps = {up_to_date, different, update, unknown};
    worker.queued.push_back(inv);
    bool exit_requested = false;
    const auto press = [&](InputSnapshot input) {
        ctrl.step(input, exit_requested);
        ctrl.step({}, exit_requested);
    };
    press({});
    assert(ctrl.view().rows.size() == 4 && ctrl.view().total_count == 4 && ctrl.view().update_count == 1);
    press({.r_held = true});
    assert(ctrl.view().active_filter == InventoryFilter::Updates && ctrl.view().rows.size() == 1);
    assert(ctrl.view().rows.front().name == "Updates");
    press({.r_held = true});
    assert(ctrl.view().active_filter == InventoryFilter::UpToDate && ctrl.view().rows.front().name == "Current");
    press({.r_held = true});
    assert(ctrl.view().active_filter == InventoryFilter::Unidentified && ctrl.view().rows.front().name == "Starship");

    press({.y_held = true});
    assert(ctrl.view().modal == ModalKind::ConfirmAction);
    assert(ctrl.view().modal_body.find("1 eligible") != std::string::npos);
    assert(ctrl.view().modal_body.find("Replaced: Different build / replaced asset") != std::string::npos);
    assert(ctrl.view().modal_body.find("Starship: Source confirmation required") != std::string::npos);
    press({.b_held = true});

    press({.a_held = true});
    assert(ctrl.view().modal_confirm_label == "Confirm Source");
    assert(ctrl.view().modal_body.find("Starship (1.0)") != std::string::npos);
    assert(ctrl.view().modal_body.find(first.canonical_repo_url) != std::string::npos);
    assert(ctrl.view().modal_body.find(second.repo_slug) != std::string::npos);
    press({.down_held = true});
    assert(ctrl.view().modal_body.find(second.canonical_repo_url) != std::string::npos);
    assert(ctrl.view().modal_body.find("Channel: Prerelease") != std::string::npos);
    press({.a_held = true});
    assert(worker.source_index == 3 && worker.confirmed_package == second.package_id && worker.installed_indices.empty());

    inv.kind = WorkerEvent::Kind::SourceChanged;
    inv.apps[3].binding.emplace().confirmed = true;
    worker.queued.push_back(inv);
    press({});
    const auto all = compute_ui_layout(1920, 1080).filter_rect(0);
    press({.touch = {true, all.x + all.w / 2, all.y + all.h / 2}});
    assert(ctrl.view().active_filter == InventoryFilter::All);
    press({.down_held = true});
    press({.a_held = true});
    assert(ctrl.view().modal == ModalKind::ConfirmAction);
    assert(ctrl.view().modal_confirm_label == "Reinstall Latest" && !ctrl.view().modal_focus_confirm);
    press({.right_held = true});
    press({.a_held = true});
    assert(worker.installed_indices == std::vector<std::size_t>{1});
}

void test_release_notes_loading_and_failure() {
    using namespace kaiupdater;
    MockWorker worker;
    UpdaterController controller(worker);
    WorkerEvent inventory;
    inventory.kind = WorkerEvent::Kind::InventoryLoaded;
    inventory.ok = true;
    inventory.apps = {make_item("App", "1.0", "v2.0", UpdateStatus::UpdateAvailable)};
    inventory.apps.front().catalog_status = CatalogAppStatus::UpdateAvailable;
    inventory.apps.front().release->body.clear();
    worker.queued.push_back(inventory);
    bool exit_requested = false;
    const auto press = [&](InputSnapshot buttons) {
        controller.step({}, exit_requested);
        controller.step(buttons, exit_requested);
    };
    const auto open_notes = [&] {
        press({.minus_held = true});
        const auto& view = controller.view();
        while (view.menu_items[view.menu_selected] != "View Release Notes") press({.down_held = true});
        press({.a_held = true});
        assert(view.modal == ModalKind::ReleaseNotes);
        assert(view.modal_body == "Loading release notes from GitHub...");
    };
    open_notes();
    assert(worker.notes_requests == std::vector<std::size_t>{0});
    worker.queued.push_back({.kind = WorkerEvent::Kind::ReleaseNotesLoaded, .ok = true, .text = "# Changes\n- Fixed playback",
                             .rate_limit_label = {}, .apps = {}, .icons = {}, .single_app = {}});
    press({.down_held = true});
    assert(controller.view().modal_body == "# Changes\n- Fixed playback");
    assert(controller.view().notes_scroll == 1);
    press({.b_held = true});

    open_notes();
    assert(worker.notes_requests.size() == 2);
    worker.queued.push_back({.kind = WorkerEvent::Kind::ReleaseNotesLoaded, .text = "offline",
                             .rate_limit_label = {}, .apps = {}, .icons = {}, .single_app = {}});
    controller.step({}, exit_requested);
    assert(controller.view().modal == ModalKind::ReleaseNotes);
    assert(controller.view().modal_body ==
        "Release notes unavailable (offline). Package metadata and updates remain available from catalog.");
    assert(controller.view().rows.front().catalog_status == CatalogAppStatus::UpdateAvailable);
}

void test_release_notes_touch_close() {
    MockWorker worker;
    kaiupdater::UpdaterController ctrl(worker);
    kaiupdater::WorkerEvent inv;
    inv.kind = kaiupdater::WorkerEvent::Kind::InventoryLoaded;
    inv.ok = true;
    inv.apps = {make_item("AppA", "0.2.0", "v0.2.0", kaiupdater::UpdateStatus::UpToDate)};
    worker.queued.push_back(inv);
    bool exit_req = false;
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);

    kaiupdater::InputSnapshot r;
    r.a_held = true;
    (void)ctrl.step(r, exit_req);
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::ReleaseNotes);

    const kaiupdater::UiLayout l = kaiupdater::compute_ui_layout(1920, 1080);
    kaiupdater::InputSnapshot touch;
    touch.touch = {true, l.notes_close_btn.x + l.notes_close_btn.w / 2, l.notes_close_btn.y + l.notes_close_btn.h / 2};
    (void)ctrl.step(touch, exit_req);
    (void)ctrl.step(kaiupdater::InputSnapshot{}, exit_req);
    assert(ctrl.view().modal == kaiupdater::ModalKind::None);
}

void test_input_tracker_edges_and_suppression() {
    using namespace kaiupdater;
    InputTracker tracker;
    InputSnapshot input{};

    tracker.update(input);
    assert(!tracker.pressed(Button::A));

    input.a_held = true;
    tracker.update(input);
    assert(tracker.pressed(Button::A));
    tracker.update(input);
    assert(!tracker.pressed(Button::A));

    input.a_held = false;
    tracker.update(input);
    assert(!tracker.pressed(Button::A));
    input.a_held = true;
    tracker.update(input);
    assert(tracker.pressed(Button::A));

    InputSnapshot reset{};
    reset.boundary_reset = true;
    reset.b_held = true;
    tracker.update(reset);
    assert(!tracker.pressed(Button::B));
    assert(tracker.suppress_until_release());
    InputSnapshot held{};
    held.b_held = true;
    tracker.update(held);
    assert(!tracker.pressed(Button::B));
    assert(tracker.suppress_until_release());
    tracker.update(InputSnapshot{});
    assert(!tracker.suppress_until_release());
    tracker.update(held);
    assert(tracker.pressed(Button::B));

    tracker.suppress();
    InputSnapshot x_press{};
    x_press.x_held = true;
    tracker.update(x_press);
    assert(!tracker.pressed(Button::X));
}

void test_input_tracker_nav_repeater() {
    using namespace kaiupdater;
    InputTracker tracker;
    InputSnapshot input{};
    input.up_held = true;

    tracker.update(input);
    assert(tracker.up_step());
    int frames_until_repeat = 0;
    for (int i = 0; i < 30; ++i) {
        tracker.update(input);
        if (tracker.up_step()) {
            frames_until_repeat = i + 1;
            break;
        }
    }
    assert(frames_until_repeat == 18);
    int frames_to_next = 0;
    for (int i = 0; i < 10; ++i) {
        tracker.update(input);
        if (tracker.up_step()) {
            frames_to_next = i + 1;
            break;
        }
    }
    assert(frames_to_next == 4);

    tracker.update(InputSnapshot{});
    input.up_held = false;
    input.down_held = true;
    tracker.update(input);
    assert(tracker.down_step());
}

void test_input_tracker_touch_gestures() {
    using namespace kaiupdater;
    {
        InputTracker tracker;
        InputSnapshot press{};
        press.touch = {true, 100, 200};
        tracker.update(press);
        assert(!tracker.touch().tap);
        InputSnapshot release{};
        tracker.update(release);
        assert(tracker.touch().tap);
        assert(tracker.touch().tap_x == 100 && tracker.touch().tap_y == 200);
        tracker.update(release);
        assert(!tracker.touch().tap);
    }
    {
        InputTracker tracker;
        InputSnapshot press{};
        press.touch = {true, 100, 200};
        tracker.update(press);
        InputSnapshot dragged{};
        dragged.touch = {true, 100, 200 + 19};
        tracker.update(dragged);
        tracker.update(InputSnapshot{});
        assert(!tracker.touch().tap);
    }
    {
        InputTracker tracker;
        InputSnapshot press{};
        press.touch = {true, 100, 200};
        tracker.update(press);
        InputSnapshot small_move{};
        small_move.touch = {true, 100, 200 + 18};
        tracker.update(small_move);
        tracker.update(InputSnapshot{});
        assert(tracker.touch().tap);
    }
}

void test_menu_action_dispatch() {
    using namespace kaiupdater;
    MockWorker worker;
    UpdaterController ctrl(worker);
    WorkerEvent inv;
    inv.kind = WorkerEvent::Kind::InventoryLoaded;
    inv.ok = true;
    auto app = make_item("MenuApp", "1.0", "v2.0", UpdateStatus::UpdateAvailable);
    app.binding.emplace().confirmed = true;
    app.binding->source_kind = SourceKind::CustomRepo;
    app.binding->repo_slug = "custom/repo";
    app.has_custom_source = true;
    inv.apps = {app};
    worker.queued.push_back(inv);
    bool exit_req = false;
    ctrl.step({}, exit_req);

    const auto press = [&](InputSnapshot input) {
        ctrl.step(input, exit_req);
        ctrl.step({}, exit_req);
    };
    const auto open_menu = [&] {
        press({.minus_held = true});
        assert(ctrl.view().modal == ModalKind::SourceMenu);
    };
    const auto complete_busy = [&] {
        WorkerEvent done;
        done.kind = WorkerEvent::Kind::SourceChanged;
        done.ok = true;
        done.apps = inv.apps;
        worker.queued.push_back(done);
        ctrl.step({}, exit_req);
        assert(!ctrl.view().busy);
    };
    const auto select_item = [&](std::string_view label) {
        const auto& items = ctrl.view().menu_items;
        std::size_t target = 0;
        bool found = false;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (std::string_view(items[i]).starts_with(label)) {
                target = i;
                found = true;
                break;
            }
        }
        assert(found);
        while (ctrl.view().menu_selected != target) press({.down_held = true});
        press({.a_held = true});
    };

    const auto& items_probe = [&] {
        open_menu();
        return ctrl.view().menu_items;
    }();
    bool has_unbind = false;
    bool has_channel = false;
    bool has_manual = false;
    for (const auto& item : items_probe) {
        has_unbind = has_unbind || item == "Unbind / Remove Custom Source";
        has_channel = has_channel || std::string_view(item).starts_with("Switch Channel: ");
        has_manual = has_manual || item == "Update Manually";
    }
    assert(has_unbind && has_channel && has_manual);

    select_item("Unbind / Remove Custom Source");
    assert(worker.unbind_indices == std::vector<std::size_t>{0});

    complete_busy();
    open_menu();
    select_item("Switch Channel: ");
    assert(worker.channel_indices == std::vector<std::size_t>{0});

    complete_busy();
    open_menu();
    select_item("Update Manually");
    assert(worker.manual_indices == std::vector<std::size_t>{0});

    complete_busy();
    open_menu();
    select_item("kaiHEN System Diagnostics");
    assert(worker.diagnostics_called);
    assert(ctrl.view().modal == ModalKind::Diagnostics);
}

void test_release_notes_read_inventory_body_without_row_copy() {
    using namespace kaiupdater;
    MockWorker worker;
    UpdaterController ctrl(worker);
    WorkerEvent inv;
    inv.kind = WorkerEvent::Kind::InventoryLoaded;
    inv.ok = true;
    auto app = make_item("NotesApp", "2.0", "v2.0", UpdateStatus::UpToDate);
    app.release->body = "Catalog release notes body";
    inv.apps = {app};
    worker.queued.push_back(inv);
    bool exit_req = false;
    ctrl.step({}, exit_req);
    assert(ctrl.view().rows.front().release_notes.empty());
    ctrl.step({.a_held = true}, exit_req);
    assert(ctrl.view().modal == ModalKind::ReleaseNotes);
    assert(ctrl.view().modal_body == "Catalog release notes body");
    assert(worker.notes_requests.empty());
}

void test_inventory_changed_focus_restores_all_filter() {
    using namespace kaiupdater;
    MockWorker worker;
    UpdaterController ctrl(worker);
    WorkerEvent inv;
    inv.kind = WorkerEvent::Kind::InventoryLoaded;
    inv.ok = true;
    inv.apps = {
        make_item("Alpha", "1.0", "v1.0", UpdateStatus::UpToDate),
        make_item("Beta", "1.0", "v2.0", UpdateStatus::UpdateAvailable),
        make_item("Gamma", "2.0", "v1.0", UpdateStatus::LocalNewer),
    };
    worker.queued.push_back(inv);
    bool exit_req = false;
    ctrl.step({}, exit_req);
    ctrl.step({.r_held = true}, exit_req);
    ctrl.step({}, exit_req);
    assert(ctrl.view().active_filter == InventoryFilter::Updates);
    assert(ctrl.view().rows.size() == 1);

    WorkerEvent changed;
    changed.kind = WorkerEvent::Kind::InventoryChanged;
    changed.ok = true;
    changed.apps = inv.apps;
    changed.focus_index = 2;
    worker.queued.push_back(changed);
    ctrl.step({}, exit_req);
    assert(ctrl.view().active_filter == InventoryFilter::All);
    assert(ctrl.view().rows.size() == 3);
    assert(ctrl.view().selected == 2);
    assert(ctrl.view().modal == ModalKind::ConfirmAction);
}

void test_inplace_row_update_equivalence() {
    using namespace kaiupdater;
    const auto build_inventory = [] {
        std::vector<ManagedAppStatus> apps = {
            make_item("Alpha", "1.0", "v1.0", UpdateStatus::UpToDate),
            make_item("Beta", "1.0", "v2.0", UpdateStatus::UpdateAvailable),
            make_item("Gamma", "1.0", "", UpdateStatus::NotChecked),
        };
        for (auto& app : apps) app.binding.emplace().confirmed = true;
        return apps;
    };
    for (int filter_i = 0; filter_i < static_cast<int>(InventoryFilter::Count); ++filter_i) {
        const auto filter = static_cast<InventoryFilter>(filter_i);
        MockWorker worker;
        UpdaterController ctrl(worker);
        MockWorker ref_worker;
        UpdaterController ref(ref_worker);
        for (auto* w : {&worker, &ref_worker}) {
            WorkerEvent inv;
            inv.kind = WorkerEvent::Kind::InventoryLoaded;
            inv.ok = true;
            inv.apps = build_inventory();
            w->queued.push_back(inv);
        }
        bool exit_req = false;
        ctrl.step({}, exit_req);
        ref.step({}, exit_req);
        for (int i = 0; i < filter_i; ++i) {
            ctrl.step({.r_held = true}, exit_req);
            ctrl.step({}, exit_req);
            ref.step({.r_held = true}, exit_req);
            ref.step({}, exit_req);
        }
        assert(ctrl.view().active_filter == filter);
        assert(ref.view().active_filter == filter);

        auto final_apps = build_inventory();
        final_apps[0].status = UpdateStatus::UpdateAvailable;
        final_apps[0].status_detail = "Update available";
        final_apps[1].status = UpdateStatus::UpToDate;
        final_apps[2].status = UpdateStatus::UpToDate;
        for (std::size_t i = 0; i < final_apps.size(); ++i) {
            WorkerEvent ev;
            ev.kind = WorkerEvent::Kind::CheckProgress;
            ev.index = i;
            ev.total_count = final_apps.size();
            ev.ok = true;
            ev.single_app = final_apps[i];
            worker.queued.push_back(ev);
            ctrl.step({}, exit_req);
        }
        WorkerEvent fin;
        fin.kind = WorkerEvent::Kind::CheckFinished;
        fin.ok = true;
        fin.apps = final_apps;
        ref_worker.queued.push_back(fin);
        ref.step({}, exit_req);

        assert(ctrl.view().rows.size() == ref.view().rows.size());
        assert(ctrl.view().update_count == ref.view().update_count);
        assert(ctrl.view().total_count == ref.view().total_count);
        for (std::size_t i = 0; i < ref.view().rows.size(); ++i) {
            const auto& a = ctrl.view().rows[i];
            const auto& b = ref.view().rows[i];
            assert(a.id == b.id);
            assert(a.name == b.name);
            assert(a.status == b.status);
            assert(a.local_version == b.local_version);
            assert(a.show_target_in_list == b.show_target_in_list);
        }
    }

    {
        MockWorker worker;
        UpdaterController ctrl(worker);
        WorkerEvent inv;
        inv.kind = WorkerEvent::Kind::InventoryLoaded;
        inv.ok = true;
        inv.apps = build_inventory();
        worker.queued.push_back(inv);
        bool exit_req = false;
        ctrl.step({}, exit_req);
        ctrl.step({}, exit_req);
        const auto rows_before = ctrl.view().rows.size();

        WorkerEvent ev;
        ev.kind = WorkerEvent::Kind::CheckProgress;
        ev.index = 0;
        ev.total_count = 3;
        ev.ok = true;
        ev.single_app = inv.apps[0];
        ev.single_app.status_detail = "Re-checked, still current";
        worker.queued.push_back(ev);
        ctrl.step({}, exit_req);
        assert(ctrl.view().rows.size() == rows_before);
        assert(ctrl.view().rows[0].name == "Alpha");
        assert(ctrl.view().rows[0].status == UpdateStatus::UpToDate);
        assert(ctrl.view().rows[0].status_detail == "Re-checked, still current");
        assert(ctrl.view().update_count == 1);
    }
}

} // namespace

int main() {
    test_input_tracker_edges_and_suppression();
    test_input_tracker_nav_repeater();
    test_input_tracker_touch_gestures();
    test_menu_action_dispatch();
    test_release_notes_read_inventory_body_without_row_copy();
    test_inventory_changed_focus_restores_all_filter();
    test_inplace_row_update_equivalence();
    test_controller_flow();
    test_recovery_block_and_unverified_disclosure();
    test_async_worker_end_to_end();
    test_unidentified_copies_in_inventory();
    test_ui_layout_geometry();
    test_release_notes_touch_close();
    test_release_notes_loading_and_failure();
    test_filters_fork_confirmation_and_reinstall();
    return 0;
}

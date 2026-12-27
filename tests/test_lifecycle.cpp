#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "kaiupdater/async_worker.hpp"
#include "kaiupdater/updater_shell.hpp"

namespace {

class LifecycleHttpClient final : public kaiupdater::HttpClient {
public:
    std::atomic<bool> network_exited{false};
    std::atomic<bool> active_request{false};
    std::atomic<int> reset_calls{0};
    std::atomic<bool> raced_teardown{false};

    kaiupdater::HttpResponse get(const kaiupdater::HttpRequest&,
                                 const std::atomic<bool>* cancel_flag) override {
        active_request.store(true, std::memory_order_seq_cst);
        for (int i = 0; i < 40; ++i) {
            if (network_exited.load(std::memory_order_seq_cst)) {
                raced_teardown.store(true, std::memory_order_seq_cst);
            }
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
                active_request.store(false, std::memory_order_seq_cst);
                kaiupdater::HttpResponse r;
                r.cancelled = true;
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        active_request.store(false, std::memory_order_seq_cst);
        kaiupdater::HttpResponse r;
        r.status_code = 200;
        r.body = R"({"id":1,"tag_name":"v1.0.0","assets":[]})";
        return r;
    }

    bool download_to_file(const kaiupdater::HttpRequest&,
                          const std::filesystem::path&,
                          kaiupdater::DownloadProgressFn,
                          const std::atomic<bool>*,
                          kaiupdater::HttpResponse& out_response) override {
        out_response.status_code = 500;
        return false;
    }

    void reset_network_state() override {
        assert(!network_exited.load(std::memory_order_seq_cst));
        reset_calls.fetch_add(1, std::memory_order_seq_cst);
    }
};

class LifecyclePlatform final : public kaiupdater::PlatformServices {
public:
    enum class Scenario { UserPlus, AppletExit, InitDisplayFails };

    explicit LifecyclePlatform(Scenario sc, LifecycleHttpClient& http)
        : scenario_(sc), http_(http) {}

    kaiupdater::ServiceResult init_exit_lock() override { return kaiupdater::ServiceResult::success(); }
    void exit_exit_lock() override {}
    kaiupdater::ServiceResult init_display() override {
        return scenario_ == Scenario::InitDisplayFails
            ? kaiupdater::ServiceResult::failure(0xDEAD)
            : kaiupdater::ServiceResult::success();
    }
    kaiupdater::ServiceResult resize_display() override { return kaiupdater::ServiceResult::success(); }
    void exit_display() override {}
    kaiupdater::ServiceResult init_input() override { return kaiupdater::ServiceResult::success(); }
    void exit_input() override {}
    kaiupdater::ServiceResult init_network() override { return kaiupdater::ServiceResult::success(); }
    void reset_network() override {}
    void exit_network() override {
        // Must NEVER run while AsyncWorker still has an active request!
        assert(!http_.active_request.load(std::memory_order_seq_cst));
        http_.network_exited.store(true, std::memory_order_seq_cst);
    }
    kaiupdater::ServiceResult init_shared_font() override { return kaiupdater::ServiceResult::success(); }
    void exit_shared_font() override {}
    bool read_dark_theme() override { return true; }
    bool is_network_connected() override { return true; }
    std::uint32_t viewport_width() const override { return 1280; }
    std::uint32_t viewport_height() const override { return 720; }

    kaiupdater::InputSnapshot poll_frame() override {
        ++frame_;
        kaiupdater::InputSnapshot s;
        if (frame_ == 2) {
            s.x_held = true; // Trigger CheckAll active request
        } else if (frame_ == 3) {
            s.network_resumed = true; // Trigger safe worker network reset
        } else if (frame_ == 5) {
            if (scenario_ == Scenario::UserPlus) {
                s.plus_held = true;
            } else if (scenario_ == Scenario::AppletExit) {
                s.applet_running = false;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return s;
    }

    void render(const kaiupdater::UpdaterView&) override {}

private:
    Scenario scenario_;
    LifecycleHttpClient& http_;
    int frame_ = 0;
};

void run_shell_scenario(LifecyclePlatform::Scenario sc) {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_lifecycle";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    std::filesystem::create_directories(sdmc / "config/kaiupdater");
    {
        std::ofstream ofs(sdmc / "config/kaiupdater/repos.json");
        ofs << R"({"apps":[{"name":"A","repo":"o/a","asset":"A.nro","target":"sdmc:/switch/A/A.nro"},{"name":"B","repo":"o/b","asset":"B.nro","target":"sdmc:/switch/B/B.nro"}]})";
    }

    LifecycleHttpClient http;
    LifecyclePlatform platform(sc, http);
    kaiupdater::AsyncWorker worker(http, sdmc);
    kaiupdater::AppShell shell(platform, worker);

    const auto outcome = shell.run();
    if (sc == LifecyclePlatform::Scenario::UserPlus) {
        assert(outcome.reason == kaiupdater::ShellExitReason::UserPlus);
    } else if (sc == LifecyclePlatform::Scenario::AppletExit) {
        assert(outcome.reason == kaiupdater::ShellExitReason::AppletExit);
    } else {
        assert(outcome.reason == kaiupdater::ShellExitReason::InitFailed);
    }
    assert(!http.raced_teardown.load(std::memory_order_seq_cst));
    assert(!http.active_request.load(std::memory_order_seq_cst));

    std::filesystem::remove_all(tmp);
}

void test_poll_events_appends_and_drains() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_poll_events";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    std::filesystem::create_directories(sdmc / "config/kaiupdater");

    LifecycleHttpClient http;
    kaiupdater::AsyncWorker worker(http, sdmc);
    worker.start_load_inventory();
    kaiupdater::WorkerEvent sentinel;
    sentinel.kind = kaiupdater::WorkerEvent::Kind::BatchFinished;
    sentinel.text = "sentinel";
    std::vector<kaiupdater::WorkerEvent> events{sentinel};
    bool loaded = false;
    for (int i = 0; i < 1000 && !loaded; ++i) {
        worker.poll_events(events);
        for (const auto& event : events) {
            if (event.kind == kaiupdater::WorkerEvent::Kind::InventoryLoaded) {
                loaded = true;
                break;
            }
        }
        if (!loaded) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto completed_count = events.size();
    for (int i = 0; i < 3; ++i) {
        worker.poll_events(events);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    worker.shutdown();
    assert(loaded);
    assert(events.front().text == "sentinel");
    assert(completed_count > 1);
    assert(events.size() == completed_count);
    std::filesystem::remove_all(tmp);
}

void test_concurrent_worker_stress() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_tsan";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    std::filesystem::create_directories(sdmc / "config/kaiupdater");
    {
        std::ofstream ofs(sdmc / "config/kaiupdater/repos.json");
        ofs << R"({"apps":[{"name":"A","repo":"o/a","asset":"A.nro","target":"sdmc:/switch/A/A.nro"}]})";
    }

    LifecycleHttpClient http;
    kaiupdater::AsyncWorker worker(http, sdmc);
    worker.start_load_inventory();
    worker.start_check_all(true);
    worker.request_network_reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    worker.request_cancel();
    worker.shutdown();
    worker.shutdown(); // Idempotent shutdown
    assert(!http.active_request.load(std::memory_order_seq_cst));

    std::filesystem::remove_all(tmp);
}

} // namespace

int main() {
    run_shell_scenario(LifecyclePlatform::Scenario::UserPlus);
    run_shell_scenario(LifecyclePlatform::Scenario::AppletExit);
    run_shell_scenario(LifecyclePlatform::Scenario::InitDisplayFails);
    test_poll_events_appends_and_drains();
    test_concurrent_worker_stress();
    return 0;
}

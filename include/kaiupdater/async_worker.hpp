#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "kaiupdater/http_client.hpp"
#include "kaiupdater/platform_services.hpp"

namespace kaiupdater {

class SourceInventoryService;

/// Background worker thread shell: queueing, cancellation and event fan-out for SourceInventoryService.
class AsyncWorker final : public WorkerBackend {
public:
    AsyncWorker(HttpClient& http,
                std::filesystem::path sdmc_root,
                IconDecoderFn icon_decoder = nullptr,
                std::string self_nro_rel_path = "switch/kaiupdater/kaiupdater.nro",
                std::function<std::uint64_t()> clock_fn = nullptr);
    ~AsyncWorker() override;

    void start_load_inventory() override;
    void start_check_all(bool force_refresh) override;
    void start_install_indices(std::vector<std::size_t> indices) override;
    void start_batch_install(std::vector<std::size_t> indices) override;
    void start_confirm_source(std::size_t index, std::string package_id) override;
    void start_bind_source(std::size_t index, std::string input) override;
    void start_restore_upstream(std::size_t index) override;
    void start_add_app(std::string input) override;
    void start_toggle_custom_channel(std::size_t index) override;
    void start_unbind_source(std::size_t index) override;
    void start_toggle_manual_update(std::size_t index) override;
    void start_select_asset(std::size_t index, std::string name) override;
    void start_release_notes(std::size_t index) override;
    void start_kaihen_diagnostics() override;
    void request_network_reset() override;
    void request_cancel() override;
    void shutdown() override;
    void poll_events(std::vector<WorkerEvent>& out_events) override;

private:
    struct Task {
        enum class Kind { LoadInventory, CheckAll, InstallIndices, BatchInstall, ResetNetwork,
                          ConfirmSource, BindSource, RestoreUpstream, ToggleChannel, UnbindSource, ToggleManualUpdate, SelectAsset, AddApp, ReleaseNotes, InspectKaihen };
        Kind kind = Kind::LoadInventory;
        bool force_refresh = false;
        std::vector<std::size_t> indices{};
        std::size_t index = 0;
        std::string text{};
    };

    void enqueue(Task task);
    void thread_loop();
    void push_event(WorkerEvent ev);

    HttpClient& http_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<Task> tasks_;
    std::vector<WorkerEvent> events_;
    bool stop_ = false;
    bool shutdown_called_ = false;
    std::atomic<bool> cancel_requested_{false};
    std::unique_ptr<SourceInventoryService> service_;
    std::thread thread_;
};

} // namespace kaiupdater

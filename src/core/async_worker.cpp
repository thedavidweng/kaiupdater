#include "kaiupdater/async_worker.hpp"

#include <utility>

#include "kaiupdater/source_inventory_service.hpp"

namespace kaiupdater {

AsyncWorker::AsyncWorker(HttpClient& http, std::filesystem::path sdmc_root,
                         IconDecoderFn icon_decoder, std::string self_nro_rel_path,
                         std::function<std::uint64_t()> clock_fn)
    : http_(http),
      service_(std::make_unique<SourceInventoryService>(http, std::move(sdmc_root), std::move(icon_decoder),
                                                        std::move(self_nro_rel_path), std::move(clock_fn),
                                                        &cancel_requested_,
                                                        [this](WorkerEvent ev) { push_event(std::move(ev)); })),
      thread_(&AsyncWorker::thread_loop, this) {}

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
    if (out_events.empty()) {
        out_events.swap(events_);
        return;
    }
    out_events.insert(out_events.end(), std::make_move_iterator(events_.begin()), std::make_move_iterator(events_.end()));
    events_.clear();
}

void AsyncWorker::push_event(WorkerEvent ev) {
    std::lock_guard lock(mutex_);
    events_.push_back(std::move(ev));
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
        case Task::Kind::LoadInventory: service_->handle_load_inventory(); break;
        case Task::Kind::CheckAll: service_->handle_check_all(task.force_refresh); break;
        case Task::Kind::InstallIndices: service_->handle_install_indices(task.indices, false); break;
        case Task::Kind::BatchInstall: service_->handle_install_indices(task.indices, true); break;
        case Task::Kind::ConfirmSource:
            service_->handle_source_change(SourceAction::Confirm, task.index, task.text);
            break;
        case Task::Kind::BindSource:
            service_->handle_source_change(SourceAction::Bind, task.index, task.text);
            break;
        case Task::Kind::RestoreUpstream:
            service_->handle_source_change(SourceAction::Restore, task.index, task.text);
            break;
        case Task::Kind::ToggleChannel:
            service_->handle_edit_source(SourceAction::ToggleChannel, task.index, task.text);
            break;
        case Task::Kind::UnbindSource:
            service_->handle_edit_source(SourceAction::Unbind, task.index, task.text);
            break;
        case Task::Kind::ToggleManualUpdate:
            service_->handle_edit_source(SourceAction::ToggleManual, task.index, task.text);
            break;
        case Task::Kind::SelectAsset:
            service_->handle_edit_source(SourceAction::SelectAsset, task.index, task.text);
            break;
        case Task::Kind::AddApp: service_->handle_add_app(task.text); break;
        case Task::Kind::ReleaseNotes: service_->handle_release_notes(task.index); break;
        case Task::Kind::InspectKaihen: service_->handle_kaihen_diagnostics(); break;
        case Task::Kind::ResetNetwork: {
            http_.reset_network_state();
            WorkerEvent event;
            event.kind = WorkerEvent::Kind::NetworkResetDone;
            event.ok = true;
            event.recovery_required = service_->recovery_required();
            push_event(std::move(event));
            break;
        }
        }
    }
}

} // namespace kaiupdater

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include <zlib.h>

#include "kaiupdater/async_worker.hpp"
#include "kaiupdater/installer.hpp"
#include "kaiupdater/sha256.hpp"
#include "kaiupdater/transaction_journal.hpp"
#include "kaiupdater/zip_nro_extractor.hpp"

namespace {

void write_le32(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

void write_le64(std::vector<std::uint8_t>& buf, std::size_t off, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

std::vector<std::uint8_t> make_nro_bytes(const char* version, bool switch2 = true) {
    constexpr std::uint32_t kNroSize = 0x200;
    constexpr std::uint32_t kAsetHdr = 0x38;
    constexpr std::uint32_t kNacpSize = 0x4000;
    std::vector<std::uint8_t> buf(kNroSize + kAsetHdr + kNacpSize, 0);
    write_le32(buf, 4, 0x80);
    write_le32(buf, 0x10, 0x304F524Eu);
    write_le32(buf, 0x18, kNroSize);
    write_le32(buf, 0x80, 0x30444F4Du);
    if (switch2) {
        write_le32(buf, 0x80 + 0x1C, 0x304E554Fu);
        write_le32(buf, 0x80 + 0x20, 2);
        write_le32(buf, 0x80 + 0x24, 1);
    }
    write_le32(buf, kNroSize, 0x54455341u);
    write_le64(buf, kNroSize + 24, kAsetHdr);
    write_le64(buf, kNroSize + 32, kNacpSize);
    const std::size_t nacp = kNroSize + kAsetHdr;
    std::memcpy(buf.data() + nacp, "DemoApp", 7);
    std::memcpy(buf.data() + nacp + 0x3060, version, std::strlen(version));
    return buf;
}

void write_bytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

void write_text(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string disk_hash(const std::filesystem::path& p) {
    std::string h, err;
    assert(kaiupdater::sha256_file(p, h, err));
    return h;
}

class FakeHttpClient final : public kaiupdater::HttpClient {
public:
    std::string sums_body;
    std::vector<std::uint8_t> nro_payload;
    bool cancel_during_progress = false;
    std::atomic<bool>* flag_to_flip = nullptr;

    kaiupdater::HttpResponse get(const kaiupdater::HttpRequest&, const std::atomic<bool>* cancel) override {
        kaiupdater::HttpResponse r;
        if (cancel && cancel->load()) {
            r.cancelled = true;
            return r;
        }
        r.status_code = 200;
        r.body = sums_body;
        return r;
    }

    bool download_to_file(const kaiupdater::HttpRequest&,
                          const std::filesystem::path& dest_part_path,
                          kaiupdater::DownloadProgressFn progress_cb,
                          const std::atomic<bool>* cancel_flag,
                          kaiupdater::HttpResponse& out_response) override {
        if (cancel_flag && cancel_flag->load()) {
            out_response.cancelled = true;
            return false;
        }
        if (cancel_during_progress && flag_to_flip) {
            flag_to_flip->store(true);
        }
        if (progress_cb && !progress_cb(nro_payload.size() / 2, nro_payload.size())) {
            out_response.cancelled = true;
            return false;
        }
        std::filesystem::create_directories(dest_part_path.parent_path());
        std::ofstream ofs(dest_part_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(nro_payload.data()),
                  static_cast<std::streamsize>(nro_payload.size()));
        out_response.status_code = 200;
        return true;
    }
};

kaiupdater::RepositoryEntry make_demo_entry() {
    kaiupdater::RepositoryEntry entry;
    entry.name = "Demo";
    entry.repo = "owner/demo";
    entry.asset = "Demo.nro";
    entry.target = "sdmc:/switch/Demo/Demo.nro";
    entry.canonical_target_rel = "switch/Demo/Demo.nro";
    entry.sha256_asset = "SHA256SUMS";
    entry.id = entry.repo + "|" + entry.canonical_target_rel;
    return entry;
}

kaiupdater::ManagedAppStatus make_app_status(const kaiupdater::RepositoryEntry& entry,
                                             const std::string& local_ver,
                                             const std::string& local_hash,
                                             const std::string& remote_tag,
                                             const std::vector<std::uint8_t>& remote_bytes,
                                             bool installed) {
    kaiupdater::LocalInventoryItem local;
    local.entry = entry;
    local.installed = installed;
    local.disk_sha256 = local_hash;
    local.effective_local_version = local_ver;

    kaiupdater::ReleaseFetchResult fetch;
    fetch.status = kaiupdater::ReleaseFetchStatus::Ok;
    kaiupdater::ReleaseMetadata rel;
    rel.id = 99;
    rel.tag_name = remote_tag;
    kaiupdater::ReleaseAsset asset;
    asset.id = 5;
    asset.name = "Demo.nro";
    asset.download_url = "https://objects.githubusercontent.com/Demo.nro";
    asset.size = remote_bytes.size();
    asset.sha256_digest = kaiupdater::sha256_hex(remote_bytes);
    rel.assets.push_back(asset);
    if (!entry.sha256_asset.empty()) {
        rel.assets.push_back({6, entry.sha256_asset,
                              "https://objects.githubusercontent.com/SHA256SUMS", 128, "", ""});
    }
    fetch.release = rel;
    return kaiupdater::resolve_app_status(local, fetch);
}

void test_write_ahead_fault_boundaries_and_idempotent_recovery() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_wal";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
    const std::filesystem::path target_abs = sdmc / "switch/Demo/Demo.nro";

    const auto entry = make_demo_entry();
    const auto old_bytes = make_nro_bytes("0.1.0");
    const auto new_bytes = make_nro_bytes("0.2.0");
    const std::string old_hash = kaiupdater::sha256_hex(old_bytes);
    const std::string new_hash = kaiupdater::sha256_hex(new_bytes);

    FakeHttpClient http;
    http.nro_payload = new_bytes;
    http.sums_body = new_hash + "  Demo.nro\n";
    kaiupdater::GitHubClient gh(http);

    struct FaultCase {
        kaiupdater::InstallFaultPoint fault;
        bool expect_new_after_recovery;
        bool expect_recovery_needed;
    };
    const FaultCase cases[] = {
        {kaiupdater::InstallFaultPoint::None, true, false},
        {kaiupdater::InstallFaultPoint::BeforePreparedJournal, false, false},
        {kaiupdater::InstallFaultPoint::AfterPreparedBeforeBackup, false, true},
        {kaiupdater::InstallFaultPoint::AfterBackupBeforePromotingJournal, false, true},
        {kaiupdater::InstallFaultPoint::AfterPromotingJournalBeforeMove, false, true},
        {kaiupdater::InstallFaultPoint::PromoteMoveFails, false, false},
        {kaiupdater::InstallFaultPoint::AfterPromoteBeforePromotedJournal, true, true},
        {kaiupdater::InstallFaultPoint::AfterPromotedBeforeStateSave, true, true},
        {kaiupdater::InstallFaultPoint::AfterStateSaveBeforeCommittedJournal, true, true},
        {kaiupdater::InstallFaultPoint::AfterCommittedBeforeCleanup, true, true},
    };

    for (const auto& tc : cases) {
        std::filesystem::remove_all(sdmc);
        write_bytes(target_abs, old_bytes);
        kaiupdater::InstallStateStore state;
        kaiupdater::TransactionInstaller installer(sdmc);
        const auto status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", new_bytes, true);

        const auto fres = installer.install_nro(
            status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000, tc.fault);
        if (tc.fault == kaiupdater::InstallFaultPoint::None) {
            assert(fres.ok);
        } else {
            assert(!fres.ok);
        }
        if (tc.expect_recovery_needed) {
            assert(fres.recovery_required);
            assert(installer.has_unresolved_journal());
            // New installs MUST be refused while unresolved journal exists!
            const auto blocked = installer.install_nro(
                status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1001);
            assert(!blocked.ok && blocked.recovery_required);
        }

        // First recovery pass
        const auto r1 = installer.recover_pending_transactions(&state, &state_path);
        assert(!r1.recovery_required);
        assert(!installer.has_unresolved_journal());
        // Second recovery pass (idempotent!)
        const auto r2 = installer.recover_pending_transactions(&state, &state_path);
        assert(r2.status == kaiupdater::RecoveryStatus::Clean);
        assert(std::filesystem::exists(target_abs));

        const std::string expected_final = tc.expect_new_after_recovery ? new_hash : old_hash;
        assert(disk_hash(target_abs) == expected_final);
        if (tc.expect_new_after_recovery) {
            kaiupdater::InstallStateStore reloaded;
            std::string err;
            assert(reloaded.load(state_path, err));
            const auto rec = reloaded.find(entry.id);
            assert(rec.has_value() && rec->installed_sha256 == new_hash && rec->release_tag == "v0.2.0");
        }
    }

    std::filesystem::remove_all(tmp);
}

void test_fs_fault_hooks_and_corrupt_journal() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_fsfault";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
    const std::filesystem::path target_abs = sdmc / "switch/Demo/Demo.nro";

    const auto entry = make_demo_entry();
    const auto old_bytes = make_nro_bytes("0.1.0");
    const auto new_bytes = make_nro_bytes("0.2.0");
    const std::string old_hash = kaiupdater::sha256_hex(old_bytes);
    const std::string new_hash = kaiupdater::sha256_hex(new_bytes);

    FakeHttpClient http;
    http.nro_payload = new_bytes;
    http.sums_body = new_hash + "  Demo.nro\n";
    kaiupdater::GitHubClient gh(http);

    // 1. write_file_atomic fault preserves existing target file on disk
    const std::filesystem::path sample = tmp / "atomic.txt";
    std::string err;
    assert(kaiupdater::write_file_atomic(sample, "ORIGINAL", err));
    const kaiupdater::FsFaultHook fail_after_prev = [](std::string_view stage) {
        return stage != "write_after_prev_backup";
    };
    assert(!kaiupdater::write_file_atomic(sample, "CORRUPT", err, fail_after_prev));
    std::string contents;
    assert(kaiupdater::read_file_bounded(sample, 1024, contents, err) && contents == "ORIGINAL");

    // 2. Journal write fault on Promoting restores backup safely without data loss
    write_bytes(target_abs, old_bytes);
    kaiupdater::InstallStateStore state;
    kaiupdater::TransactionInstaller installer(sdmc);
    const auto status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", new_bytes, true);
    int write_calls = 0;
    const kaiupdater::FsFaultHook fail_second_journal = [&](std::string_view stage) {
        if (stage == "write_before_swap") {
            ++write_calls;
            return write_calls != 2;
        }
        return true;
    };
    const auto jfail = installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000,
        kaiupdater::InstallFaultPoint::None, fail_second_journal);
    assert(!jfail.ok);
    assert(disk_hash(target_abs) == old_hash);

    // 3. Corrupt / traversal journal is preserved on disk and blocks new installs
    write_text(installer.journal_path(),
               R"({"schema_version":2,"tx_id":"0123456789abcdef","phase":"Promoting","target_rel":"../kaihen/bad.nro","staged_rel":"../evil","backup_rel":"","original_existed":false,"staged_sha256":")" + new_hash + R"("})");
    const auto corrupt_rec = installer.recover_pending_transactions(&state, &state_path);
    assert(corrupt_rec.status == kaiupdater::RecoveryStatus::CorruptJournalPreserved);
    assert(corrupt_rec.recovery_required);
    assert(std::filesystem::exists(installer.journal_path()));
    const auto blocked = installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 2000);
    assert(!blocked.ok && blocked.recovery_required);

    // 4. Rollback failure never reports rollback success: missing target AND missing backup during Promoting
    std::filesystem::remove(installer.journal_path());
    std::filesystem::remove(target_abs);
    const std::filesystem::path fake_backup = sdmc / "config/kaiupdater/tmp/tx_0123456789abcdef_backup.bak";
    const std::filesystem::path fake_stage = sdmc / "config/kaiupdater/tmp/tx_0123456789abcdef_stage.part";
    write_bytes(fake_stage, new_bytes);
    // Point backup_rel at a missing backup while original_existed == true and target is gone
    write_text(installer.journal_path(),
               R"({"schema_version":2,"tx_id":"0123456789abcdef","phase":"promoting","repo_id":"owner/demo|switch/Demo/Demo.nro","repo":"owner/demo","target_rel":"switch/Demo/Demo.nro","staged_rel":"config/kaiupdater/tmp/tx_0123456789abcdef_stage.part","backup_rel":"config/kaiupdater/tmp/tx_0123456789abcdef_backup.bak","original_existed":true,"original_sha256":")" + old_hash + R"(","staged_sha256":")" + new_hash + R"(","staged_size":16952,"release_id":99,"release_tag":"v0.2.0","asset_id":5,"asset_name":"Demo.nro","installed_at":100})");
    std::filesystem::remove(fake_backup);
    const auto missing_bk_rec = installer.recover_pending_transactions(&state, &state_path);
    assert(missing_bk_rec.status == kaiupdater::RecoveryStatus::Failed);
    assert(missing_bk_rec.recovery_required);

    std::filesystem::remove_all(tmp);
}

void test_safety_rejections_and_cancellation() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_safety";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
    const std::filesystem::path target_abs = sdmc / "switch/Demo/Demo.nro";

    const auto entry = make_demo_entry();
    const auto old_bytes = make_nro_bytes("0.1.0");
    const auto new_bytes = make_nro_bytes("0.2.0");
    const std::string old_hash = kaiupdater::sha256_hex(old_bytes);
    const std::string new_hash = kaiupdater::sha256_hex(new_bytes);
    write_bytes(target_abs, old_bytes);

    FakeHttpClient http;
    http.nro_payload = new_bytes;
    http.sums_body = new_hash + "  Demo.nro\n";
    kaiupdater::GitHubClient gh(http);
    kaiupdater::InstallStateStore state;

    const auto status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", new_bytes, true);

    // 1. Insufficient SD storage rejects before download
    kaiupdater::TransactionInstaller low_space_installer(
        sdmc, "switch/KaiUpdater/KaiUpdater.nro",
        [](const std::filesystem::path&, std::uint64_t& out_bytes, std::string&) {
            out_bytes = 1024;
            return true;
        });
    const auto low_res = low_space_installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000);
    assert(!low_res.ok && low_res.error.find("Insufficient") != std::string::npos);
    assert(disk_hash(target_abs) == old_hash);

    // 2. External modification between check and commit aborts overwrite
    kaiupdater::TransactionInstaller installer(sdmc);
    const auto stale_hash_status = make_app_status(
        entry, "0.1.0", std::string(64, 'e'), "v0.2.0", new_bytes, true);
    const auto ext_res = installer.install_nro(
        stale_hash_status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000);
    assert(!ext_res.ok && ext_res.error.find("modified externally") != std::string::npos);
    assert(disk_hash(target_abs) == old_hash);

    // 3. Switch 1 / Non-Switch2 OUN0 NRO rejected
    const auto sw1_bytes = make_nro_bytes("0.2.0", false);
    http.nro_payload = sw1_bytes;
    http.sums_body = kaiupdater::sha256_hex(sw1_bytes) + "  Demo.nro\n";
    const auto sw1_status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", sw1_bytes, true);
    const auto sw1_res = installer.install_nro(
        sw1_status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000);
    assert(!sw1_res.ok && sw1_res.error.find("Switch 2") != std::string::npos);
    assert(disk_hash(target_abs) == old_hash);

    // 4. Unauthorized & Protected destinations (including legacy and lowercase KaiUpdater case variants) refused
    for (const char* blocked : {"Demo.nro", "switch/KaiUpdater/KaiUpdater.nro", "switch/kaiupdater/kaiupdater.nro"}) {
        auto unauth_entry = entry;
        unauth_entry.target = std::string("sdmc:/") + blocked;
        unauth_entry.canonical_target_rel = blocked;
        auto unauth_status = make_app_status(unauth_entry, "", "", "v0.2.0", new_bytes, false);
        const auto unauth_res = installer.install_nro(
            unauth_status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000);
        assert(!unauth_res.ok);
    }

    // 4b. Interrupted Promoted journal with new-case target cleanly replaces old-case state record with no journal loss
    {
        const auto jtmp = std::filesystem::temp_directory_path() / "kaiupdater_test_case_journal";
        std::filesystem::remove_all(jtmp);
        const auto jsdmc = jtmp / "sdmc";
        const auto jstate_path = jsdmc / "config/kaiupdater/state.json";
        const auto k_old = make_nro_bytes("0.1.0");
        const auto k_new = make_nro_bytes("0.2.0");
        const auto k_old_hash = kaiupdater::sha256_hex(k_old);
        const auto k_new_hash = kaiupdater::sha256_hex(k_new);
        write_bytes(jsdmc / "switch/kailocale/kailocale.nro", k_old);

        kaiupdater::InstallStateStore jstate;
        kaiupdater::InstallationRecord old_rec;
        old_rec.repo = "thedavidweng/kailocale";
        old_rec.canonical_target_rel = "switch/KaiLocale/KaiLocale.nro";
        old_rec.target_path = old_rec.canonical_target_rel;
        old_rec.installed_sha256 = k_old_hash;
        old_rec.installed_paths = {old_rec.canonical_target_rel};
        jstate.upsert(old_rec);
        std::string jerr;
        assert(jstate.save(jstate_path, jerr));

        kaiupdater::RepositoryEntry kentry;
        kentry.id = "switch/kailocale/kailocale.nro";
        kentry.name = "KaiLocale";
        kentry.repo = "thedavidweng/KaiLocale";
        kentry.asset = "Demo.nro";
        kentry.target = "sdmc:/switch/kailocale/kailocale.nro";
        kentry.canonical_target_rel = "switch/kailocale/kailocale.nro";
        kentry.sha256_asset = "SHA256SUMS";

        FakeHttpClient khttp;
        khttp.nro_payload = k_new;
        khttp.sums_body = k_new_hash + "  Demo.nro\n";
        kaiupdater::GitHubClient kgh(khttp);
        kaiupdater::TransactionInstaller kinst(jsdmc);
        const auto kstatus = make_app_status(kentry, "0.1.0", k_old_hash, "v0.2.0", k_new, true);
        const auto interrupted = kinst.install_nro(
            kstatus, kgh, kaiupdater::AppConfig{}, jstate, jstate_path, nullptr, nullptr, 1500,
            kaiupdater::InstallFaultPoint::AfterPromotedBeforeStateSave);
        assert(!interrupted.ok && interrupted.recovery_required);
        assert(kinst.has_unresolved_journal());

        kaiupdater::InstallStateStore recovered_state;
        assert(recovered_state.load(jstate_path, jerr));
        const auto rec_out = kinst.recover_pending_transactions(&recovered_state, &jstate_path);
        assert(rec_out.status == kaiupdater::RecoveryStatus::Recovered && !rec_out.recovery_required);
        assert(!kinst.has_unresolved_journal());
        assert(recovered_state.size() == 1);
        const auto found = recovered_state.find("switch/kailocale/kailocale.nro");
        assert(found.has_value() && found->installed_sha256 == k_new_hash);
        std::filesystem::remove_all(jtmp);
    }

    // 5. Cancellation during download cleanly leaves target untouched and no journal behind
    http.nro_payload = new_bytes;
    http.sums_body = new_hash + "  Demo.nro\n";
    std::atomic<bool> cancel{false};
    http.cancel_during_progress = true;
    http.flag_to_flip = &cancel;
    const auto cancel_res = installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state, state_path,
        [&](std::uint64_t, std::uint64_t) { return !cancel.load(); },
        &cancel, 1000);
    assert(!cancel_res.ok && cancel_res.cancelled);
    assert(!std::filesystem::exists(installer.journal_path()));
    assert(disk_hash(target_abs) == old_hash);

    // 6. Clean install succeeds & leaves no journal or temp artifacts
    http.cancel_during_progress = false;
    cancel.store(false);
    const auto ok_res = installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, &cancel, 2000);
    assert(ok_res.ok && ok_res.installed_sha256 == new_hash);
    assert(!std::filesystem::exists(installer.journal_path()));
    assert(disk_hash(target_abs) == new_hash);

    std::filesystem::remove_all(tmp);
}

std::string read_text(const std::filesystem::path& path) {
    std::string text;
    std::string err;
    assert(kaiupdater::read_file_bounded(path, 1024u * 1024u, text, err));
    return text;
}

void test_transaction_journal_round_trip_and_strict_rejection() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_journal_module";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path jpath = tmp / "journal.json";

    kaiupdater::TransactionJournal journal;
    journal.tx_id = "0123456789abcdef";
    journal.phase = kaiupdater::JournalPhase::Promoted;
    journal.package_id = "com.example.demo";
    journal.github_repo_id = 42;
    journal.nacp_version = "1.2.3";
    journal.repo = "owner/demo";
    journal.canonical_target_rel = "switch/Demo/Demo.nro";
    journal.staged_rel = kaiupdater::transaction_stage_rel(journal.tx_id);
    journal.backup_rel = kaiupdater::transaction_backup_rel(journal.tx_id);
    journal.original_existed = true;
    journal.original_sha256 = std::string(64, 'a');
    journal.staged_sha256 = std::string(64, 'b');
    journal.staged_size = 4096;
    journal.release_id = 7;
    journal.release_tag = "v1.2.3";
    journal.asset_id = 9;
    journal.asset_name = "Demo.nro";
    journal.installed_at = 1234567;

    std::string err;
    assert(kaiupdater::write_journal(jpath, journal, err));
    kaiupdater::TransactionJournal round_trip;
    assert(kaiupdater::read_journal_strict(jpath, "switch/kaiupdater/kaiupdater.nro", round_trip, err));
    assert(round_trip.tx_id == journal.tx_id);
    assert(round_trip.phase == journal.phase);
    assert(round_trip.canonical_target_rel == journal.canonical_target_rel);
    assert(round_trip.staged_rel == journal.staged_rel);
    assert(round_trip.backup_rel == journal.backup_rel);
    assert(round_trip.original_existed == journal.original_existed);
    assert(round_trip.original_sha256 == journal.original_sha256);
    assert(round_trip.staged_sha256 == journal.staged_sha256);
    assert(round_trip.staged_size == journal.staged_size);
    assert(round_trip.release_id == journal.release_id);
    assert(round_trip.release_tag == journal.release_tag);
    assert(round_trip.asset_id == journal.asset_id);
    assert(round_trip.asset_name == journal.asset_name);
    assert(round_trip.installed_at == journal.installed_at);
    assert(kaiupdater::journal_has_phase(jpath, "switch/kaiupdater/kaiupdater.nro", kaiupdater::JournalPhase::Promoted));
    assert(!kaiupdater::journal_has_phase(jpath, "switch/kaiupdater/kaiupdater.nro", kaiupdater::JournalPhase::Committed));

    const std::string valid_text = read_text(jpath);
    const auto expect_rejected = [&](std::string text) {
        write_text(jpath, text);
        kaiupdater::TransactionJournal rejected;
        err.clear();
        assert(!kaiupdater::read_journal_strict(jpath, "switch/kaiupdater/kaiupdater.nro", rejected, err));
        assert(!err.empty());
    };
    auto replace_once = [](std::string text, const std::string& from, const std::string& to) {
        const std::size_t pos = text.find(from);
        assert(pos != std::string::npos);
        text.replace(pos, from.size(), to);
        return text;
    };
    expect_rejected(replace_once(valid_text, "\"promoted\"", "\"laundering\""));
    expect_rejected(replace_once(valid_text, journal.tx_id, "not a valid tx"));
    expect_rejected(replace_once(valid_text, journal.staged_rel, "config/kaiupdater/tmp/other_stage.part"));
    expect_rejected(replace_once(valid_text, journal.canonical_target_rel, "switch/kaiupdater/kaiupdater.nro"));
    expect_rejected(replace_once(valid_text, journal.staged_sha256, std::string(64, 'z')));
    expect_rejected("{");

    write_text(jpath, valid_text);
    err.clear();
    assert(kaiupdater::remove_transaction_artifact(jpath, "journal.json", err));
    assert(!std::filesystem::exists(jpath));
    assert(!std::filesystem::exists(std::filesystem::path(jpath.string() + ".prev")));
    assert(!std::filesystem::exists(std::filesystem::path(jpath.string() + ".tmp")));
    std::filesystem::remove_all(tmp);
}

void test_metadata_reconcile_and_state_preservation() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_meta";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path state_path = tmp / "state.json";
    write_text(state_path, "{\"schema_version\":1,\"records\":{\"keep\":\"record-from-prev\"}}");
    write_text(std::filesystem::path(state_path.string() + ".tmp"), "SHOULD-NOT-WIN");
    std::filesystem::rename(state_path, std::filesystem::path(state_path.string() + ".prev"));

    const auto reconciled = kaiupdater::reconcile_metadata_file(state_path);
    assert(reconciled.presence == kaiupdater::MetadataPresence::Ready);
    assert(read_text(state_path).find("record-from-prev") != std::string::npos);
    assert(!std::filesystem::exists(std::filesystem::path(state_path.string() + ".prev")));
    assert(!std::filesystem::exists(std::filesystem::path(state_path.string() + ".tmp")));

    // A predecessor left beside a committed file is not deleted until the file parses.
    write_text(std::filesystem::path(state_path.string() + ".prev"), "previous-good");
    write_text(state_path, "{not-json");
    kaiupdater::InstallStateStore blocked;
    std::string err;
    assert(!blocked.load(state_path, err));
    assert(read_text(state_path) == "{not-json");
    assert(read_text(std::filesystem::path(state_path.string() + ".prev")) == "previous-good");
    kaiupdater::InstallStateStore empty;
    assert(!empty.save(state_path, err));
    assert(read_text(state_path) == "{not-json");

    // Lone uncommitted temp stays on disk and blocks a new overwrite.
    std::filesystem::remove(state_path);
    std::filesystem::remove(std::filesystem::path(state_path.string() + ".prev"));
    write_text(std::filesystem::path(state_path.string() + ".tmp"), "only-temp");
    assert(kaiupdater::reconcile_metadata_file(state_path).presence ==
           kaiupdater::MetadataPresence::Unresolved);
    assert(read_text(std::filesystem::path(state_path.string() + ".tmp")) == "only-temp");
    assert(!empty.save(state_path, err));

    const std::filesystem::path sample = tmp / "atomic.txt";
    assert(kaiupdater::write_file_atomic(sample, "ORIGINAL", err));
    write_text(std::filesystem::path(sample.string() + ".prev"), "KEEP");
    assert(!kaiupdater::write_file_atomic(sample, "CORRUPT", err));
    assert(read_text(sample) == "ORIGINAL");
    assert(read_text(std::filesystem::path(sample.string() + ".prev")) == "KEEP");

    std::filesystem::remove_all(tmp);
}

void test_recovery_conflict_path_and_cleanup() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_conflict";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
    const std::filesystem::path target_abs = sdmc / "switch/Demo/Demo.nro";
    const auto entry = make_demo_entry();
    const auto old_bytes = make_nro_bytes("0.1.0");
    const auto new_bytes = make_nro_bytes("0.2.0");
    const auto other_bytes = make_nro_bytes("9.9.9");
    const std::string old_hash = kaiupdater::sha256_hex(old_bytes);
    const std::string new_hash = kaiupdater::sha256_hex(new_bytes);
    const std::string other_hash = kaiupdater::sha256_hex(other_bytes);
    const std::string tx = "0123456789abcdef";
    const auto stage = sdmc / kaiupdater::transaction_stage_rel(tx);
    const auto backup = sdmc / kaiupdater::transaction_backup_rel(tx);

    write_bytes(target_abs, other_bytes);
    write_bytes(backup, old_bytes);
    write_bytes(stage, new_bytes);
    kaiupdater::TransactionInstaller installer(sdmc);
    write_text(installer.journal_path(),
               R"({"schema_version":2,"tx_id":")" + tx +
               R"(","phase":"promoting","repo_id":")" + entry.id +
               R"(","repo":"owner/demo","target_rel":"switch/Demo/Demo.nro","staged_rel":")" +
               kaiupdater::transaction_stage_rel(tx) + R"(","backup_rel":")" +
               kaiupdater::transaction_backup_rel(tx) +
               R"(","original_existed":true,"original_sha256":")" + old_hash +
               R"(","staged_sha256":")" + new_hash +
               R"(","staged_size":1,"release_id":99,"release_tag":"v0.2.0","asset_id":5,"asset_name":"Demo.nro","installed_at":100})");

    kaiupdater::InstallStateStore state;
    const auto conflict = installer.recover_pending_transactions(&state, &state_path);
    assert(conflict.status == kaiupdater::RecoveryStatus::Failed);
    assert(conflict.recovery_required);
    assert(conflict.error.find("neither") != std::string::npos);
    assert(disk_hash(target_abs) == other_hash);
    assert(std::filesystem::exists(installer.journal_path()));
    assert(disk_hash(backup) == old_hash);
    const auto again = installer.recover_pending_transactions(&state, &state_path);
    assert(again.recovery_required);
    assert(disk_hash(target_abs) == other_hash);

    // Staging path inside tmp/ but for a different transaction id is rejected.
    write_text(installer.journal_path(),
               R"({"schema_version":2,"tx_id":")" + tx +
               R"(","phase":"prepared","repo_id":")" + entry.id +
               R"(","repo":"owner/demo","target_rel":"switch/Demo/Demo.nro","staged_rel":"config/kaiupdater/tmp/tx_ffffffffffffffff_stage.part","backup_rel":")" +
               kaiupdater::transaction_backup_rel(tx) +
               R"(","original_existed":true,"original_sha256":")" + old_hash +
               R"(","staged_sha256":")" + new_hash +
               R"(","staged_size":1,"release_id":99,"release_tag":"v0.2.0","asset_id":5,"asset_name":"Demo.nro","installed_at":100})");
    const auto bad_path = installer.recover_pending_transactions(&state, &state_path);
    assert(bad_path.status == kaiupdater::RecoveryStatus::CorruptJournalPreserved);
    assert(std::filesystem::exists(installer.journal_path()));
    std::filesystem::remove(installer.journal_path());

    // Pre-existing stage artifact for the first id is not overwritten.
    assert(setenv("KAIUPDATER_TEST_TX_NONCE", "7", 1) == 0);
    const std::string blocked_id = kaiupdater::make_transaction_id(
        entry.id, entry.canonical_target_rel, 1000, 1,
        static_cast<std::uint64_t>(::getpid()), 7, 0);
    const auto blocked_stage = sdmc / kaiupdater::transaction_stage_rel(blocked_id);
    write_bytes(blocked_stage, old_bytes);
    const std::string blocked_hash = disk_hash(blocked_stage);

    write_bytes(target_abs, old_bytes);
    FakeHttpClient http;
    http.nro_payload = new_bytes;
    http.sums_body = new_hash + "  Demo.nro\n";
    kaiupdater::GitHubClient gh(http);
    kaiupdater::TransactionInstaller fresh(sdmc);
    const auto status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", new_bytes, true);
    const auto installed = fresh.install_nro(
        status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 1000);
    assert(installed.ok);
    assert(disk_hash(blocked_stage) == blocked_hash);
    assert(disk_hash(target_abs) == new_hash);
    unsetenv("KAIUPDATER_TEST_TX_NONCE");

    // Cleanup failure keeps the committed journal for a later retry.
    write_bytes(target_abs, old_bytes);
    kaiupdater::InstallStateStore state2;
    kaiupdater::TransactionInstaller cleanup_installer(sdmc);
    const kaiupdater::FsFaultHook fail_cleanup = [](std::string_view stage) {
        return stage != "cleanup_backup";
    };
    const auto cleanup_fail = cleanup_installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state2, state_path, nullptr, nullptr, 1000,
        kaiupdater::InstallFaultPoint::None, fail_cleanup);
    assert(!cleanup_fail.ok && cleanup_fail.recovery_required);
    assert(std::filesystem::exists(cleanup_installer.journal_path()));
    assert(read_text(cleanup_installer.journal_path()).find("committed") != std::string::npos);
    assert(disk_hash(target_abs) == new_hash);
    kaiupdater::TransactionInstaller cleanup_recovery(sdmc);
    const auto cleaned = cleanup_recovery.recover_pending_transactions(&state2, &state_path);
    assert(!cleaned.recovery_required);
    assert(!std::filesystem::exists(cleanup_recovery.journal_path()));
    assert(disk_hash(target_abs) == new_hash);

    write_bytes(target_abs, old_bytes);
    const auto identical_status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", old_bytes, true);
    int identical_moves = 0;
    const kaiupdater::FsFaultHook corrupt_identical_backup = [&](std::string_view stage) {
        if (stage == "move_before_swap") {
            ++identical_moves;
            if (identical_moves == 2) {
                write_bytes(target_abs, old_bytes);
                for (const auto& ent : std::filesystem::directory_iterator(sdmc / "config/kaiupdater/tmp")) {
                    if (ent.path().filename().string().find("_backup.bak") != std::string::npos) {
                        write_bytes(ent.path(), other_bytes);
                    }
                }
                return false;
            }
        }
        return true;
    };
    FakeHttpClient identical_http;
    identical_http.nro_payload = old_bytes;
    identical_http.sums_body = old_hash + "  Demo.nro\n";
    kaiupdater::GitHubClient identical_gh(identical_http);
    kaiupdater::InstallStateStore identical_state;
    kaiupdater::TransactionInstaller identical_installer(sdmc);
    const auto identical_rolled = identical_installer.install_nro(
        identical_status, identical_gh, kaiupdater::AppConfig{}, identical_state, state_path, nullptr, nullptr, 2500,
        kaiupdater::InstallFaultPoint::None, corrupt_identical_backup);
    assert(!identical_rolled.ok);
    assert(identical_rolled.rollback == kaiupdater::RollbackOutcome::Succeeded);
    assert(!identical_rolled.recovery_required);
    assert(!std::filesystem::exists(identical_installer.journal_path()));
    assert(disk_hash(target_abs) == old_hash);
    std::filesystem::remove_all(sdmc / "config/kaiupdater/tmp");

    // Rollback must not report success when the backup hash does not match.
    write_bytes(target_abs, old_bytes);
    int moves = 0;
    const kaiupdater::FsFaultHook corrupt_backup = [&](std::string_view stage) {
        if (stage == "move_before_swap") {
            ++moves;
            if (moves == 2) {
                for (const auto& ent : std::filesystem::directory_iterator(sdmc / "config/kaiupdater/tmp")) {
                    if (ent.path().filename().string().find("_backup.bak") != std::string::npos) {
                        write_bytes(ent.path(), other_bytes);
                    }
                }
                return false;
            }
        }
        return true;
    };
    kaiupdater::InstallStateStore state3;
    kaiupdater::TransactionInstaller rollback_installer(sdmc);
    const auto rolled = rollback_installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state3, state_path, nullptr, nullptr, 3000,
        kaiupdater::InstallFaultPoint::None, corrupt_backup);
    assert(!rolled.ok);
    assert(rolled.rollback == kaiupdater::RollbackOutcome::Failed);
    assert(rolled.recovery_required);
    assert(std::filesystem::exists(rollback_installer.journal_path()));
    assert(!std::filesystem::exists(target_abs));

    std::filesystem::remove_all(tmp);
}

int crash_worker_entry(const char* scenario, const char* sdmc_text) {
    const std::filesystem::path sdmc(sdmc_text);
    kaiupdater::set_force_fat_style_replace(true);
    const std::string kind = scenario;
    if (kind == "journal-metadata") {
        kaiupdater::set_process_crash_stage("write_after_prev_backup", 1, "journal.json");
    } else if (kind == "backup") {
        kaiupdater::set_process_crash_stage("install_after_backup", 1);
    } else if (kind == "promote") {
        kaiupdater::set_process_crash_stage("install_after_promote", 1);
    } else if (kind == "state-metadata") {
        kaiupdater::set_process_crash_stage("write_after_prev_backup", 1, "state.json");
    } else if (kind == "cleanup") {
        kaiupdater::set_process_crash_stage("install_during_cleanup", 1);
    } else {
        return 2;
    }

    const auto entry = make_demo_entry();
    const auto old_bytes = make_nro_bytes("0.1.0");
    const auto new_bytes = make_nro_bytes("0.2.0");
    const std::string old_hash = kaiupdater::sha256_hex(old_bytes);
    const std::string new_hash = kaiupdater::sha256_hex(new_bytes);
    FakeHttpClient http;
    http.nro_payload = new_bytes;
    http.sums_body = new_hash + "  Demo.nro\n";
    kaiupdater::GitHubClient gh(http);
    kaiupdater::InstallStateStore state;
    kaiupdater::TransactionInstaller installer(sdmc);
    const auto status = make_app_status(entry, "0.1.0", old_hash, "v0.2.0", new_bytes, true);
    const auto result = installer.install_nro(
        status, gh, kaiupdater::AppConfig{}, state,
        sdmc / "config/kaiupdater/state.json", nullptr, nullptr, 1000);
    (void)result;
    return 2;
}

void expect_crash(const char* self, const char* scenario, const std::filesystem::path& sdmc) {
    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl(self, self, "--crash-worker", scenario, sdmc.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == kaiupdater::kProcessCrashExitCode);
}

void test_subprocess_fat_crash_recovery(const char* self) {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "kaiupdater_test_crash";
    std::filesystem::remove_all(root);
    const auto entry = make_demo_entry();
    const auto old_bytes = make_nro_bytes("0.1.0");
    const auto new_bytes = make_nro_bytes("0.2.0");
    const std::string old_hash = kaiupdater::sha256_hex(old_bytes);
    const std::string new_hash = kaiupdater::sha256_hex(new_bytes);
    const std::string marker = "record-from-prev";
    const std::string seed =
        std::string("{\"schema_version\":1,\"records\":{\"owner/other|switch/Other/Other.nro\":{") +
        "\"repo\":\"owner/other\",\"target_path\":\"switch/Other/Other.nro\",\"release_id\":1," +
        "\"release_tag\":\"" + marker + "\",\"asset_id\":1,\"asset_name\":\"Other.nro\"," +
        "\"installed_sha256\":\"" + std::string(64, 'a') + "\",\"installed_at\":1," +
        "\"installed_paths\":[\"switch/Other/Other.nro\"]}}}";

    const auto prepare = [&](const std::filesystem::path& sdmc) {
        std::filesystem::remove_all(sdmc);
        write_bytes(sdmc / "switch/Demo/Demo.nro", old_bytes);
        write_text(sdmc / "config/kaiupdater/state.json", seed);
    };
    const auto fresh_recover = [&](const std::filesystem::path& sdmc) {
        kaiupdater::InstallStateStore state;
        kaiupdater::TransactionInstaller installer(sdmc);
        const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
        const auto outcome = installer.recover_pending_transactions(&state, &state_path);
        return std::pair{outcome, installer.has_unresolved_journal()};
    };

    {
        const auto sdmc = root / "journal";
        prepare(sdmc);
        expect_crash(self, "journal-metadata", sdmc);
        const auto journal = sdmc / "config/kaiupdater/journal.json";
        assert(!std::filesystem::exists(journal));
        assert(std::filesystem::exists(std::filesystem::path(journal.string() + ".prev")));
        assert(std::filesystem::exists(std::filesystem::path(journal.string() + ".tmp")));
        assert(read_text(std::filesystem::path(journal.string() + ".prev")).find("prepared") != std::string::npos);
        assert(read_text(std::filesystem::path(journal.string() + ".tmp")).find("promoting") != std::string::npos);
        assert(!std::filesystem::exists(sdmc / "switch/Demo/Demo.nro"));
        kaiupdater::TransactionInstaller probe(sdmc);
        assert(probe.has_unresolved_journal());
        const auto [outcome, unresolved] = fresh_recover(sdmc);
        assert(!outcome.recovery_required && !unresolved);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == old_hash);
        assert(read_text(sdmc / "config/kaiupdater/state.json").find(marker) != std::string::npos);
    }

    {
        const auto sdmc = root / "backup";
        prepare(sdmc);
        expect_crash(self, "backup", sdmc);
        const auto journal = sdmc / "config/kaiupdater/journal.json";
        assert(read_text(journal).find("prepared") != std::string::npos);
        assert(!std::filesystem::exists(sdmc / "switch/Demo/Demo.nro"));
        bool saw_backup = false;
        for (const auto& ent : std::filesystem::directory_iterator(sdmc / "config/kaiupdater/tmp")) {
            if (ent.path().filename().string().find("_backup.bak") != std::string::npos) {
                saw_backup = true;
                assert(disk_hash(ent.path()) == old_hash);
            }
        }
        assert(saw_backup);
        const auto [outcome, unresolved] = fresh_recover(sdmc);
        assert(!outcome.recovery_required && !unresolved);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == old_hash);
        assert(read_text(sdmc / "config/kaiupdater/state.json").find(marker) != std::string::npos);
    }

    {
        const auto sdmc = root / "promote";
        prepare(sdmc);
        expect_crash(self, "promote", sdmc);
        assert(read_text(sdmc / "config/kaiupdater/journal.json").find("promoting") != std::string::npos);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == new_hash);
        const auto [outcome, unresolved] = fresh_recover(sdmc);
        assert(!outcome.recovery_required && !unresolved);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == new_hash);
        kaiupdater::InstallStateStore reloaded;
        std::string err;
        assert(reloaded.load(sdmc / "config/kaiupdater/state.json", err));
        const auto rec = reloaded.find(entry.id);
        assert(rec.has_value() && rec->installed_sha256 == new_hash);
        assert(reloaded.find("owner/other|switch/Other/Other.nro").has_value());
    }

    {
        const auto sdmc = root / "state";
        prepare(sdmc);
        expect_crash(self, "state-metadata", sdmc);
        const auto state_path = sdmc / "config/kaiupdater/state.json";
        assert(!std::filesystem::exists(state_path));
        assert(read_text(std::filesystem::path(state_path.string() + ".prev")).find(marker) != std::string::npos);
        assert(std::filesystem::exists(std::filesystem::path(state_path.string() + ".tmp")));
        assert(read_text(sdmc / "config/kaiupdater/journal.json").find("promoted") != std::string::npos);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == new_hash);
        const auto [outcome, unresolved] = fresh_recover(sdmc);
        assert(!outcome.recovery_required && !unresolved);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == new_hash);
        const std::string saved = read_text(state_path);
        assert(saved.find(marker) != std::string::npos);
        assert(saved.find(new_hash) != std::string::npos);
        assert(!std::filesystem::exists(std::filesystem::path(state_path.string() + ".prev")));
        assert(!std::filesystem::exists(std::filesystem::path(state_path.string() + ".tmp")));
    }

    {
        const auto sdmc = root / "cleanup";
        prepare(sdmc);
        expect_crash(self, "cleanup", sdmc);
        assert(read_text(sdmc / "config/kaiupdater/journal.json").find("committed") != std::string::npos);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == new_hash);
        bool saw_backup = false;
        for (const auto& ent : std::filesystem::directory_iterator(sdmc / "config/kaiupdater/tmp")) {
            if (ent.path().filename().string().find("_backup.bak") != std::string::npos) {
                saw_backup = true;
                assert(disk_hash(ent.path()) == old_hash);
            }
        }
        assert(saw_backup);
        const auto [outcome, unresolved] = fresh_recover(sdmc);
        assert(!outcome.recovery_required && !unresolved);
        assert(disk_hash(sdmc / "switch/Demo/Demo.nro") == new_hash);
        assert(!std::filesystem::exists(sdmc / "config/kaiupdater/journal.json"));
        assert(read_text(sdmc / "config/kaiupdater/state.json").find(marker) != std::string::npos);
        saw_backup = false;
        if (std::filesystem::exists(sdmc / "config/kaiupdater/tmp")) {
            for (const auto& ent : std::filesystem::directory_iterator(sdmc / "config/kaiupdater/tmp")) {
                if (ent.path().filename().string().find("_backup.bak") != std::string::npos) {
                    saw_backup = true;
                }
            }
        }
        assert(!saw_backup);
    }

    std::filesystem::remove_all(root);
}

class QuietHttp final : public kaiupdater::HttpClient {
public:
    kaiupdater::HttpResponse get(const kaiupdater::HttpRequest&, const std::atomic<bool>*) override {
        kaiupdater::HttpResponse response;
        response.status_code = 500;
        return response;
    }
    bool download_to_file(const kaiupdater::HttpRequest&,
                          const std::filesystem::path&,
                          kaiupdater::DownloadProgressFn,
                          const std::atomic<bool>*,
                          kaiupdater::HttpResponse& out_response) override {
        out_response.status_code = 500;
        return false;
    }
};

kaiupdater::WorkerEvent load_inventory(kaiupdater::AsyncWorker& worker) {
    worker.start_load_inventory();
    for (int i = 0; i < 200; ++i) {
        std::vector<kaiupdater::WorkerEvent> events;
        worker.poll_events(events);
        for (const auto& event : events) {
            if (event.kind == kaiupdater::WorkerEvent::Kind::InventoryLoaded) return event;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(false && "inventory load timed out");
    std::abort();
}

void test_recovery_required_does_not_overwrite_state() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_state_guard";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const auto nro = make_nro_bytes("0.1.0");
    const auto changed = make_nro_bytes("0.9.0");
    const std::filesystem::path nro_path = sdmc / "switch/Demo/Demo.nro";
    write_bytes(nro_path, nro);
    write_text(sdmc / "config/kaiupdater/repos.json",
               R"({"apps":[{"name":"Demo","repo":"owner/demo","asset":"Demo.nro","target":"sdmc:/switch/Demo/Demo.nro"}]})");
    const std::string hash = kaiupdater::sha256_hex(nro);
    const std::string state_body =
        std::string("{\"schema_version\":1,\"records\":{\"owner/demo|switch/Demo/Demo.nro\":{") +
        "\"repo\":\"owner/demo\",\"target_path\":\"switch/Demo/Demo.nro\",\"release_id\":3," +
        "\"release_tag\":\"v0.1.0\",\"asset_id\":4,\"asset_name\":\"Demo.nro\"," +
        "\"installed_sha256\":\"" + hash + "\",\"installed_at\":5," +
        "\"installed_paths\":[\"switch/Demo/Demo.nro\"]}}}";
    const auto state_path = sdmc / "config/kaiupdater/state.json";
    write_text(state_path, state_body);

    {
        write_text(state_path, "{not-json");
        const std::string before = read_text(state_path);
        QuietHttp http;
        kaiupdater::AsyncWorker worker(http, sdmc);
        const auto ev = load_inventory(worker);
        assert(ev.recovery_required);
        assert(ev.text.find("state") != std::string::npos);
        assert(read_text(state_path) == before);
    }

    {
        write_text(state_path, state_body);
        write_bytes(nro_path, changed);
        write_text(sdmc / "config/kaiupdater/journal.json", "{");
        QuietHttp http;
        kaiupdater::AsyncWorker worker(http, sdmc);
        const auto ev = load_inventory(worker);
        assert(ev.recovery_required);
        assert(read_text(state_path).find(hash) != std::string::npos);
        assert(std::filesystem::exists(sdmc / "config/kaiupdater/journal.json"));
    }

    std::filesystem::remove_all(tmp);
}

struct ZipMember {
    std::string name;
    std::vector<std::uint8_t> data;
    std::uint16_t method = 0;
    std::uint16_t flags = 0;
    std::uint16_t version_made_by = 20;
    std::uint32_t external_attr = 0;
    std::uint32_t crc_override = 0;
    bool override_crc = false;
    std::uint32_t lie_uncompressed = 0;
    bool lie_size = false;
    bool raw_payload = false;
};

void append_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void append_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }
}

std::vector<std::uint8_t> deflate_raw(const std::vector<std::uint8_t>& data) {
    z_stream strm{};
    assert(deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8,
                        Z_DEFAULT_STRATEGY) == Z_OK);
    strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data.data()));
    strm.avail_in = static_cast<uInt>(data.size());
    std::vector<std::uint8_t> out(deflateBound(&strm, static_cast<uLong>(data.size())) + 64);
    strm.next_out = out.data();
    strm.avail_out = static_cast<uInt>(out.size());
    assert(deflate(&strm, Z_FINISH) == Z_STREAM_END);
    out.resize(strm.total_out);
    deflateEnd(&strm);
    return out;
}

std::vector<std::uint8_t> build_zip(const std::vector<ZipMember>& members) {
    std::vector<std::uint8_t> local;
    std::vector<std::uint8_t> central;
    for (const ZipMember& member : members) {
        std::vector<std::uint8_t> payload = (member.method == 8 && !member.raw_payload)
            ? deflate_raw(member.data) : member.data;
        const std::uint32_t crc = member.override_crc
            ? member.crc_override
            : static_cast<std::uint32_t>(::crc32(
                  0L, reinterpret_cast<const Bytef*>(member.data.data()),
                  static_cast<uInt>(member.data.size())));
        const std::uint32_t uncomp = member.lie_size
            ? member.lie_uncompressed
            : static_cast<std::uint32_t>(member.data.size());
        const auto offset = static_cast<std::uint32_t>(local.size());
        append_u32(local, 0x04034b50u);
        append_u16(local, 20);
        append_u16(local, member.flags);
        append_u16(local, member.method);
        append_u16(local, 0);
        append_u16(local, 0);
        append_u32(local, crc);
        append_u32(local, static_cast<std::uint32_t>(payload.size()));
        append_u32(local, uncomp);
        append_u16(local, static_cast<std::uint16_t>(member.name.size()));
        append_u16(local, 0);
        local.insert(local.end(), member.name.begin(), member.name.end());
        local.insert(local.end(), payload.begin(), payload.end());

        append_u32(central, 0x02014b50u);
        append_u16(central, member.version_made_by);
        append_u16(central, 20);
        append_u16(central, member.flags);
        append_u16(central, member.method);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u32(central, crc);
        append_u32(central, static_cast<std::uint32_t>(payload.size()));
        append_u32(central, uncomp);
        append_u16(central, static_cast<std::uint16_t>(member.name.size()));
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u32(central, member.external_attr);
        append_u32(central, offset);
        central.insert(central.end(), member.name.begin(), member.name.end());
    }
    std::vector<std::uint8_t> zip = local;
    const auto cd_off = static_cast<std::uint32_t>(zip.size());
    zip.insert(zip.end(), central.begin(), central.end());
    const auto cd_size = static_cast<std::uint32_t>(central.size());
    append_u32(zip, 0x06054b50u);
    append_u16(zip, 0);
    append_u16(zip, 0);
    append_u16(zip, static_cast<std::uint16_t>(members.size()));
    append_u16(zip, static_cast<std::uint16_t>(members.size()));
    append_u32(zip, cd_size);
    append_u32(zip, cd_off);
    append_u16(zip, 0);
    return zip;
}

ZipMember stored_member(std::string name, std::vector<std::uint8_t> data) {
    ZipMember member;
    member.name = std::move(name);
    member.data = std::move(data);
    member.method = 0;
    return member;
}

ZipMember deflated_member(std::string name, std::vector<std::uint8_t> data) {
    ZipMember member = stored_member(std::move(name), std::move(data));
    member.method = 8;
    return member;
}

bool zip_left_untouched(const std::filesystem::path& target,
                        const std::string& expected_hash,
                        const kaiupdater::TransactionInstaller& installer) {
    return disk_hash(target) == expected_hash &&
           !std::filesystem::exists(installer.journal_path()) &&
           !std::filesystem::exists(installer.tmp_dir() / "tx_dummy");
}

void test_single_nro_zip_contract() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_zipnro";
    std::filesystem::remove_all(tmp);
    const std::filesystem::path sdmc = tmp / "sdmc";
    const std::filesystem::path state_path = sdmc / "config/kaiupdater/state.json";
    const std::filesystem::path target_abs = sdmc / "switch/akira.nro";

    auto zip_entry = make_demo_entry();
    zip_entry.name = "Akira";
    zip_entry.asset = "akira.zip";
    zip_entry.target = "sdmc:/switch/akira.nro";
    zip_entry.canonical_target_rel = "switch/akira.nro";
    zip_entry.type = kaiupdater::PackageType::Zip;
    zip_entry.sha256_asset.clear();
    zip_entry.id = zip_entry.repo + "|" + zip_entry.canonical_target_rel;

    const auto nro = make_nro_bytes("1.0.0");
    const auto nro2 = make_nro_bytes("1.1.0");
    const std::string nro_hash = kaiupdater::sha256_hex(nro);
    const std::string nro2_hash = kaiupdater::sha256_hex(nro2);
    const auto old_installed = make_nro_bytes("0.9.0");
    const std::string old_hash = kaiupdater::sha256_hex(old_installed);
    write_bytes(target_abs, old_installed);

    auto zip_status = [&](const std::vector<std::uint8_t>& archive,
                          const std::string& member,
                          const std::string& extracted_hash,
                          bool installed) {
        kaiupdater::LocalInventoryItem local;
        local.entry = zip_entry;
        local.installed = installed;
        local.disk_sha256 = installed ? old_hash : "";
        local.nro.display_version = "0.9.0";
        kaiupdater::CatalogPackageRecord pkg;
        pkg.package_id = "akira-ounce";
        pkg.github_repo_id = 42;
        pkg.repo_slug = zip_entry.repo;
        pkg.title = "Akira";
        pkg.release_id = 7;
        pkg.release_tag = "v1.0.0";
        pkg.nacp_version = "1.0.0";
        pkg.install_type = kaiupdater::CatalogInstallType::SingleNroZip;
        pkg.asset = {8, "akira.zip", "https://objects.githubusercontent.com/akira.zip",
                     archive.size(), kaiupdater::sha256_hex(archive)};
        pkg.zip_nro = kaiupdater::CatalogZipNro{member, nro.size(), extracted_hash};
        auto status = kaiupdater::resolve_catalog_status(local, pkg, true);
        assert(status.local.entry.type == kaiupdater::PackageType::Zip);
        assert(status.selected_asset->sha256_digest == pkg.asset.sha256);
        return status;
    };

    FakeHttpClient http;
    kaiupdater::GitHubClient gh(http);
    kaiupdater::TransactionInstaller installer(sdmc);
    kaiupdater::InstallStateStore state;

    auto expect_reject = [&](const std::vector<std::uint8_t>& archive,
                             const std::string& member,
                             const std::string& extracted_hash,
                             const std::string& needle) {
        http.nro_payload = archive;
        const auto status = zip_status(archive, member, extracted_hash, true);
        const auto res = installer.install_nro(
            status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 4000);
        assert(!res.ok);
        if (res.error.find(needle) == std::string::npos) {
            std::fprintf(stderr, "Expected ZIP error containing '%s', got '%s'\n",
                         needle.c_str(), res.error.c_str());
        }
        assert(res.error.find(needle) != std::string::npos);
        assert(disk_hash(target_abs) == old_hash);
        assert(!std::filesystem::exists(installer.journal_path()));
        for (const auto& ent : std::filesystem::recursive_directory_iterator(sdmc / "config")) {
            const auto name = ent.path().filename().string();
            assert(name.find(".part") == std::string::npos);
            assert(name.find(".zip") == std::string::npos);
        }
    };

    // 1. Deflate happy path upgrades an existing NRO and records the extracted hash.
    {
        const auto archive = build_zip({
            stored_member("README.md", {'h', 'i'}),
            deflated_member("switch/akira.nro", nro),
        });
        http.nro_payload = archive;
        const auto status = zip_status(archive, "switch/akira.nro", nro_hash, true);
        const auto res = installer.install_nro(
            status, gh, kaiupdater::AppConfig{}, state, state_path, nullptr, nullptr, 4000);
        assert(res.ok);
        assert(res.installed_sha256 == nro_hash);
        assert(disk_hash(target_abs) == nro_hash);
        assert(!std::filesystem::exists(installer.journal_path()));
        kaiupdater::InstallStateStore reloaded;
        std::string err;
        assert(reloaded.load(state_path, err));
        const auto rec = reloaded.find(zip_entry.id);
        assert(rec.has_value() && rec->installed_sha256 == nro_hash);
        assert(!std::filesystem::exists(sdmc / "switch/akira.zip"));
    }

    // Store method, member matched, fresh install after removing the upgrade.
    {
        std::filesystem::remove(target_abs);
        const auto archive = build_zip({stored_member("switch/akira.nro", nro2)});
        http.nro_payload = archive;
        auto status = zip_status(archive, "switch/akira.nro", nro2_hash, false);
        status.local.disk_sha256.clear();
        kaiupdater::InstallStateStore state_store;
        const auto res = installer.install_nro(
            status, gh, kaiupdater::AppConfig{}, state_store, state_path, nullptr, nullptr, 4001);
        assert(res.ok && res.installed_sha256 == nro2_hash);
        assert(disk_hash(target_abs) == nro2_hash);
        write_bytes(target_abs, old_installed);
    }

    // 2. Traversal, absolute path, backslash.
    expect_reject(build_zip({stored_member("../switch/evil.nro", nro)}), "", "", "'.'");
    expect_reject(build_zip({stored_member("switch/../../kaihen/boot.nro", nro)}), "", "", "'.'");
    expect_reject(build_zip({stored_member("/switch/evil.nro", nro)}), "", "", "absolute");
    expect_reject(build_zip({stored_member("switch\\evil.nro", nro)}), "", "", "backslash");

    // 3. Symlink.
    {
        ZipMember link = stored_member("switch/akira.nro", nro);
        link.version_made_by = static_cast<std::uint16_t>(3u << 8);
        link.external_attr = 0120000u << 16;
        expect_reject(build_zip({link}), "", "", "symlink");
    }

    // 4. Case-insensitive collision.
    expect_reject(build_zip({
        stored_member("switch/App.nro", nro),
        stored_member("switch/app.nro", nro2),
    }), "", "", "case-insensitive");

    // 5. Two NROs, and an NRO plus a resource payload.
    expect_reject(build_zip({
        stored_member("switch/a.nro", nro),
        stored_member("switch/b.nro", nro2),
    }), "", "", "more than one");
    expect_reject(build_zip({
        stored_member("switch/akira.nro", nro),
        stored_member("data/assets.pak", {'p'}),
    }), "", "", "Contract 1");

    // An archive-open failure keeps a shareable report after staging is cleaned.
    {
        const std::vector<std::uint8_t> invalid_zip(32, 0);
        expect_reject(invalid_zip, "switch/akira.nro", nro_hash, "ZIP archive open");
        const auto report = read_text(state_path.parent_path() / "last-install-error.log");
        assert(report.find("Expected archive size: 32") != std::string::npos);
        assert(report.find(kaiupdater::sha256_hex(invalid_zip)) != std::string::npos);
        assert(report.find("libzip 1.12.1, code ") != std::string::npos);
        assert(report.find("https://") == std::string::npos);
    }

    // 6. Switch 1 NRO inside an otherwise valid ZIP.
    {
        const auto sw1 = make_nro_bytes("1.0.0", false);
        const auto archive = build_zip({deflated_member("switch/akira.nro", sw1)});
        expect_reject(archive, "switch/akira.nro", kaiupdater::sha256_hex(sw1), "Switch 2");
    }

    // 7. Lied size, bad CRC, and a stream that exceeds the ceiling.
    {
        ZipMember lied = deflated_member("switch/akira.nro", nro);
        lied.lie_size = true;
        lied.lie_uncompressed = static_cast<std::uint32_t>(nro.size() + 8);
        expect_reject(build_zip({lied}), "", "", "CRC-32");
        ZipMember bad_crc = stored_member("switch/akira.nro", nro);
        bad_crc.override_crc = true;
        bad_crc.crc_override = 1;
        expect_reject(build_zip({bad_crc}), "", "", "CRC-32");

        std::vector<std::uint8_t> zeros(256u * 1024u, 0);
        ZipMember bomb = deflated_member("switch/akira.nro", zeros);
        bomb.lie_size = true;
        bomb.lie_uncompressed = 0xFFFFFFFEu;
        const auto bomb_zip = build_zip({bomb});
        const auto dest = tmp / "bomb.nro";
        std::string hash;
        std::uint64_t size = 0;
        std::string err;
        kaiupdater::ZipExtractLimits tiny;
        tiny.max_single_nro_uncompressed_bytes = 64u * 1024u;
        tiny.max_total_uncompressed_bytes = 64u * 1024u;
        assert(!kaiupdater::extract_single_nro_from_zip(
            [&]() {
                const auto path = tmp / "bomb.zip";
                write_bytes(path, bomb_zip);
                return path;
            }(),
            dest, "switch/akira.nro", "", tiny, hash, size, err));
        assert(err.find("Contract 1") != std::string::npos ||
               err.find("exceeded") != std::string::npos ||
               err.find("corrupt") != std::string::npos);
        assert(!std::filesystem::exists(dest));
    }

    // 8. Expected member and extracted hash mismatches.
    {
        const auto archive = build_zip({stored_member("switch/akira.nro", nro)});
        expect_reject(archive, "switch/other.nro", "", "expected_zip_nro_member");
        expect_reject(archive, "switch/akira.nro", std::string(64, 'a'), "expected_extracted_nro_sha256");
    }

    // Encrypted flag is rejected before extraction.
    {
        ZipMember locked = deflated_member("switch/akira.nro", nro);
        locked.flags = 1;
        expect_reject(build_zip({locked}), "", "", "Encrypted");
    }

    // The custom ZIP path uses the same Contract 1 extractor with a local hash.
    {
        using namespace kaiupdater;
        LocalInventoryItem local;
        local.entry = zip_entry;
        local.entry.asset = "*";
        local.entry.type = PackageType::Nro;
        local.installed = true;
        local.disk_sha256 = old_hash;
        local.effective_local_version = "0.9.0";
        ReleaseFetchResult fetch;
        fetch.status = ReleaseFetchStatus::Ok;
        fetch.release.emplace().tag_name = "v1.0.0";
        http.nro_payload = build_zip({stored_member("switch/akira.nro", nro)});
        fetch.release->assets = {{8, "akira.zip", "https://objects.githubusercontent.com/akira.zip",
                                  http.nro_payload.size(), {}, {}}};
        const auto status = resolve_app_status(local, fetch);
        assert(status.local.entry.type == PackageType::Zip && can_install_app(status));
        assert(!status.has_cryptographic_verification && status.explicit_install_confirmation);
        const auto result = installer.install_nro(status, gh, AppConfig{}, state, state_path, nullptr, nullptr, 4010);
        assert(result.ok && result.installed_sha256 == nro_hash);
        assert(disk_hash(target_abs) == nro_hash);
        assert(!std::filesystem::exists(installer.journal_path()));
    }

    (void)zip_left_untouched;
    std::filesystem::remove_all(tmp);
}

void append_u64_le(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }
}

void test_malformed_zip_corpus() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "kaiupdater_test_zip_corpus";
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    const auto nro = make_nro_bytes("1.2.3");
    const std::string nro_hash = kaiupdater::sha256_hex(nro);
    const auto valid_store = build_zip({stored_member("switch/app.nro", nro)});
    const auto valid_deflate = build_zip({
        stored_member("LICENCE.txt", {'o', 'k'}),
        stored_member("NOTICE.md", {'n', 'o', 't', 'e'}),
        deflated_member("switch/app.nro", nro),
    });

    const auto expect_ok = [&](const std::vector<std::uint8_t>& archive) {
        const auto zpath = tmp / "ok.zip";
        const auto dest = tmp / "ok.nro";
        write_bytes(zpath, archive);
        std::string sha, err;
        std::uint64_t sz = 0;
        assert(kaiupdater::extract_single_nro_from_zip(
            zpath, dest, "switch/app.nro", nro_hash, {}, sha, sz, err));
        assert(sha == nro_hash && sz == nro.size() && disk_hash(dest) == nro_hash);
        std::filesystem::remove(dest);
    };
    expect_ok(valid_store);
    expect_ok(valid_deflate);

    std::vector<std::vector<std::uint8_t>> malformed;
    std::vector<ZipMember> members{stored_member("switch/app.nro", nro)};
    for (std::size_t i = 1; i < kaiupdater::ZipExtractLimits{}.max_entries; ++i) {
        members.push_back(stored_member("dir" + std::to_string(i) + "/", {}));
    }
    expect_ok(build_zip(members));
    members.push_back(stored_member("extra/", {}));
    malformed.push_back(build_zip(members));

    // 1. Empty and sub-EOCD truncated buffers
    malformed.push_back({});
    malformed.push_back({0x50, 0x4b, 0x05, 0x06});
    malformed.emplace_back(21, 0);

    // 2. Progressive prefix truncations across LFH, payload, CD, and EOCD
    for (std::size_t cut : std::initializer_list<std::size_t>{
             10, 29, 35, valid_deflate.size() / 2,
             valid_deflate.size() - 23, valid_deflate.size() - 5,
             valid_deflate.size() - 1}) {
        if (cut < valid_deflate.size()) {
            malformed.emplace_back(valid_deflate.begin(),
                                   valid_deflate.begin() + static_cast<std::ptrdiff_t>(cut));
        }
    }

    // 3. Trailing garbage after EOCD (invalidates EOCD comment length invariant)
    {
        auto z = valid_store;
        z.push_back(0xAA);
        z.push_back(0xBB);
        malformed.push_back(std::move(z));
    }

    // 4. Multi-disk EOCD & mismatched entries_on_disk vs total_entries
    {
        auto z = valid_store;
        z[z.size() - 22 + 4] = 1; // disk_num = 1
        malformed.push_back(z);
    }
    {
        auto z = valid_store;
        z[z.size() - 22 + 8] = 0; // entries_on_disk = 0, total_entries = 1
        malformed.push_back(z);
    }

    // 5. ZIP64 EOCD locator with out-of-range / negative-signed uint64 offset (UBSan check)
    {
        std::vector<std::uint8_t> z64;
        // Fake 20-byte ZIP64 locator with offset 0xFFFFFFFFFFFFFFF0 followed by sentinel EOCD
        append_u32(z64, 0x07064b50u);
        append_u32(z64, 0);
        append_u64_le(z64, 0xFFFFFFFFFFFFFFF0ull);
        append_u32(z64, 1);
        append_u32(z64, 0x06054b50u);
        append_u16(z64, 0);
        append_u16(z64, 0);
        append_u16(z64, 0xFFFFu);
        append_u16(z64, 0xFFFFu);
        append_u32(z64, 0xFFFFFFFFu);
        append_u32(z64, 0xFFFFFFFFu);
        append_u16(z64, 0);
        malformed.push_back(std::move(z64));
    }

    // 6. Truncated / malformed ZIP64 extra field in Central Directory
    {
        std::vector<std::uint8_t> z;
        const std::string name = "switch/app.nro";
        append_u32(z, 0x04034b50u);
        append_u16(z, 45);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u32(z, 0);
        append_u32(z, 0);
        append_u32(z, 0);
        append_u16(z, static_cast<std::uint16_t>(name.size()));
        append_u16(z, 0);
        z.insert(z.end(), name.begin(), name.end());
        const auto cd_off = static_cast<std::uint32_t>(z.size());
        append_u32(z, 0x02014b50u);
        append_u16(z, 45);
        append_u16(z, 45);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u32(z, 0);
        append_u32(z, 0xFFFFFFFFu); // sentinel needs 8 bytes in ZIP64 extra
        append_u32(z, 0);
        append_u16(z, static_cast<std::uint16_t>(name.size()));
        append_u16(z, 8); // extra_len = 8, but ZIP64 record claims size 16 -> out-of-bounds
        append_u16(z, 0);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u32(z, 0);
        append_u32(z, 0);
        z.insert(z.end(), name.begin(), name.end());
        append_u16(z, 0x0001u);
        append_u16(z, 16);
        append_u32(z, 0);
        const auto cd_size = static_cast<std::uint32_t>(z.size()) - cd_off;
        append_u32(z, 0x06054b50u);
        append_u16(z, 0);
        append_u16(z, 0);
        append_u16(z, 1);
        append_u16(z, 1);
        append_u32(z, cd_size);
        append_u32(z, cd_off);
        append_u16(z, 0);
        malformed.push_back(std::move(z));
    }

    // 7. Local vs central method, name, CRC and interpretation flags, plus an invalid offset.
    {
        auto z = valid_store;
        z[8] = 8; // LFH claims deflate while CD claims store
        malformed.push_back(std::move(z));
    }
    {
        auto z = valid_store;
        z[30] = 'X'; // LFH filename differs from CD filename
        malformed.push_back(std::move(z));
    }
    {
        auto z = valid_store;
        z[14] ^= 0xFFu; // LFH CRC differs from CD CRC while bit 3 is clear
        malformed.push_back(std::move(z));
    }
    for (std::uint8_t flag : {0x01, 0x08, 0x40}) {
        auto z = valid_store;
        z[6] ^= flag;
        malformed.push_back(std::move(z));
    }
    {
        auto z = valid_store;
        // Point CD local_offset into CD itself
        const std::size_t cd_pos = z.size() - 22 - (46 + 14);
        write_le32(z, cd_pos + 42, static_cast<std::uint32_t>(cd_pos));
        malformed.push_back(std::move(z));
    }

    // 8. Stored entry where compressed_size != uncompressed_size
    {
        ZipMember bad_store = stored_member("switch/app.nro", nro);
        bad_store.lie_size = true;
        bad_store.lie_uncompressed = static_cast<std::uint32_t>(nro.size() + 1);
        malformed.push_back(build_zip({bad_store}));
    }

    // 9. Corrupt deflate stream & trailing unconsumed bytes in deflate stream
    {
        auto z = valid_deflate;
        const std::size_t payload_pos = 30 + 11 + 2 + 30 + 9 + 4 + 30 + 14;
        z[payload_pos] = 0xFF;
        z[payload_pos + 1] = 0xFF;
        z[payload_pos + 2] = 0xFF;
        malformed.push_back(std::move(z));
    }

    // 10. Disguised payload starting with doc prefix ("readme_payload.bin") and protected targets
    malformed.push_back(build_zip({
        stored_member("readme_payload.bin", {'x'}),
        stored_member("switch/app.nro", nro),
    }));
    malformed.push_back(build_zip({stored_member("hbmenu.nro", nro)}));
    malformed.push_back(build_zip({stored_member("switch/KaiUpdater.nro", nro)}));
    malformed.push_back(build_zip({stored_member("kaihen/bin/hen/main.nro", nro)}));
    malformed.push_back(build_zip({stored_member("switch/ evil\x7f.nro", nro)}));
    malformed.push_back(build_zip({stored_member("C:switch/app.nro", nro)}));
    malformed.push_back(build_zip({stored_member(std::string("switch/app.nro\0suffix", 21), nro)}));
    malformed.push_back(build_zip({stored_member("switch/\xff.nro", nro)}));

    // 11. Special Unix file types (FIFO, char device, socket)
    for (std::uint32_t mode : {0010000u, 0020000u, 0060000u, 0140000u}) {
        ZipMember special = stored_member("switch/app.nro", nro);
        special.version_made_by = static_cast<std::uint16_t>(3u << 8);
        special.external_attr = mode << 16;
        malformed.push_back(build_zip({special}));
    }

    // 12. Overflow-safe ratio check, max_entries ceiling enforcement, and truncated Deflate stream
    {
        const auto zpath = tmp / "ratio.zip";
        std::vector<std::uint8_t> big(8192, 0);
        write_bytes(zpath, build_zip({deflated_member("switch/app.nro", big)}));
        // Also test max_expansion_ratio = 0 boundary
        kaiupdater::ZipExtractLimits zero_ratio;
        zero_ratio.max_expansion_ratio = 0;
        std::vector<std::uint8_t> incompressible(6000);
        for (std::size_t i = 0; i < incompressible.size(); ++i) {
            incompressible[i] = static_cast<std::uint8_t>((i * 131u + 17u) & 0xFFu);
        }
        write_bytes(zpath, build_zip({stored_member("switch/app.nro", incompressible)}));
        std::string sha, err;
        std::uint64_t sz = 0;
        const auto dest = tmp / "out.nro";
        assert(!kaiupdater::extract_single_nro_from_zip(
            zpath, dest, "", "", zero_ratio, sha, sz, err));
        assert(!std::filesystem::exists(dest));

        // Overrides above the compiled ceiling are explicitly rejected.
        kaiupdater::ZipExtractLimits too_many;
        too_many.max_entries = kaiupdater::kMaxZipEntriesCeiling + 44;
        assert(!kaiupdater::extract_single_nro_from_zip(
            zpath, dest, "", "", too_many, sha, sz, err));
        assert(err.find("ceiling") != std::string::npos);
        assert(!std::filesystem::exists(dest));

        // Deflate stream delivering all expected bytes + matching CRC-32/size but missing BFINAL/Z_STREAM_END.
        ZipMember truncated_deflate;
        truncated_deflate.name = "switch/app.nro";
        truncated_deflate.method = 8;
        truncated_deflate.raw_payload = true;
        truncated_deflate.override_crc = true;
        truncated_deflate.crc_override = static_cast<std::uint32_t>(
            ::crc32(0L, reinterpret_cast<const Bytef*>(nro.data()), static_cast<uInt>(nro.size())));
        truncated_deflate.lie_size = true;
        truncated_deflate.lie_uncompressed = static_cast<std::uint32_t>(nro.size());
        const auto nro_len = static_cast<std::uint16_t>(nro.size());
        const auto nro_nlen = static_cast<std::uint16_t>(~nro_len);
        truncated_deflate.data.push_back(0x00); // BFINAL=0, BTYPE=00 (non-final stored block)
        truncated_deflate.data.push_back(static_cast<std::uint8_t>(nro_len & 0xFFu));
        truncated_deflate.data.push_back(static_cast<std::uint8_t>(nro_len >> 8));
        truncated_deflate.data.push_back(static_cast<std::uint8_t>(nro_nlen & 0xFFu));
        truncated_deflate.data.push_back(static_cast<std::uint8_t>(nro_nlen >> 8));
        truncated_deflate.data.insert(truncated_deflate.data.end(), nro.begin(), nro.end());
        const auto trunc_zip = tmp / "truncated_deflate.zip";
        write_bytes(trunc_zip, build_zip({truncated_deflate}));
        err.clear();
        assert(!kaiupdater::extract_single_nro_from_zip(
            trunc_zip, dest, "switch/app.nro", nro_hash, {}, sha, sz, err));
        assert(!err.empty());
        assert(!std::filesystem::exists(dest));
    }

    for (std::size_t idx = 0; idx < malformed.size(); ++idx) {
        const auto zpath = tmp / ("bad_" + std::to_string(idx) + ".zip");
        const auto dest = tmp / ("bad_" + std::to_string(idx) + ".nro");
        write_bytes(zpath, malformed[idx]);
        std::string sha, err;
        std::uint64_t sz = 0;
        const bool ok = kaiupdater::extract_single_nro_from_zip(
            zpath, dest, "", "", {}, sha, sz, err);
        assert(!ok && !err.empty());
        assert(!std::filesystem::exists(dest));
    }

    std::filesystem::remove_all(tmp);
}

int extract_zip_cli(int argc, char** argv) {
    if (argc < 4 || argc > 6) {
        return 2;
    }
    const std::filesystem::path zip_path(argv[2]);
    const std::filesystem::path dest_path(argv[3]);
    const std::string_view expected_member = argc >= 5 ? std::string_view(argv[4]) : std::string_view{};
    const std::string_view expected_sha = argc >= 6 ? std::string_view(argv[5]) : std::string_view{};
    std::string out_sha;
    std::uint64_t out_size = 0;
    std::string out_err;
    if (!kaiupdater::extract_single_nro_from_zip(
            zip_path, dest_path, expected_member, expected_sha, {}, out_sha, out_size, out_err)) {
        std::fprintf(stderr, "%s\n", out_err.c_str());
        return 1;
    }
    std::printf("%s %llu\n", out_sha.c_str(), static_cast<unsigned long long>(out_size));
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--crash-worker") {
        return crash_worker_entry(argv[2], argv[3]);
    }
    if (argc >= 2 && std::string(argv[1]) == "--extract-zip") {
        return extract_zip_cli(argc, argv);
    }
    test_write_ahead_fault_boundaries_and_idempotent_recovery();
    test_transaction_journal_round_trip_and_strict_rejection();
    test_fs_fault_hooks_and_corrupt_journal();
    test_safety_rejections_and_cancellation();
    test_metadata_reconcile_and_state_preservation();
    test_recovery_conflict_path_and_cleanup();
    test_subprocess_fat_crash_recovery(argv[0]);
    test_recovery_required_does_not_overwrite_state();
    test_single_nro_zip_contract();
    test_malformed_zip_corpus();
    return 0;
}

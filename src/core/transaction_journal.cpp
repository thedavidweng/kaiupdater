#include "kaiupdater/transaction_journal.hpp"

#include "kaiupdater/sha256.hpp"

#include <cctype>
#include <cstdlib>

#include "yyjson.h"

namespace kaiupdater {

const char* phase_to_str(JournalPhase p) {
    switch (p) {
    case JournalPhase::Prepared: return "prepared";
    case JournalPhase::Promoting: return "promoting";
    case JournalPhase::Promoted: return "promoted";
    case JournalPhase::Committed: return "committed";
    }
    return "prepared";
}

bool parse_phase_strict(std::string_view s, JournalPhase& out) {
    if (s == "prepared") {
        out = JournalPhase::Prepared;
        return true;
    }
    if (s == "promoting") {
        out = JournalPhase::Promoting;
        return true;
    }
    if (s == "promoted") {
        out = JournalPhase::Promoted;
        return true;
    }
    if (s == "committed") {
        out = JournalPhase::Committed;
        return true;
    }
    return false;
}

bool is_valid_tx_id(std::string_view id) {
    if (id.size() < 8 || id.size() > 64) {
        return false;
    }
    for (const char ch : id) {
        if (!std::isxdigit(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-') {
            return false;
        }
    }
    return true;
}

bool journal_paths_match_tx(const TransactionJournal& j, std::string& out_error) {
    if (j.staged_rel != transaction_stage_rel(j.tx_id)) {
        out_error = "Journal staged_rel does not match tx_id";
        return false;
    }
    const std::string expect_backup = transaction_backup_rel(j.tx_id);
    if (j.original_existed) {
        if (j.backup_rel != expect_backup) {
            out_error = "Journal backup_rel does not match tx_id";
            return false;
        }
    } else if (!j.backup_rel.empty() && j.backup_rel != expect_backup) {
        out_error = "Journal backup_rel does not match tx_id";
        return false;
    }
    return true;
}

bool write_journal(const std::filesystem::path& jpath,
                   const TransactionJournal& j,
                   std::string& out_error,
                   const FsFaultHook& fault_hook) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    if (!doc) {
        out_error = "OOM allocating journal";
        return false;
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_uint(doc, root, "schema_version", j.schema_version);
    yyjson_mut_obj_add_strcpy(doc, root, "tx_id", j.tx_id.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "phase", phase_to_str(j.phase));
    yyjson_mut_obj_add_strcpy(doc, root, "package_id", j.package_id.c_str());
    yyjson_mut_obj_add_uint(doc, root, "github_repo_id", j.github_repo_id);
    yyjson_mut_obj_add_strcpy(doc, root, "nacp_version", j.nacp_version.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "repo", j.repo.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "canonical_target_rel", j.canonical_target_rel.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "staged_rel", j.staged_rel.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "backup_rel", j.backup_rel.c_str());
    yyjson_mut_obj_add_bool(doc, root, "original_existed", j.original_existed);
    yyjson_mut_obj_add_strcpy(doc, root, "original_sha256", j.original_sha256.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "staged_sha256", j.staged_sha256.c_str());
    yyjson_mut_obj_add_uint(doc, root, "staged_size", j.staged_size);
    yyjson_mut_obj_add_uint(doc, root, "release_id", j.release_id);
    yyjson_mut_obj_add_strcpy(doc, root, "release_tag", j.release_tag.c_str());
    yyjson_mut_obj_add_uint(doc, root, "asset_id", j.asset_id);
    yyjson_mut_obj_add_strcpy(doc, root, "asset_name", j.asset_name.c_str());
    yyjson_mut_obj_add_uint(doc, root, "installed_at", j.installed_at);

    std::size_t len = 0;
    char* json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len);
    yyjson_mut_doc_free(doc);
    if (!json) {
        out_error = "Failed serializing journal.json";
        return false;
    }
    const bool ok = write_file_atomic(jpath, std::string_view(json, len), out_error, fault_hook);
    std::free(json);
    return ok;
}

bool read_journal_strict(const std::filesystem::path& jpath,
                         std::string_view self_nro_rel_path,
                         TransactionJournal& out,
                         std::string& out_error) {
    std::string text;
    if (!read_file_bounded(jpath, 256u * 1024u, text, out_error)) {
        return false;
    }

    yyjson_read_err err{};
    yyjson_doc* doc = yyjson_read_opts(text.data(), text.size(), 0, nullptr, &err);
    if (!doc) {
        out_error = std::string("Corrupt journal.json: ") + (err.msg ? err.msg : "parse error");
        return false;
    }

    yyjson_val* root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        out_error = "Corrupt journal.json: root is not an object";
        return false;
    }

    yyjson_val* sv = yyjson_obj_get(root, "schema_version");
    if (!sv || !yyjson_is_uint(sv) || yyjson_get_uint(sv) != kJournalSchemaVersion) {
        yyjson_doc_free(doc);
        out_error = "Unsupported or missing journal schema_version";
        return false;
    }
    out.schema_version = kJournalSchemaVersion;

    auto get_s = [root](const char* k) -> std::string {
        yyjson_val* v = yyjson_obj_get(root, k);
        return (v && yyjson_is_str(v)) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string{};
    };
    auto get_u = [root](const char* k) -> std::uint64_t {
        yyjson_val* v = yyjson_obj_get(root, k);
        return (v && yyjson_is_uint(v)) ? yyjson_get_uint(v) : 0;
    };

    const std::string phase_s = get_s("phase");
    if (!parse_phase_strict(phase_s, out.phase)) {
        yyjson_doc_free(doc);
        out_error = "Unsupported journal phase: " + phase_s;
        return false;
    }

    out.tx_id = get_s("tx_id");
    out.package_id = get_s("package_id");
    out.github_repo_id = get_u("github_repo_id");
    out.nacp_version = get_s("nacp_version");
    out.repo = get_s("repo");
    out.canonical_target_rel = get_s("canonical_target_rel");
    if (out.canonical_target_rel.empty()) out.canonical_target_rel = get_s("target_rel");
    out.staged_rel = get_s("staged_rel");
    out.backup_rel = get_s("backup_rel");
    yyjson_val* orig_v = yyjson_obj_get(root, "original_existed");
    if (!orig_v || !yyjson_is_bool(orig_v)) {
        yyjson_doc_free(doc);
        out_error = "Journal missing boolean original_existed";
        return false;
    }
    out.original_existed = yyjson_get_bool(orig_v);
    out.original_sha256 = get_s("original_sha256");
    out.staged_sha256 = get_s("staged_sha256");
    out.staged_size = get_u("staged_size");
    out.release_id = get_u("release_id");
    out.release_tag = get_s("release_tag");
    out.asset_id = get_u("asset_id");
    out.asset_name = get_s("asset_name");
    out.installed_at = get_u("installed_at");
    yyjson_doc_free(doc);

    if (!is_valid_tx_id(out.tx_id)) {
        out_error = "Journal contains invalid tx_id";
        return false;
    }
    const auto normalized = normalize_sdmc_relative_path(out.canonical_target_rel);
    if (!normalized || *normalized != out.canonical_target_rel ||
        !is_authorized_v1_nro_target(out.canonical_target_rel, self_nro_rel_path)) {
        out_error = "Journal target_rel is unauthorized or protected: " + out.canonical_target_rel;
        return false;
    }
    if (!journal_paths_match_tx(out, out_error)) {
        return false;
    }
    if (!normalize_sha256_hex(out.staged_sha256).has_value()) {
        out_error = "Journal staged_sha256 invalid";
        return false;
    }
    if (out.original_existed && !normalize_sha256_hex(out.original_sha256).has_value()) {
        out_error = "Journal original_sha256 invalid";
        return false;
    }
    return true;
}


bool journal_has_phase(const std::filesystem::path& journal_path,
                       std::string_view self_nro_rel_path,
                       JournalPhase expected) {
    TransactionJournal on_disk;
    std::string read_err;
    return read_journal_strict(journal_path, self_nro_rel_path, on_disk, read_err) &&
           on_disk.phase == expected;
}

bool remove_transaction_artifact(const std::filesystem::path& artifact,
                                 std::string_view label,
                                 std::string& out_error) {
    if (artifact.empty()) {
        return true;
    }
    for (const char* suffix : {".prev", ".tmp", ""}) {
        std::filesystem::path candidate = artifact;
        candidate += suffix;
        std::error_code rm_ec;
        if (!std::filesystem::exists(candidate, rm_ec)) {
            if (rm_ec) {
                out_error = "Failed probing " + std::string(label) + suffix + ": " + rm_ec.message();
                return false;
            }
            continue;
        }
        std::filesystem::remove(candidate, rm_ec);
        if (rm_ec || std::filesystem::exists(candidate)) {
            out_error = "Failed removing " + std::string(label) + suffix +
                        (rm_ec ? (": " + rm_ec.message()) : "");
            return false;
        }
    }
    return true;
}

} // namespace kaiupdater

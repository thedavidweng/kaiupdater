#include "kaiupdater/transaction_journal.hpp"

#include "kaiupdater/json_helpers.hpp"
#include "kaiupdater/sha256.hpp"

#include <cctype>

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
    YyjsonMutDoc doc = YyjsonMutDoc::create();
    if (!doc) {
        out_error = "OOM allocating journal";
        return false;
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    if (!root) {
        out_error = "OOM allocating journal";
        return false;
    }
    yyjson_mut_doc_set_root(doc.get(), root);
    yyjson_mut_obj_add_uint(doc.get(), root, "schema_version", j.schema_version);
    yyjson_mut_obj_add_strcpy(doc.get(), root, "tx_id", j.tx_id.c_str());
    yyjson_mut_obj_add_strcpy(doc.get(), root, "phase", phase_to_str(j.phase));
    yyjson_mut_obj_add_strcpy(doc.get(), root, "package_id", j.package_id.c_str());
    yyjson_mut_obj_add_uint(doc.get(), root, "github_repo_id", j.github_repo_id);
    yyjson_mut_obj_add_strcpy(doc.get(), root, "nacp_version", j.nacp_version.c_str());
    yyjson_mut_obj_add_strcpy(doc.get(), root, "repo", j.repo.c_str());
    yyjson_mut_obj_add_strcpy(doc.get(), root, "canonical_target_rel", j.canonical_target_rel.c_str());
    yyjson_mut_obj_add_strcpy(doc.get(), root, "staged_rel", j.staged_rel.c_str());
    yyjson_mut_obj_add_strcpy(doc.get(), root, "backup_rel", j.backup_rel.c_str());
    yyjson_mut_obj_add_bool(doc.get(), root, "original_existed", j.original_existed);
    yyjson_mut_obj_add_strcpy(doc.get(), root, "original_sha256", j.original_sha256.c_str());
    yyjson_mut_obj_add_strcpy(doc.get(), root, "staged_sha256", j.staged_sha256.c_str());
    yyjson_mut_obj_add_uint(doc.get(), root, "staged_size", j.staged_size);
    yyjson_mut_obj_add_uint(doc.get(), root, "release_id", j.release_id);
    yyjson_mut_obj_add_strcpy(doc.get(), root, "release_tag", j.release_tag.c_str());
    yyjson_mut_obj_add_uint(doc.get(), root, "asset_id", j.asset_id);
    yyjson_mut_obj_add_strcpy(doc.get(), root, "asset_name", j.asset_name.c_str());
    yyjson_mut_obj_add_uint(doc.get(), root, "installed_at", j.installed_at);
    return write_json_doc_atomic(jpath, doc.get(), out_error, fault_hook);
}

bool read_journal_strict(const std::filesystem::path& jpath,
                         std::string_view self_nro_rel_path,
                         TransactionJournal& out,
                         std::string& out_error) {
    YyjsonDoc doc = read_json_file_bounded(jpath, 256u * 1024u, out_error, "journal.json");
    if (!doc) {
        constexpr std::string_view prefix = "Invalid journal.json: ";
        if (out_error.starts_with(prefix)) {
            out_error = "Corrupt journal.json: " + out_error.substr(prefix.size());
        }
        return false;
    }

    yyjson_val* root = doc.root();
    if (!yyjson_is_obj(root)) {
        out_error = "Corrupt journal.json: root is not an object";
        return false;
    }

    yyjson_val* sv = yyjson_obj_get(root, "schema_version");
    if (!sv || !yyjson_is_uint(sv) || yyjson_get_uint(sv) != kJournalSchemaVersion) {
        out_error = "Unsupported or missing journal schema_version";
        return false;
    }
    out.schema_version = kJournalSchemaVersion;

    const std::string phase_s = get_str(root, "phase");
    if (!parse_phase_strict(phase_s, out.phase)) {
        out_error = "Unsupported journal phase: " + phase_s;
        return false;
    }

    out.tx_id = get_str(root, "tx_id");
    out.package_id = get_str(root, "package_id");
    out.github_repo_id = get_u64(root, "github_repo_id");
    out.nacp_version = get_str(root, "nacp_version");
    out.repo = get_str(root, "repo");
    out.canonical_target_rel = get_str(root, "canonical_target_rel");
    if (out.canonical_target_rel.empty()) out.canonical_target_rel = get_str(root, "target_rel");
    out.staged_rel = get_str(root, "staged_rel");
    out.backup_rel = get_str(root, "backup_rel");
    yyjson_val* orig_v = yyjson_obj_get(root, "original_existed");
    if (!orig_v || !yyjson_is_bool(orig_v)) {
        out_error = "Journal missing boolean original_existed";
        return false;
    }
    out.original_existed = yyjson_get_bool(orig_v);
    out.original_sha256 = get_str(root, "original_sha256");
    out.staged_sha256 = get_str(root, "staged_sha256");
    out.staged_size = get_u64(root, "staged_size");
    out.release_id = get_u64(root, "release_id");
    out.release_tag = get_str(root, "release_tag");
    out.asset_id = get_u64(root, "asset_id");
    out.asset_name = get_str(root, "asset_name");
    out.installed_at = get_u64(root, "installed_at");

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

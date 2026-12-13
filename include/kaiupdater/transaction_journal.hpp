#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "kaiupdater/installer.hpp"

namespace kaiupdater {

constexpr std::uint32_t kJournalSchemaVersion = 2;

const char* phase_to_str(JournalPhase phase);
bool parse_phase_strict(std::string_view text, JournalPhase& out);
bool is_valid_tx_id(std::string_view id);
bool journal_paths_match_tx(const TransactionJournal& journal, std::string& out_error);

bool write_journal(const std::filesystem::path& journal_path,
                   const TransactionJournal& journal,
                   std::string& out_error,
                   const FsFaultHook& fault_hook = nullptr);
bool read_journal_strict(const std::filesystem::path& journal_path,
                         std::string_view self_nro_rel_path,
                         TransactionJournal& out,
                         std::string& out_error);
bool journal_has_phase(const std::filesystem::path& journal_path,
                       std::string_view self_nro_rel_path,
                       JournalPhase expected);
bool remove_transaction_artifact(const std::filesystem::path& artifact,
                                 std::string_view label,
                                 std::string& out_error);

} // namespace kaiupdater

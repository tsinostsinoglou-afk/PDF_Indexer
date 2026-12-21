#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace docvault {

std::wstring utf8_to_wide(const std::string& utf8);
std::string wide_to_utf8(const std::wstring& wide);

std::string trim(const std::string& s);
std::string collapse_whitespace(const std::string& s);

// Lowercases Latin & Greek, strips diacritics/tonos, folds final sigma (ς -> σ)
std::string normalize_for_search(const std::string& utf8);

// Converts a free-text user query into a safe SQLite FTS5 query.
// Supports plain space-separated terms (e.g. "2006 plaisio toner") AND optional
// field shortcuts (date:, vendor:, item:, type:, doc:, file:) combined with spaces.
struct ParsedSearchQuery {
    std::string fts_match;              // Strict AND FTS5 MATCH expression
    std::string fts_match_or;           // Fallback OR FTS5 MATCH expression (incl. date terms)
    std::vector<std::string> date_terms;// Explicit date:... terms normalized for SQL LIKE
    std::vector<std::string> highlight_terms; // Plain terms for snippet highlighting & partial scoring
};
ParsedSearchQuery parse_search_query(const std::string& user_query);

// Formats an ISO date ("YYYY-MM-DD") into searchable variants ("YYYY-MM-DD DD/MM/YYYY")
std::string build_searchable_date_text(const std::string& iso_date);

// Extracts a short readable snippet around the first matched term in raw_text
std::string build_match_snippet(const std::string& raw_text, const std::string& user_query, size_t max_chars = 160);

// Computes SHA-256 hex digest of a file using Windows BCrypt
bool compute_file_sha256(const std::wstring& file_path, std::string& out_hex, int64_t& out_size, int64_t& out_mtime);

// Base64 encode raw bytes (used for optional Vision AI extraction)
std::string base64_encode(const std::vector<uint8_t>& data);

// Current local time as "YYYY-MM-DD HH:MM:SS"
std::string current_timestamp_local();

// Read entire file into bytes (supports local & long UNC network paths)
bool read_file_bytes(const std::wstring& path, std::vector<uint8_t>& out);

// Converts UNC (\\server\share\...) and long local paths (>240 chars) into Win32 extended-length
// paths (\\?\UNC\server\share\... or \\?\C:\...) so Win32 APIs work reliably on SMB/network shares.
std::wstring to_win32_long_path(const std::wstring& path);

} // namespace docvault

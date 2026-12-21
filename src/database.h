#pragma once

#include "types.h"

#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace docvault {

class Database {
public:
    Database() = default;
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    bool open(const std::string& utf8_path, std::string& out_error);
    void close();

    // Lookup helpers for "OCR once per file"
    std::optional<DocumentRecord> find_by_path(const std::string& file_path);
    std::optional<DocumentRecord> find_by_hash(const std::string& file_hash);
    std::optional<DocumentRecord> find_by_id(int64_t id);
    std::vector<PageText> get_document_pages(int64_t doc_id);

    // Update file path when an already-indexed PDF is moved/renamed (same SHA-256)
    bool update_file_path(int64_t doc_id, const std::string& new_path, const std::string& new_name, int64_t mtime);

    // Insert or replace full document + page texts + FTS5 index entry
    bool upsert_document(DocumentRecord& doc, const std::vector<PageText>& pages, std::string& out_error);

    // Save manual metadata edits from the UI and refresh FTS5 entry
    bool update_metadata(const DocumentRecord& doc, std::string& out_error);

    // Delete a document from index, or clear the entire indexed document list permanently
    bool delete_document(int64_t doc_id);
    bool clear_all_documents();

    // Fast FTS5 + date range + document type search
    std::vector<DocumentRecord> search(const SearchFilter& filter);

    // Returns a safe, size-bounded preview of matching pages (or opening pages if query is empty)
    std::string build_safe_preview(int64_t doc_id, const std::string& user_query, std::vector<int>& out_matched_pages);

    // Total indexed documents
    int count_documents();

    // Persistent settings
    AppSettings load_settings();
    bool save_settings(const AppSettings& s);

    // Persistent folder paths storage
    std::vector<std::string> load_saved_paths();
    bool add_saved_path(const std::string& path);
    bool clear_saved_paths();

private:
    bool init_schema(std::string& out_error);
    bool refresh_fts_unlocked(const DocumentRecord& doc);
    bool exec_sql_unlocked(const char* sql, std::string& out_error);

    sqlite3* db_ = nullptr;
    std::mutex mu_;
};

} // namespace docvault

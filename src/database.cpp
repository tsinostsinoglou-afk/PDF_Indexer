#include "database.h"
#include "text_utils.h"

#include <winsqlite/winsqlite3.h>

#include <algorithm>
#include <sstream>

namespace docvault {

Database::~Database() {
    close();
}

bool Database::open(const std::string& utf8_path, std::string& out_error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }

    int rc = sqlite3_open_v2(utf8_path.c_str(), &db_,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                             nullptr);
    if (rc != SQLITE_OK) {
        out_error = db_ ? sqlite3_errmsg(db_) : "Failed to open SQLite database";
        if (db_) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    }

    sqlite3_busy_timeout(db_, 5000);
    return init_schema(out_error);
}

void Database::close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool Database::exec_sql_unlocked(const char* sql, std::string& out_error) {
    char* err = nullptr;
    int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        out_error = err ? err : sqlite3_errmsg(db_);
        if (err) sqlite3_free(err);
        return false;
    }
    return true;
}

bool Database::init_schema(std::string& out_error) {
    const char* schema_sql = R"SQL(
        PRAGMA journal_mode = WAL;
        PRAGMA foreign_keys = ON;
        PRAGMA synchronous = NORMAL;

        CREATE TABLE IF NOT EXISTS documents (
            id            INTEGER PRIMARY KEY AUTOINCREMENT,
            file_path     TEXT NOT NULL UNIQUE,
            file_name     TEXT NOT NULL,
            file_hash     TEXT NOT NULL,
            file_size     INTEGER NOT NULL DEFAULT 0,
            modified_time INTEGER NOT NULL DEFAULT 0,
            doc_type      TEXT NOT NULL DEFAULT 'Other',
            issue_date    TEXT NOT NULL DEFAULT '',
            vendor        TEXT NOT NULL DEFAULT '',
            doc_number    TEXT NOT NULL DEFAULT '',
            items         TEXT NOT NULL DEFAULT '',
            notes         TEXT NOT NULL DEFAULT '',
            page_count    INTEGER NOT NULL DEFAULT 0,
            full_text     TEXT NOT NULL DEFAULT '',
            ocr_engine    TEXT NOT NULL DEFAULT '',
            indexed_at    TEXT NOT NULL DEFAULT '',
            user_edited   INTEGER NOT NULL DEFAULT 0
        );

        CREATE INDEX IF NOT EXISTS idx_documents_hash ON documents(file_hash);
        CREATE INDEX IF NOT EXISTS idx_documents_date ON documents(issue_date);
        CREATE INDEX IF NOT EXISTS idx_documents_type ON documents(doc_type);

        CREATE TABLE IF NOT EXISTS document_pages (
            id        INTEGER PRIMARY KEY AUTOINCREMENT,
            doc_id    INTEGER NOT NULL,
            page_num  INTEGER NOT NULL,
            raw_text  TEXT NOT NULL DEFAULT '',
            FOREIGN KEY (doc_id) REFERENCES documents(id) ON DELETE CASCADE
        );
        CREATE INDEX IF NOT EXISTS idx_pages_doc ON document_pages(doc_id);

        CREATE VIRTUAL TABLE IF NOT EXISTS documents_fts USING fts5(
            doc_id UNINDEXED,
            file_name_norm,
            doc_type_norm,
            issue_date_norm,
            vendor_norm,
            doc_number_norm,
            items_norm,
            notes_norm,
            full_text_norm,
            tokenize = 'unicode61'
        );

        CREATE VIRTUAL TABLE IF NOT EXISTS pages_fts USING fts5(
            doc_id UNINDEXED,
            page_num UNINDEXED,
            page_text_norm,
            tokenize = 'unicode61'
        );

        CREATE TABLE IF NOT EXISTS settings (
            key   TEXT PRIMARY KEY,
            value TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS saved_paths (
            id       INTEGER PRIMARY KEY AUTOINCREMENT,
            path     TEXT NOT NULL UNIQUE,
            added_at TEXT NOT NULL DEFAULT ''
        );
    )SQL";

    if (!exec_sql_unlocked(schema_sql, out_error)) return false;

    // Auto-migrate older documents_fts tables that lacked issue_date_norm
    bool has_issue_date_col = false;
    sqlite3_stmt* pst = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA table_info(documents_fts);", -1, &pst, nullptr) == SQLITE_OK) {
        while (sqlite3_step(pst) == SQLITE_ROW) {
            const unsigned char* cname = sqlite3_column_text(pst, 1);
            if (cname && std::string(reinterpret_cast<const char*>(cname)) == "issue_date_norm") {
                has_issue_date_col = true;
                break;
            }
        }
        sqlite3_finalize(pst);
    }

    if (!has_issue_date_col) {
        const char* recreate_fts = R"SQL(
            DROP TABLE IF EXISTS documents_fts;
            CREATE VIRTUAL TABLE documents_fts USING fts5(
                doc_id UNINDEXED,
                file_name_norm,
                doc_type_norm,
                issue_date_norm,
                vendor_norm,
                doc_number_norm,
                items_norm,
                notes_norm,
                full_text_norm,
                tokenize = 'unicode61'
            );
        )SQL";
        if (!exec_sql_unlocked(recreate_fts, out_error)) return false;

        // Repopulate FTS from existing documents
        sqlite3_stmt* q = nullptr;
        const char* sel =
            "SELECT id, file_path, file_name, file_hash, file_size, modified_time, "
            "doc_type, issue_date, vendor, doc_number, items, notes, page_count, "
            "full_text, ocr_engine, indexed_at, user_edited FROM documents;";
        if (sqlite3_prepare_v2(db_, sel, -1, &q, nullptr) == SQLITE_OK) {
            while (sqlite3_step(q) == SQLITE_ROW) {
                DocumentRecord d;
                auto ct = [&](int c) -> std::string {
                    const unsigned char* p = sqlite3_column_text(q, c);
                    return p ? reinterpret_cast<const char*>(p) : std::string();
                };
                d.id = sqlite3_column_int64(q, 0);
                d.file_name = ct(2);
                d.doc_type = ct(6);
                d.issue_date = ct(7);
                d.vendor = ct(8);
                d.doc_number = ct(9);
                d.items = ct(10);
                d.notes = ct(11);
                d.full_text = ct(13);
                refresh_fts_unlocked(d);
            }
            sqlite3_finalize(q);
        }
    }

    // Backfill pages_fts once if document_pages has rows but pages_fts is empty
    int pages_count = 0, pfts_count = 0;
    {
        sqlite3_stmt* s1 = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM document_pages;", -1, &s1, nullptr) == SQLITE_OK) {
            if (sqlite3_step(s1) == SQLITE_ROW) pages_count = sqlite3_column_int(s1, 0);
            sqlite3_finalize(s1);
        }
        sqlite3_stmt* s2 = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM pages_fts;", -1, &s2, nullptr) == SQLITE_OK) {
            if (sqlite3_step(s2) == SQLITE_ROW) pfts_count = sqlite3_column_int(s2, 0);
            sqlite3_finalize(s2);
        }
    }
    if (pages_count > 0 && pfts_count == 0) {
        sqlite3_stmt* q = nullptr;
        sqlite3_stmt* ins = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT doc_id, page_num, raw_text FROM document_pages;", -1, &q, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db_, "INSERT INTO pages_fts(doc_id, page_num, page_text_norm) VALUES(?1,?2,?3);", -1, &ins, nullptr) == SQLITE_OK) {
            while (sqlite3_step(q) == SQLITE_ROW) {
                int64_t did = sqlite3_column_int64(q, 0);
                int pnum = sqlite3_column_int(q, 1);
                const unsigned char* txt = sqlite3_column_text(q, 2);
                std::string norm = normalize_for_search(txt ? reinterpret_cast<const char*>(txt) : "");
                sqlite3_reset(ins);
                sqlite3_bind_int64(ins, 1, did);
                sqlite3_bind_int(ins, 2, pnum);
                sqlite3_bind_text(ins, 3, norm.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(ins);
            }
        }
        if (q) sqlite3_finalize(q);
        if (ins) sqlite3_finalize(ins);
    }

    return true;
}

static std::string col_text(sqlite3_stmt* st, int col) {
    const unsigned char* p = sqlite3_column_text(st, col);
    return p ? reinterpret_cast<const char*>(p) : std::string();
}

static DocumentRecord read_doc_row(sqlite3_stmt* st) {
    DocumentRecord d;
    d.id            = sqlite3_column_int64(st, 0);
    d.file_path     = col_text(st, 1);
    d.file_name     = col_text(st, 2);
    d.file_hash     = col_text(st, 3);
    d.file_size     = sqlite3_column_int64(st, 4);
    d.modified_time = sqlite3_column_int64(st, 5);
    d.doc_type      = col_text(st, 6);
    d.issue_date    = col_text(st, 7);
    d.vendor        = col_text(st, 8);
    d.doc_number    = col_text(st, 9);
    d.items         = col_text(st, 10);
    d.notes         = col_text(st, 11);
    d.page_count    = sqlite3_column_int(st, 12);
    d.full_text     = col_text(st, 13);
    d.ocr_engine    = col_text(st, 14);
    d.indexed_at    = col_text(st, 15);
    d.user_edited   = sqlite3_column_int(st, 16) != 0;
    return d;
}

static const char* kSelectDocCols =
    "SELECT id, file_path, file_name, file_hash, file_size, modified_time, "
    "doc_type, issue_date, vendor, doc_number, items, notes, page_count, "
    "full_text, ocr_engine, indexed_at, user_edited FROM documents ";

std::optional<DocumentRecord> Database::find_by_path(const std::string& file_path) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return std::nullopt;
    std::string sql = std::string(kSelectDocCols) + "WHERE file_path = ?1 LIMIT 1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(st, 1, file_path.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<DocumentRecord> res;
    if (sqlite3_step(st) == SQLITE_ROW) res = read_doc_row(st);
    sqlite3_finalize(st);
    return res;
}

std::optional<DocumentRecord> Database::find_by_hash(const std::string& file_hash) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return std::nullopt;
    std::string sql = std::string(kSelectDocCols) + "WHERE file_hash = ?1 LIMIT 1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(st, 1, file_hash.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<DocumentRecord> res;
    if (sqlite3_step(st) == SQLITE_ROW) res = read_doc_row(st);
    sqlite3_finalize(st);
    return res;
}

std::optional<DocumentRecord> Database::find_by_id(int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return std::nullopt;
    std::string sql = std::string(kSelectDocCols) + "WHERE id = ?1 LIMIT 1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_int64(st, 1, id);
    std::optional<DocumentRecord> res;
    if (sqlite3_step(st) == SQLITE_ROW) res = read_doc_row(st);
    sqlite3_finalize(st);
    return res;
}

bool Database::update_file_path(int64_t doc_id, const std::string& new_path, const std::string& new_name, int64_t mtime) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;
    const char* sql = "UPDATE documents SET file_path = ?1, file_name = ?2, modified_time = ?3 WHERE id = ?4;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, new_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, new_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, mtime);
    sqlite3_bind_int64(st, 4, doc_id);
    bool ok = (sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);

    if (ok) {
        // Also refresh file_name_norm in FTS5
        std::string get_sql = std::string(kSelectDocCols) + "WHERE id = ?1;";
        sqlite3_stmt* gst = nullptr;
        if (sqlite3_prepare_v2(db_, get_sql.c_str(), -1, &gst, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(gst, 1, doc_id);
            if (sqlite3_step(gst) == SQLITE_ROW) {
                DocumentRecord d = read_doc_row(gst);
                refresh_fts_unlocked(d);
            }
            sqlite3_finalize(gst);
        }
    }
    return ok;
}

bool Database::refresh_fts_unlocked(const DocumentRecord& doc) {
    {
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM documents_fts WHERE doc_id = ?1;", -1, &del, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(del, 1, doc.id);
        sqlite3_step(del);
        sqlite3_finalize(del);
    }

    const char* ins_sql =
        "INSERT INTO documents_fts(doc_id, file_name_norm, doc_type_norm, issue_date_norm, "
        "vendor_norm, doc_number_norm, items_norm, notes_norm, full_text_norm) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);";

    sqlite3_stmt* ins = nullptr;
    if (sqlite3_prepare_v2(db_, ins_sql, -1, &ins, nullptr) != SQLITE_OK) return false;

    std::string fn = normalize_for_search(doc.file_name);
    std::string dt = normalize_for_search(doc.doc_type);
    std::string idt = normalize_for_search(build_searchable_date_text(doc.issue_date));
    std::string vn = normalize_for_search(doc.vendor);
    std::string dn = normalize_for_search(doc.doc_number);
    std::string it = normalize_for_search(doc.items);
    std::string nt = normalize_for_search(doc.notes);
    std::string ft = normalize_for_search(doc.full_text);

    sqlite3_bind_int64(ins, 1, doc.id);
    sqlite3_bind_text(ins, 2, fn.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 3, dt.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 4, idt.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 5, vn.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 6, dn.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 7, it.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 8, nt.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 9, ft.c_str(), -1, SQLITE_TRANSIENT);

    bool ok = (sqlite3_step(ins) == SQLITE_DONE);
    sqlite3_finalize(ins);
    return ok;
}

bool Database::upsert_document(DocumentRecord& doc, const std::vector<PageText>& pages, std::string& out_error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) {
        out_error = "Database is not open";
        return false;
    }

    if (!exec_sql_unlocked("BEGIN IMMEDIATE;", out_error)) return false;

    // Check if record already exists by file_path
    int64_t existing_id = 0;
    {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT id FROM documents WHERE file_path = ?1;", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, doc.file_path.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(q) == SQLITE_ROW) {
                existing_id = sqlite3_column_int64(q, 0);
            }
            sqlite3_finalize(q);
        }
    }

    bool ok = false;
    if (existing_id > 0) {
        doc.id = existing_id;
        const char* upd_sql =
            "UPDATE documents SET file_name=?1, file_hash=?2, file_size=?3, modified_time=?4, "
            "doc_type=?5, issue_date=?6, vendor=?7, doc_number=?8, items=?9, notes=?10, "
            "page_count=?11, full_text=?12, ocr_engine=?13, indexed_at=?14, user_edited=?15 "
            "WHERE id=?16;";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, upd_sql, -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, doc.file_name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, doc.file_hash.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, doc.file_size);
            sqlite3_bind_int64(st, 4, doc.modified_time);
            sqlite3_bind_text(st, 5, doc.doc_type.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 6, doc.issue_date.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 7, doc.vendor.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 8, doc.doc_number.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 9, doc.items.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 10, doc.notes.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 11, doc.page_count);
            sqlite3_bind_text(st, 12, doc.full_text.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 13, doc.ocr_engine.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 14, doc.indexed_at.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 15, doc.user_edited ? 1 : 0);
            sqlite3_bind_int64(st, 16, doc.id);
            ok = (sqlite3_step(st) == SQLITE_DONE);
            if (!ok) out_error = sqlite3_errmsg(db_);
            sqlite3_finalize(st);
        } else {
            out_error = sqlite3_errmsg(db_);
        }
    } else {
        const char* ins_sql =
            "INSERT INTO documents(file_path, file_name, file_hash, file_size, modified_time, "
            "doc_type, issue_date, vendor, doc_number, items, notes, page_count, full_text, "
            "ocr_engine, indexed_at, user_edited) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16);";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, ins_sql, -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, doc.file_path.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, doc.file_name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, doc.file_hash.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, doc.file_size);
            sqlite3_bind_int64(st, 5, doc.modified_time);
            sqlite3_bind_text(st, 6, doc.doc_type.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 7, doc.issue_date.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 8, doc.vendor.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 9, doc.doc_number.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 10, doc.items.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 11, doc.notes.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 12, doc.page_count);
            sqlite3_bind_text(st, 13, doc.full_text.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 14, doc.ocr_engine.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 15, doc.indexed_at.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 16, doc.user_edited ? 1 : 0);
            ok = (sqlite3_step(st) == SQLITE_DONE);
            if (ok) doc.id = sqlite3_last_insert_rowid(db_);
            else out_error = sqlite3_errmsg(db_);
            sqlite3_finalize(st);
        } else {
            out_error = sqlite3_errmsg(db_);
        }
    }

    if (ok) {
        // Replace pages & page-level FTS
        sqlite3_stmt* delp = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM document_pages WHERE doc_id = ?1;", -1, &delp, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(delp, 1, doc.id);
            sqlite3_step(delp);
            sqlite3_finalize(delp);
        }
        sqlite3_stmt* delpf = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM pages_fts WHERE doc_id = ?1;", -1, &delpf, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(delpf, 1, doc.id);
            sqlite3_step(delpf);
            sqlite3_finalize(delpf);
        }

        sqlite3_stmt* insp = nullptr;
        sqlite3_stmt* inspf = nullptr;
        if (sqlite3_prepare_v2(db_, "INSERT INTO document_pages(doc_id, page_num, raw_text) VALUES(?1,?2,?3);", -1, &insp, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db_, "INSERT INTO pages_fts(doc_id, page_num, page_text_norm) VALUES(?1,?2,?3);", -1, &inspf, nullptr) == SQLITE_OK) {
            for (const auto& p : pages) {
                sqlite3_reset(insp);
                sqlite3_bind_int64(insp, 1, doc.id);
                sqlite3_bind_int(insp, 2, p.page_num);
                sqlite3_bind_text(insp, 3, p.raw_text.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(insp) != SQLITE_DONE) {
                    ok = false;
                    out_error = sqlite3_errmsg(db_);
                    break;
                }

                std::string pnorm = normalize_for_search(p.raw_text);
                sqlite3_reset(inspf);
                sqlite3_bind_int64(inspf, 1, doc.id);
                sqlite3_bind_int(inspf, 2, p.page_num);
                sqlite3_bind_text(inspf, 3, pnorm.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(inspf);
            }
        }
        if (insp) sqlite3_finalize(insp);
        if (inspf) sqlite3_finalize(inspf);
    }

    if (ok) {
        ok = refresh_fts_unlocked(doc);
        if (!ok) out_error = sqlite3_errmsg(db_);
    }

    std::string dummy;
    if (ok) {
        return exec_sql_unlocked("COMMIT;", out_error);
    } else {
        exec_sql_unlocked("ROLLBACK;", dummy);
        return false;
    }
}

bool Database::update_metadata(const DocumentRecord& doc, std::string& out_error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;
    if (!exec_sql_unlocked("BEGIN IMMEDIATE;", out_error)) return false;

    const char* sql =
        "UPDATE documents SET doc_type=?1, issue_date=?2, vendor=?3, doc_number=?4, "
        "items=?5, notes=?6, user_edited=1 WHERE id=?7;";
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, doc.doc_type.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, doc.issue_date.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, doc.vendor.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, doc.doc_number.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 5, doc.items.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, doc.notes.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 7, doc.id);
        ok = (sqlite3_step(st) == SQLITE_DONE);
        if (!ok) out_error = sqlite3_errmsg(db_);
        sqlite3_finalize(st);
    }

    if (ok) {
        // Reload full row to keep full_text/file_name intact in FTS
        std::string gsql = std::string(kSelectDocCols) + "WHERE id = ?1;";
        sqlite3_stmt* gst = nullptr;
        if (sqlite3_prepare_v2(db_, gsql.c_str(), -1, &gst, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(gst, 1, doc.id);
            if (sqlite3_step(gst) == SQLITE_ROW) {
                DocumentRecord full = read_doc_row(gst);
                ok = refresh_fts_unlocked(full);
            }
            sqlite3_finalize(gst);
        }
    }

    std::string dummy;
    if (ok) return exec_sql_unlocked("COMMIT;", out_error);
    exec_sql_unlocked("ROLLBACK;", dummy);
    return false;
}

bool Database::delete_document(int64_t doc_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;
    std::string dummy;
    exec_sql_unlocked("BEGIN IMMEDIATE;", dummy);

    sqlite3_stmt* st1 = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM documents_fts WHERE doc_id = ?1;", -1, &st1, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st1, 1, doc_id);
        sqlite3_step(st1);
        sqlite3_finalize(st1);
    }
    sqlite3_stmt* st1b = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM pages_fts WHERE doc_id = ?1;", -1, &st1b, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st1b, 1, doc_id);
        sqlite3_step(st1b);
        sqlite3_finalize(st1b);
    }

    sqlite3_stmt* st2 = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db_, "DELETE FROM documents WHERE id = ?1;", -1, &st2, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st2, 1, doc_id);
        ok = (sqlite3_step(st2) == SQLITE_DONE);
        sqlite3_finalize(st2);
    }

    exec_sql_unlocked(ok ? "COMMIT;" : "ROLLBACK;", dummy);
    return ok;
}

std::vector<DocumentRecord> Database::search(const SearchFilter& filter) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<DocumentRecord> results;
    if (!db_) return results;

    ParsedSearchQuery parsed = parse_search_query(filter.query);
    bool has_type = !filter.doc_type.empty() && filter.doc_type != "All";
    bool has_date_from = filter.use_date_filter && !filter.date_from.empty();
    bool has_date_to = filter.use_date_filter && !filter.date_to.empty();

    auto run_query = [&](const std::string& fts_expr, const std::vector<std::string>& date_terms) {
        std::vector<DocumentRecord> rows;
        bool has_fts = !fts_expr.empty();

        std::ostringstream sql;
        // Cap full_text loaded per search row to 16 KB so 1,000-page books stay instant in ListView
        sql << "SELECT d.id, d.file_path, d.file_name, d.file_hash, d.file_size, d.modified_time, "
               "d.doc_type, d.issue_date, d.vendor, d.doc_number, d.items, d.notes, d.page_count, "
               "substr(d.full_text, 1, 16384), d.ocr_engine, d.indexed_at, d.user_edited "
               "FROM documents d ";

        if (has_fts) {
            sql << "INNER JOIN documents_fts f ON f.doc_id = d.id ";
        }

        sql << "WHERE 1=1 ";
        int param_idx = 1;
        int p_query = 0, p_type = 0, p_from = 0, p_to = 0, p_limit = 0;
        std::vector<std::pair<int, std::string>> date_term_params;

        if (has_fts) {
            p_query = param_idx++;
            sql << "AND documents_fts MATCH ?" << p_query << " ";
        }
        for (const auto& dt : date_terms) {
            int p_dt = param_idx++;
            date_term_params.emplace_back(p_dt, "%" + dt + "%");
            sql << "AND (d.issue_date LIKE ?" << p_dt << " OR d.full_text LIKE ?" << p_dt << ") ";
        }
        if (has_type) {
            p_type = param_idx++;
            sql << "AND d.doc_type = ?" << p_type << " ";
        }
        if (has_date_from) {
            p_from = param_idx++;
            sql << "AND d.issue_date <> '' AND d.issue_date >= ?" << p_from << " ";
        }
        if (has_date_to) {
            p_to = param_idx++;
            sql << "AND d.issue_date <> '' AND d.issue_date <= ?" << p_to << " ";
        }

        if (has_fts) {
            // Columns: doc_id(unindexed), file_name, doc_type, issue_date, vendor, doc_number, items, notes, full_text
            sql << "ORDER BY bm25(documents_fts, 0.0, 2.0, 1.5, 4.0, 4.0, 4.0, 6.0, 3.0, 1.0), d.issue_date DESC ";
        } else {
            sql << "ORDER BY d.issue_date DESC, d.indexed_at DESC ";
        }

        p_limit = param_idx++;
        sql << "LIMIT ?" << p_limit << ";";

        sqlite3_stmt* st = nullptr;
        std::string sql_str = sql.str();
        if (sqlite3_prepare_v2(db_, sql_str.c_str(), -1, &st, nullptr) != SQLITE_OK) {
            return rows;
        }

        if (p_query) sqlite3_bind_text(st, p_query, fts_expr.c_str(), -1, SQLITE_TRANSIENT);
        for (const auto& dp : date_term_params) {
            sqlite3_bind_text(st, dp.first, dp.second.c_str(), -1, SQLITE_TRANSIENT);
        }
        if (p_type)  sqlite3_bind_text(st, p_type, filter.doc_type.c_str(), -1, SQLITE_TRANSIENT);
        if (p_from)  sqlite3_bind_text(st, p_from, filter.date_from.c_str(), -1, SQLITE_TRANSIENT);
        if (p_to)    sqlite3_bind_text(st, p_to, filter.date_to.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, p_limit, filter.limit > 0 ? filter.limit : 500);

        bool has_any_query = has_fts || !date_terms.empty();
        while (sqlite3_step(st) == SQLITE_ROW) {
            DocumentRecord d = read_doc_row(st);
            if (has_any_query) {
                std::string combined = d.items;
                if (!d.notes.empty()) combined += "\n" + d.notes;
                if (!d.full_text.empty()) combined += "\n" + d.full_text;
                d.match_snippet = build_match_snippet(combined, filter.query, 150);
            } else if (!d.items.empty()) {
                d.match_snippet = build_match_snippet(d.items, "", 150);
            } else {
                d.match_snippet = build_match_snippet(d.full_text, "", 150);
            }
            rows.push_back(std::move(d));
        }
        sqlite3_finalize(st);
        return rows;
    };

    // Tier 1: Exact combined match (all terms must match)
    results = run_query(parsed.fts_match, parsed.date_terms);

    // Tier 2: If strict AND returned nothing and multiple terms were provided,
    // fall back to OR so any found keyword wins over missing/unmatched keywords,
    // ranked by number of matched terms descending.
    if (results.empty() && !parsed.fts_match_or.empty() && parsed.highlight_terms.size() > 1) {
        results = run_query(parsed.fts_match_or, {});

        std::vector<std::string> norm_terms;
        for (const auto& t : parsed.highlight_terms) {
            std::string nt = normalize_for_search(t);
            if (!nt.empty()) norm_terms.push_back(std::move(nt));
        }

        auto count_hits = [&](const DocumentRecord& d) {
            std::string hay = normalize_for_search(
                d.file_name + " " + d.doc_type + " " + build_searchable_date_text(d.issue_date) + " " +
                d.vendor + " " + d.doc_number + " " + d.items + " " + d.notes + " " + d.full_text);
            int hits = 0;
            for (const auto& nt : norm_terms) {
                if (hay.find(nt) != std::string::npos) ++hits;
            }
            return hits;
        };

        std::vector<std::pair<int, DocumentRecord>> scored;
        scored.reserve(results.size());
        for (auto& d : results) {
            int h = count_hits(d);
            scored.emplace_back(h, std::move(d));
        }
        std::stable_sort(scored.begin(), scored.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        results.clear();
        for (auto& p : scored) results.push_back(std::move(p.second));
    }

    // Populate matching page numbers (and best page snippet) for multi-page documents when searching
    if (!parsed.highlight_terms.empty() && !results.empty()) {
        // Build a simple OR FTS query across highlight_terms for page_text_norm
        std::wstring page_fts_w;
        for (size_t i = 0; i < parsed.highlight_terms.size(); ++i) {
            std::string nt = normalize_for_search(parsed.highlight_terms[i]);
            if (nt.empty()) continue;
            if (!page_fts_w.empty()) page_fts_w += L" OR ";
            page_fts_w += L"\"";
            for (wchar_t c : utf8_to_wide(nt)) {
                if (c == L'"') page_fts_w += L"\"\"";
                else page_fts_w.push_back(c);
            }
            page_fts_w += L"\"*";
        }
        std::string page_fts = wide_to_utf8(page_fts_w);

        if (!page_fts.empty()) {
            sqlite3_stmt* pst = nullptr;
            sqlite3_stmt* txt_st = nullptr;
            const char* p_sql = "SELECT page_num FROM pages_fts WHERE doc_id = ?1 AND page_text_norm MATCH ?2 ORDER BY page_num ASC LIMIT 25;";
            const char* t_sql = "SELECT raw_text FROM document_pages WHERE doc_id = ?1 AND page_num = ?2 LIMIT 1;";
            if (sqlite3_prepare_v2(db_, p_sql, -1, &pst, nullptr) == SQLITE_OK &&
                sqlite3_prepare_v2(db_, t_sql, -1, &txt_st, nullptr) == SQLITE_OK) {
                for (auto& d : results) {
                    if (d.page_count <= 1) continue;
                    sqlite3_reset(pst);
                    sqlite3_bind_int64(pst, 1, d.id);
                    sqlite3_bind_text(pst, 2, page_fts.c_str(), -1, SQLITE_TRANSIENT);
                    std::vector<int> matched;
                    while (sqlite3_step(pst) == SQLITE_ROW) {
                        matched.push_back(sqlite3_column_int(pst, 0));
                    }
                    if (!matched.empty()) {
                        d.match_page = matched[0];
                        std::ostringstream ps;
                        ps << "p.";
                        size_t show = (std::min<size_t>)(matched.size(), 3);
                        for (size_t i = 0; i < show; ++i) {
                            if (i > 0) ps << ",";
                            ps << matched[i];
                        }
                        if (matched.size() > 3) ps << "+";
                        d.matched_pages_summary = ps.str();

                        // Grab snippet directly from the first matched page (vital for 1,000-page books!)
                        sqlite3_reset(txt_st);
                        sqlite3_bind_int64(txt_st, 1, d.id);
                        sqlite3_bind_int(txt_st, 2, matched[0]);
                        if (sqlite3_step(txt_st) == SQLITE_ROW) {
                            std::string ptxt = col_text(txt_st, 0);
                            if (!ptxt.empty()) {
                                d.match_snippet = "[p." + std::to_string(matched[0]) + "] " +
                                                  build_match_snippet(ptxt, filter.query, 140);
                            }
                        }
                    }
                }
            }
            if (pst) sqlite3_finalize(pst);
            if (txt_st) sqlite3_finalize(txt_st);
        }
    }

    return results;
}

std::string Database::build_safe_preview(int64_t doc_id, const std::string& user_query, std::vector<int>& out_matched_pages) {
    std::lock_guard<std::mutex> lock(mu_);
    out_matched_pages.clear();
    if (!db_) return {};

    constexpr size_t kMaxPreviewBytes = 48 * 1024; // Keeps Win32 EDIT responsive even on 2,000-page books

    int total_pages = 0;
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT page_count FROM documents WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, doc_id);
            if (sqlite3_step(st) == SQLITE_ROW) total_pages = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
    }

    ParsedSearchQuery parsed = parse_search_query(user_query);
    if (!parsed.highlight_terms.empty() && total_pages > 1) {
        std::wstring page_fts_w;
        for (const auto& t : parsed.highlight_terms) {
            std::string nt = normalize_for_search(t);
            if (nt.empty()) continue;
            if (!page_fts_w.empty()) page_fts_w += L" OR ";
            page_fts_w += L"\"";
            for (wchar_t c : utf8_to_wide(nt)) {
                if (c == L'"') page_fts_w += L"\"\"";
                else page_fts_w.push_back(c);
            }
            page_fts_w += L"\"*";
        }
        std::string page_fts = wide_to_utf8(page_fts_w);

        if (!page_fts.empty()) {
            sqlite3_stmt* pst = nullptr;
            if (sqlite3_prepare_v2(db_, "SELECT page_num FROM pages_fts WHERE doc_id = ?1 AND page_text_norm MATCH ?2 ORDER BY page_num ASC LIMIT 100;", -1, &pst, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(pst, 1, doc_id);
                sqlite3_bind_text(pst, 2, page_fts.c_str(), -1, SQLITE_TRANSIENT);
                while (sqlite3_step(pst) == SQLITE_ROW) {
                    out_matched_pages.push_back(sqlite3_column_int(pst, 0));
                }
                sqlite3_finalize(pst);
            }
        }
    }

    std::ostringstream out;
    if (!out_matched_pages.empty()) {
        out << "=== Matched " << out_matched_pages.size()
            << (out_matched_pages.size() >= 100 ? "+" : "") << " page(s): ";
        size_t list_n = (std::min<size_t>)(out_matched_pages.size(), 20);
        for (size_t i = 0; i < list_n; ++i) {
            if (i > 0) out << ", ";
            out << out_matched_pages[i];
        }
        if (out_matched_pages.size() > 20) out << ", ...";
        out << " ===\n\n";

        sqlite3_stmt* tst = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT raw_text FROM document_pages WHERE doc_id = ?1 AND page_num = ?2 LIMIT 1;", -1, &tst, nullptr) == SQLITE_OK) {
            size_t shown = 0;
            for (int pnum : out_matched_pages) {
                if (out.str().size() >= kMaxPreviewBytes || shown >= 12) {
                    out << "\n[... Showing first " << shown << " matching page(s) out of "
                        << out_matched_pages.size() << ". Refine search to narrow further. ...]";
                    break;
                }
                sqlite3_reset(tst);
                sqlite3_bind_int64(tst, 1, doc_id);
                sqlite3_bind_int(tst, 2, pnum);
                if (sqlite3_step(tst) == SQLITE_ROW) {
                    std::string ptxt = col_text(tst, 0);
                    out << "--- Page " << pnum << " / " << total_pages << " ---\n";
                    if (ptxt.size() > 8000) {
                        out << ptxt.substr(0, 8000) << "\n[... page truncated ...]\n\n";
                    } else {
                        out << ptxt << "\n\n";
                    }
                    ++shown;
                }
            }
            sqlite3_finalize(tst);
        }
        return out.str();
    }

    // No query (or single-page doc): stream opening pages up to kMaxPreviewBytes
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT page_num, raw_text FROM document_pages WHERE doc_id = ?1 ORDER BY page_num ASC;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, doc_id);
        int shown = 0;
        bool truncated = false;
        while (sqlite3_step(st) == SQLITE_ROW) {
            int pnum = sqlite3_column_int(st, 0);
            std::string ptxt = col_text(st, 1);
            if (shown > 0 && out.str().size() + ptxt.size() > kMaxPreviewBytes) {
                truncated = true;
                break;
            }
            if (total_pages > 1) out << "--- Page " << pnum << " / " << total_pages << " ---\n";
            if (ptxt.size() > kMaxPreviewBytes) {
                out << ptxt.substr(0, kMaxPreviewBytes) << "\n";
                truncated = true;
                ++shown;
                break;
            }
            out << ptxt << "\n\n";
            ++shown;
        }
        sqlite3_finalize(st);

        if (truncated) {
            out << "[Showing first " << shown << " of " << total_pages
                << " pages. Type a keyword in Search to jump directly to matching pages.]";
        }
        if (shown > 0) return out.str();
    }

    // Fallback to documents.full_text if document_pages was empty
    sqlite3_stmt* fb = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT substr(full_text, 1, 49152) FROM documents WHERE id = ?1;", -1, &fb, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(fb, 1, doc_id);
        std::string text;
        if (sqlite3_step(fb) == SQLITE_ROW) text = col_text(fb, 0);
        sqlite3_finalize(fb);
        return text;
    }
    return {};
}

int Database::count_documents() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return 0;
    sqlite3_stmt* st = nullptr;
    int count = 0;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM documents;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    return count;
}

AppSettings Database::load_settings() {
    std::lock_guard<std::mutex> lock(mu_);
    AppSettings s;
    if (!db_) return s;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT key, value FROM settings;", -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            std::string k = col_text(st, 0);
            std::string v = col_text(st, 1);
            if (k == "watch_folder") s.watch_folder = v;
            else if (k == "ocr_engine") s.ocr_engine = ocr_engine_from_string(v);
            else if (k == "tesseract_path" && !v.empty()) s.tesseract_path = v;
            else if (k == "tesseract_langs" && !v.empty()) s.tesseract_langs = v;
            else if (k == "paddle_python_path") s.paddle_python_path = v;
            else if (k == "paddle_ocr_dir") s.paddle_ocr_dir = v;
            else if (k == "paddle_lang" && !v.empty()) s.paddle_lang = v;
            else if (k == "paddle_device" && !v.empty()) s.paddle_device = v;
            else if (k == "paddle_fast_mode") s.paddle_fast_mode = (v == "1");
            else if (k == "paddle_auto_rotate") s.paddle_auto_rotate = (v == "1");
            else if (k == "ocr_preprocess_scans") s.ocr_preprocess_scans = (v == "1");
            else if (k == "render_dpi") {
                try { int d = std::stoi(v); if (d >= 100 && d <= 400) s.render_dpi = d; } catch (...) {}
            }
            else if (k == "ocr_threads") {
                try { int t = std::stoi(v); if (t >= 0 && t <= 12) s.ocr_threads = t; } catch (...) {}
            }
            else if (k == "max_pages_per_pdf") {
                try { int m = std::stoi(v); if (m >= 0 && m <= 50000) s.max_pages_per_pdf = m; } catch (...) {}
            }
            else if (k == "skip_over_max_pages") s.skip_over_max_pages = (v == "1");
            else if (k == "prefer_embedded_text") s.prefer_embedded_text = (v == "1");
            else if (k == "include_subfolders") s.include_subfolders = (v == "1");
            else if (k == "ai_provider") s.ai_provider = ai_provider_from_string(v);
            else if (k == "ai_api_key") s.ai_api_key = v;
            else if (k == "ai_model" && !v.empty()) s.ai_model = v;
            else if (k == "ai_send_first_page_image") s.ai_send_first_page_image = (v == "1");
        }
        sqlite3_finalize(st);
    }
    return s;
}

bool Database::save_settings(const AppSettings& s) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;
    std::string dummy;
    exec_sql_unlocked("BEGIN IMMEDIATE;", dummy);

    const std::pair<const char*, std::string> kvs[] = {
        {"watch_folder", s.watch_folder},
        {"ocr_engine", ocr_engine_to_string(s.ocr_engine)},
        {"tesseract_path", s.tesseract_path},
        {"tesseract_langs", s.tesseract_langs},
        {"paddle_python_path", s.paddle_python_path},
        {"paddle_ocr_dir", s.paddle_ocr_dir},
        {"paddle_lang", s.paddle_lang},
        {"paddle_device", s.paddle_device},
        {"paddle_fast_mode", s.paddle_fast_mode ? "1" : "0"},
        {"paddle_auto_rotate", s.paddle_auto_rotate ? "1" : "0"},
        {"ocr_preprocess_scans", s.ocr_preprocess_scans ? "1" : "0"},
        {"render_dpi", std::to_string(s.render_dpi)},
        {"ocr_threads", std::to_string(s.ocr_threads)},
        {"max_pages_per_pdf", std::to_string(s.max_pages_per_pdf)},
        {"skip_over_max_pages", s.skip_over_max_pages ? "1" : "0"},
        {"prefer_embedded_text", s.prefer_embedded_text ? "1" : "0"},
        {"include_subfolders", s.include_subfolders ? "1" : "0"},
        {"ai_provider", ai_provider_to_string(s.ai_provider)},
        {"ai_api_key", s.ai_api_key},
        {"ai_model", s.ai_model},
        {"ai_send_first_page_image", s.ai_send_first_page_image ? "1" : "0"},
    };

    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO settings(key, value) VALUES(?1, ?2);", -1, &st, nullptr) == SQLITE_OK) {
        ok = true;
        for (const auto& kv : kvs) {
            sqlite3_reset(st);
            sqlite3_bind_text(st, 1, kv.first, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, kv.second.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_DONE) {
                ok = false;
                break;
            }
        }
        sqlite3_finalize(st);
    }

    exec_sql_unlocked(ok ? "COMMIT;" : "ROLLBACK;", dummy);
    return ok;
}

std::vector<std::string> Database::load_saved_paths() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> paths;
    if (!db_) return paths;

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT path FROM saved_paths ORDER BY id ASC;", -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            std::string p = trim(col_text(st, 0));
            if (!p.empty()) paths.push_back(std::move(p));
        }
        sqlite3_finalize(st);
    }

    // Backfill from legacy single watch_folder if saved_paths is empty
    if (paths.empty()) {
        sqlite3_stmt* wst = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT value FROM settings WHERE key = 'watch_folder';", -1, &wst, nullptr) == SQLITE_OK) {
            if (sqlite3_step(wst) == SQLITE_ROW) {
                std::string legacy = trim(col_text(wst, 0));
                if (!legacy.empty()) {
                    paths.push_back(legacy);
                    sqlite3_stmt* ins = nullptr;
                    if (sqlite3_prepare_v2(db_, "INSERT OR IGNORE INTO saved_paths(path, added_at) VALUES(?1, ?2);", -1, &ins, nullptr) == SQLITE_OK) {
                        std::string ts = current_timestamp_local();
                        sqlite3_bind_text(ins, 1, legacy.c_str(), -1, SQLITE_TRANSIENT);
                        sqlite3_bind_text(ins, 2, ts.c_str(), -1, SQLITE_TRANSIENT);
                        sqlite3_step(ins);
                        sqlite3_finalize(ins);
                    }
                }
            }
            sqlite3_finalize(wst);
        }
    }

    return paths;
}

bool Database::add_saved_path(const std::string& path) {
    std::string cleaned = trim(path);
    if (cleaned.empty()) return false;

    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "INSERT OR IGNORE INTO saved_paths(path, added_at) VALUES(?1, ?2);", -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }
    std::string ts = current_timestamp_local();
    sqlite3_bind_text(st, 1, cleaned.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, ts.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    return ok;
}

bool Database::clear_saved_paths() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;

    std::string dummy;
    exec_sql_unlocked("BEGIN IMMEDIATE;", dummy);

    bool ok1 = exec_sql_unlocked("DELETE FROM saved_paths;", dummy);
    bool ok2 = exec_sql_unlocked("DELETE FROM settings WHERE key = 'watch_folder';", dummy);

    bool ok = ok1 && ok2;
    exec_sql_unlocked(ok ? "COMMIT;" : "ROLLBACK;", dummy);
    return ok;
}

bool Database::clear_all_documents() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!db_) return false;

    std::string dummy;
    exec_sql_unlocked("BEGIN IMMEDIATE;", dummy);

    bool ok1 = exec_sql_unlocked("DELETE FROM documents_fts;", dummy);
    bool ok2 = exec_sql_unlocked("DELETE FROM pages_fts;", dummy);
    bool ok3 = exec_sql_unlocked("DELETE FROM document_pages;", dummy);
    bool ok4 = exec_sql_unlocked("DELETE FROM documents;", dummy);

    bool ok = ok1 && ok2 && ok3 && ok4;
    exec_sql_unlocked(ok ? "COMMIT;" : "ROLLBACK;", dummy);
    return ok;
}

std::vector<PageText> Database::get_document_pages(int64_t doc_id) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<PageText> pages;
    if (!db_) return pages;

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT page_num, raw_text FROM document_pages WHERE doc_id = ?1 ORDER BY page_num ASC;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, doc_id);
        while (sqlite3_step(st) == SQLITE_ROW) {
            PageText p;
            p.page_num = sqlite3_column_int(st, 0);
            p.raw_text = col_text(st, 1);
            pages.push_back(std::move(p));
        }
        sqlite3_finalize(st);
    }
    return pages;
}

} // namespace docvault

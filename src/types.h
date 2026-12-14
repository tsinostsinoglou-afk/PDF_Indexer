#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace docvault {

struct PageText {
    int page_num = 1;           // 1-based page number
    std::string raw_text;       // Original UTF-8 OCR text
};

struct DocumentRecord {
    int64_t id = 0;
    std::string file_path;      // Full UTF-8 path
    std::string file_name;      // Basename UTF-8
    std::string file_hash;      // SHA-256 hex
    int64_t file_size = 0;
    int64_t modified_time = 0;  // Unix timestamp seconds

    std::string doc_type;       // "Invoice", "GRN", "Tech Visit", "Other"
    std::string issue_date;     // "YYYY-MM-DD" or empty
    std::string vendor;
    std::string doc_number;
    std::string items;          // Extracted item lines / keywords
    std::string notes;          // Summary / handwritten notes / user tags

    int page_count = 0;
    std::string full_text;      // Combined OCR text across pages
    std::string ocr_engine;     // e.g. "tesseract:ell+eng" or "tesseract+gemini"
    std::string indexed_at;     // "YYYY-MM-DD HH:MM:SS"
    bool user_edited = false;   // Preserve manual edits on re-scan

    // Transient search result fields (not stored as columns)
    std::string match_snippet;
    std::string matched_pages_summary; // e.g. "p. 42, 318 (+5)" for multi-page PDFs
    int match_page = 0;
};

struct SearchFilter {
    std::string query;          // Free-text query (items, vendor, doc#, any text)
    std::string doc_type;       // Empty or "All" means no filter
    bool use_date_filter = false;
    std::string date_from;      // "YYYY-MM-DD"
    std::string date_to;        // "YYYY-MM-DD"
    int limit = 500;
};

enum class AiProvider {
    None = 0,
    Gemini = 1,
    OpenAI = 2
};

struct AppSettings {
    std::string watch_folder;
    std::string tesseract_path = R"(C:\Program Files\Tesseract-OCR\tesseract.exe)";
    std::string tesseract_langs = "ell+eng";
    int render_dpi = 220;
    int ocr_threads = 0;             // 0 = Auto (2..6 parallel Tesseract workers)
    int max_pages_per_pdf = 0;       // 0 = No limit (index all pages)
    bool skip_over_max_pages = false;// If true & max_pages > 0, skip large PDFs instead of capping
    bool prefer_embedded_text = true;// Extract digital PDF text first via PDFium (instant)
    bool include_subfolders = true;

    AiProvider ai_provider = AiProvider::None;
    std::string ai_api_key;
    std::string ai_model = "gemini-2.5-flash";
    bool ai_send_first_page_image = true; // Helps read handwritten technician notes
};

struct IndexProgress {
    int current_file = 0;
    int total_files = 0;
    int current_page = 0;
    int total_pages = 0;
    int newly_indexed = 0;
    int skipped = 0;
    int errors = 0;
    std::string current_file_name;
    std::string status_message;
    bool finished = false;
    bool cancelled = false;
};

inline const char* ai_provider_to_string(AiProvider p) {
    switch (p) {
        case AiProvider::Gemini: return "gemini";
        case AiProvider::OpenAI: return "openai";
        default: return "none";
    }
}

inline AiProvider ai_provider_from_string(const std::string& s) {
    if (s == "gemini") return AiProvider::Gemini;
    if (s == "openai") return AiProvider::OpenAI;
    return AiProvider::None;
}

} // namespace docvault

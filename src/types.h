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

enum class OcrEngine {
    Tesseract = 0,
    PaddleOCR = 1,
    WindowsOcr = 2,
    HybridBest = 3
};

enum class AiProvider {
    None = 0,
    Gemini = 1,
    OpenAI = 2
};

struct AppSettings {
    std::string watch_folder;
    OcrEngine ocr_engine = OcrEngine::Tesseract;
    std::string tesseract_path = R"(C:\Program Files\Tesseract-OCR\tesseract.exe)";
    std::string tesseract_langs = "ell+eng";

    // PaddleOCR (PP-OCRv5) settings
    std::string paddle_python_path;     // Auto-detected (.venv-paddle or Python 3.12)
    std::string paddle_ocr_dir;         // Auto-detected (PaddleOCR-main)
    std::string paddle_lang = "el";     // "el" recognizes Greek + English + digits + EUR
    std::string paddle_device = "auto"; // "auto", "cpu", "gpu:0"
    bool paddle_fast_mode = true;       // true = PP-OCRv5_mobile_det, false = PP-OCRv5_server_det
    bool paddle_auto_rotate = false;    // true = auto-rotate upside-down/rotated scans
    bool ocr_preprocess_scans = true;   // true = auto-deskew & clean crooked/noisy scans before OCR

    int render_dpi = 220;
    int ocr_threads = 0;             // 0 = Auto (2..6 parallel Tesseract workers / CPU threads)
    int max_pages_per_pdf = 0;       // 0 = No limit (index all pages)
    bool skip_over_max_pages = false;// If true & max_pages > 0, skip large PDFs instead of capping
    bool prefer_embedded_text = true;// Extract digital PDF text first via PDFium (instant)
    bool include_subfolders = true;

    AiProvider ai_provider = AiProvider::None;
    std::string ai_api_key;
    std::string ai_model = "gemini-2.5-flash";
    bool ai_send_first_page_image = true; // Helps read handwritten technician notes
};

enum class ScanMode {
    NewOnly = 0,    // Skip already-indexed unchanged files (default)
    UpgradeOcr = 1, // Re-OCR previously scanned files that used a different engine (preserves manual edits)
    ForceAll = 2    // Force fresh OCR on all PDFs (preserves manual edits)
};

struct IndexProgress {
    int current_file = 0;
    int total_files = 0;
    int current_page = 0;
    int total_pages = 0;
    int newly_indexed = 0;
    int upgraded = 0;
    int skipped = 0;
    int errors = 0;
    int pages_done_total = 0;
    double pages_per_sec = 0.0;
    int eta_seconds = -1;
    bool doc_completed = false;
    std::string current_file_name;
    std::string status_message;
    bool finished = false;
    bool cancelled = false;
};

inline const char* ocr_engine_to_string(OcrEngine e) {
    switch (e) {
        case OcrEngine::PaddleOCR:  return "paddleocr";
        case OcrEngine::WindowsOcr: return "winocr";
        case OcrEngine::HybridBest: return "hybrid";
        default:                    return "tesseract";
    }
}

inline OcrEngine ocr_engine_from_string(const std::string& s) {
    if (s == "paddleocr") return OcrEngine::PaddleOCR;
    if (s == "winocr")    return OcrEngine::WindowsOcr;
    if (s == "hybrid")    return OcrEngine::HybridBest;
    return OcrEngine::Tesseract;
}

inline const wchar_t* ocr_engine_display_name(OcrEngine e) {
    switch (e) {
        case OcrEngine::PaddleOCR:  return L"PaddleOCR (PP-OCRv5 Neural GPU/CPU)";
        case OcrEngine::WindowsOcr: return L"Windows Built-in OCR (Native OS)";
        case OcrEngine::HybridBest: return L"Hybrid Best-of-Both (PaddleOCR + Tesseract)";
        default:                    return L"Tesseract OCR (Word-Level Greek TSV)";
    }
}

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

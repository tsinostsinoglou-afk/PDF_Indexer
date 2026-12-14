#pragma once

#include "types.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace docvault {

struct OcrResult {
    bool success = false;
    bool skipped_too_large = false;
    std::string error;
    int page_count = 0;          // Total pages in the PDF
    int indexed_pages = 0;       // Pages actually extracted/OCRd
    int embedded_text_pages = 0; // Pages extracted instantly without OCR
    int ocr_pages = 0;           // Pages processed with Tesseract OCR
    std::string engine_used;
    std::vector<PageText> pages;
    std::string combined_text;
    std::vector<uint8_t> first_page_png; // Populated if keep_first_page_png is true
};

using PageProgressCallback = std::function<void(int current_page, int total_pages, const std::string& stage)>;

// Hybrid extractor:
// 1) Extracts embedded selectable text instantaneously via Google PDFium (if enabled).
// 2) Renders any scanned/image-only pages via Windows.Data.Pdf and runs multi-core parallel Tesseract OCR.
OcrResult ocr_pdf_file(
    const std::wstring& pdf_path,
    const AppSettings& settings,
    bool keep_first_page_png,
    const std::atomic<bool>& cancel_flag,
    const PageProgressCallback& on_page_progress);

// Checks if Tesseract executable exists and is runnable
bool verify_tesseract_path(const std::string& tesseract_path);

} // namespace docvault

#pragma once

#include "types.h"

#include <atomic>
#include <functional>
#include <mutex>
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
    int ocr_pages = 0;           // Pages processed with OCR (Tesseract or PaddleOCR)
    std::string engine_used;
    std::vector<PageText> pages;
    std::string combined_text;
    std::vector<uint8_t> first_page_png; // Populated if keep_first_page_png is true
};

using PageProgressCallback = std::function<void(int current_page, int total_pages, const std::string& stage)>;

// Hybrid extractor:
// 1) Extracts embedded selectable text instantaneously via Google PDFium (if enabled).
// 2) Renders any scanned/image-only pages via Windows.Data.Pdf and runs either:
//    - Persistent PaddleOCR (PP-OCRv5) worker (GPU/CPU, faster & higher accuracy), or
//    - Multi-core parallel Tesseract OCR.
OcrResult ocr_pdf_file(
    const std::wstring& pdf_path,
    const AppSettings& settings,
    bool keep_first_page_png,
    const std::atomic<bool>& cancel_flag,
    const PageProgressCallback& on_page_progress);

// Checks if Tesseract executable exists and is runnable
bool verify_tesseract_path(const std::string& tesseract_path);

// Auto-detection & verification helpers for PaddleOCR (PP-OCRv5)
std::string detect_default_paddle_python();
std::string detect_default_paddle_dir();
std::string find_paddle_worker_script();
bool verify_paddle_setup(const AppSettings& settings, std::string& out_error);

// Windows Built-in OCR (WinRT Windows.Media.Ocr) helpers
std::string list_windows_ocr_languages();
bool verify_windows_ocr(const std::string& preferred_lang, std::string& out_error);

// Cleanly terminates any running persistent PaddleOCR worker process
void shutdown_paddle_worker();

// Shared PDFium initialization & mutex (for native C++ PDF tools)
void ensure_pdfium_ready();
std::mutex& pdfium_global_mutex();

// Normalized OCR text box (coordinates 0..1 from top-left of image)
struct OcrTextBox {
    std::string text;
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    double score = 0.0;
};

// Runs persistent PaddleOCR on an image to get word/line bounding boxes & detected clockwise rotation (0/90/180/270)
bool paddle_ocr_image_boxes(
    const AppSettings& settings,
    const std::wstring& image_path,
    bool detect_rotation,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    int& out_rotated_deg,
    std::string& out_error);

// Runs Tesseract OCR with TSV output to obtain exact per-word bounding boxes (great for Greek alignment)
bool tesseract_ocr_image_boxes(
    const AppSettings& settings,
    const std::wstring& image_path,
    int img_w,
    int img_h,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    std::string& out_error);

// Runs Windows Built-in OCR (Windows.Media.Ocr) to obtain native word-level bounding boxes
bool windows_ocr_image_boxes(
    const AppSettings& settings,
    const std::wstring& image_path,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    std::string& out_error);

// Unified dispatcher supporting all 4 OCR methods (Tesseract, PaddleOCR, WindowsOcr, HybridBest)
bool ocr_image_boxes_with_engine(
    OcrEngine engine,
    const AppSettings& settings,
    const std::wstring& image_path,
    int img_w,
    int img_h,
    bool detect_rotation,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    int& out_rotated_deg,
    std::string& out_engine_label,
    std::string& out_error);

} // namespace docvault

#pragma once

#include "types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace docvault {

// 1. Make Searchable PDF: embeds an invisible Unicode (Greek+English) OCR text layer
//    directly inside scanned PDF pages so Adobe/Edge/Chrome can select & Ctrl+F text.
bool make_searchable_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    int& out_pages_ocrd,
    std::string& out_error);

// 2. Auto-Rotate & Permanently Fix PDF: detects 90/180/270-degree rotated pages and saves upright.
bool auto_rotate_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    int& out_pages_rotated,
    std::string& out_error);

// 3. Remove Blank Pages: strips empty duplex back-sides (Stirling BlankPageController algorithm).
bool remove_blank_pages_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int threshold,
    double white_percent,
    int& out_removed_count,
    std::string& out_error);

// 4. Smart Auto-Rename suggestion: builds clean name from metadata (Date_Vendor_Type_Doc#)
//    or falls back to largest-font heading on Page 1 (Stirling AutoRenameController algorithm).
std::string suggest_smart_filename(const DocumentRecord& doc);

// 5. Extract Multi-Receipt Scans: finds, crops, and saves multiple receipts/photos placed
//    together on one flatbed scanner page into separate PDF or PNG files.
bool extract_multi_receipts_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    bool save_as_pdf,
    std::vector<std::wstring>& out_files,
    std::string& out_error);

// 6a. Merge multiple PDFs into one PDF.
bool merge_pdfs(
    const std::vector<std::wstring>& in_pdfs,
    const std::wstring& out_pdf,
    std::string& out_error);

// 6b. Split PDF by page ranges ("1-3, 4-5", "every:2", or empty = 1 PDF per page).
bool split_pdf_by_ranges(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    const std::string& spec,
    std::vector<std::wstring>& out_files,
    std::string& out_error);

// 6c. Auto-Split Batch Scan at blank separator pages (removes separator pages).
bool auto_split_pdf_by_blanks(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    int threshold,
    double white_percent,
    std::vector<std::wstring>& out_files,
    std::string& out_error);

// 7. Compress Scanned PDF (level: 1=Light 180dpi, 2=Medium 150dpi, 3=Strong 120dpi).
bool compress_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int level,
    bool grayscale,
    int64_t& out_before_bytes,
    int64_t& out_after_bytes,
    std::string& out_error);

// 8a. Export search results to Excel-compatible UTF-8 BOM CSV.
bool export_documents_to_csv(
    const std::vector<DocumentRecord>& docs,
    const std::wstring& out_csv,
    std::string& out_error);

// 8b. Export a single document's extracted invoice items/table to Excel-compatible CSV.
bool export_document_table_to_csv(
    const DocumentRecord& doc,
    const std::wstring& out_csv,
    std::string& out_error);

// 9a. Redact sensitive words/patterns (comma-separated) and/or built-in PII detectors
//     (IBAN, Credit Card, Phone, Email via pii_flags) with solid black boxes + optional burn-in.
bool redact_pdf_text(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::vector<std::string>& terms,
    const AppSettings& settings,
    bool permanent_burn_in,
    const std::atomic<bool>& cancel_flag,
    int& out_redactions,
    std::string& out_error,
    uint32_t pii_flags = 0);

// 9b. Add diagonal translucent watermark or corner stamp (supports Greek + English Unicode).
bool watermark_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& text,
    bool corner_stamp,
    int alpha_0_to_255,
    std::string& out_error);

// 9c. Remove password from an encrypted PDF.
bool unlock_pdf_password(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& password,
    std::string& out_error);

// 9d. Protect PDF with standard PDF 1.4 RC4-128 password encryption (pure native C++ + BCrypt).
bool protect_pdf_password(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& user_password,
    const std::string& owner_password,
    std::string& out_error);

// 9e. Repair / rebuild a damaged PDF structure cleanly.
bool repair_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    std::string& out_error);

// Helper used by Phone Scanner: converts 1+ JPEG/PNG images into a clean multi-page PDF.
// When enhance_phone_scan is true, auto-detects page corners, perspective-straightens, and removes shadows.
bool images_to_pdf(
    const std::vector<std::vector<uint8_t>>& image_blobs,
    const std::wstring& out_pdf,
    std::string& out_error,
    bool enhance_phone_scan = true,
    int* out_cropped_pages = nullptr);

// 10. Enhance Scanned / Camera PDF: removes shadows/uneven lighting, optionally auto-crops camera edges,
//     and straightens skewed pages (look_mode: 0=Auto Colour Clean, 1=Crisp Greyscale, 2=Black & White).
bool enhance_scanned_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int look_mode,
    bool auto_crop_edges,
    int& out_pages_enhanced,
    std::string& out_error);

// 11. Compare Two PDFs: Myers word-level diff + 11x11 Gaussian SSIM visual similarity score.
//     Writes a clean standalone HTML comparison report to `out_html_report`.
bool compare_pdfs(
    const std::wstring& old_pdf,
    const std::wstring& new_pdf,
    const std::wstring& out_html_report,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    std::string& out_summary,
    std::string& out_error);

} // namespace docvault

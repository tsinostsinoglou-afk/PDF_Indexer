#pragma once

#include "types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace docvault {

// 1. Make Searchable PDF: embeds an invisible Unicode (Greek+English) OCR text layer
//    directly inside scanned PDF pages without re-rasterizing or breaking the original page image.
//    Supports all 4 OCR engines (Tesseract Word-TSV, PaddleOCR PP-OCRv5, Windows OCR, Hybrid Best).
struct SearchablePdfOptions {
    OcrEngine engine = OcrEngine::Tesseract; // Chosen OCR method
    int dpi = 288;                           // Render DPI for OCR recognition (original PDF stays untouched)
    bool binarize = false;                   // Sauvola binarization (helpful for Tesseract on clean scans)
    bool force_reocr = false;                // Also re-OCR pages that already have embedded text
};

bool make_searchable_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    int& out_pages_ocrd,
    std::string& out_error,
    const SearchablePdfOptions* opts = nullptr);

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

// 7. Compress PDF:
//    - smart_preserve_text=true (BentoPDF Smart mode): recompresses ONLY embedded Image XObjects in-place,
//      preserving selectable text, fonts, vectors & OCR layers 100% intact!
//    - smart_preserve_text=false (Aggressive mode): rasterizes pages to JPEG (level 1=180dpi, 2=150dpi, 3=115dpi).
bool compress_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int level,
    bool grayscale,
    int64_t& out_before_bytes,
    int64_t& out_after_bytes,
    std::string& out_error,
    bool smart_preserve_text = true);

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

// 9b-2. Stamp a PNG/JPG/BMP image watermark or company logo / signature onto every page (or single page).
bool watermark_pdf_image(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::wstring& image_path,
    int position_mode,          // 0=Center, 1=Bottom-Right, 2=Bottom-Left, 3=Top-Right, 4=Top-Left
    int alpha_0_to_255,
    int scale_percent,          // 10..95 (% of page width)
    int angle_deg,              // Rotation in degrees (e.g. 0 or 45)
    int target_page_1based,     // 0 = all pages, >0 = only that 1-based page
    std::string& out_error);

// 9c. Remove password from an encrypted PDF.
bool unlock_pdf_password(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& password,
    std::string& out_error);

// Granular PDF 1.4 permissions bitmask (lossless native RC4-128 encryption)
enum PdfPermFlags : uint32_t {
    PDF_PERM_PRINT    = 1u << 0,
    PDF_PERM_COPY     = 1u << 1,
    PDF_PERM_MODIFY   = 1u << 2,
    PDF_PERM_ANNOTATE = 1u << 3,
    PDF_PERM_ALL      = PDF_PERM_PRINT | PDF_PERM_COPY | PDF_PERM_MODIFY | PDF_PERM_ANNOTATE
};

// 9d. Protect PDF with standard PDF 1.4 RC4-128 password encryption & granular permissions (pure native C++ + BCrypt).
bool protect_pdf_password(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& user_password,
    const std::string& owner_password,
    std::string& out_error,
    uint32_t perm_flags = PDF_PERM_ALL);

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

// 11. Compare Two PDFs: Myers word-level diff + 11x11 Gaussian SSIM visual similarity score
//     + interactive Overlay / Opacity / Flicker / Side-by-Side visual diff viewer in HTML.
bool compare_pdfs(
    const std::wstring& old_pdf,
    const std::wstring& new_pdf,
    const std::wstring& out_html_report,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    std::string& out_summary,
    std::string& out_error);

// =============================================================================
// 12–21. Additional Native PDF & Scanner Tools (BentoPDF-inspired, pure C++20/PDFium)
// =============================================================================

// 12. Duplex / Alternate Merge: interleaves pages from two PDFs (A1, B1, A2, B2...).
//     When reverse_second is true, reverses B (A1, B_last, A2, B_last-1...) for single-sided ADF duplex collation.
bool alternate_merge_pdfs(
    const std::wstring& pdf_odd,
    const std::wstring& pdf_even,
    bool reverse_second,
    const std::wstring& out_pdf,
    std::string& out_error);

// 13. Split Spreads in Half: losslessly splits every page vertically (Left/Right) or horizontally (Top/Bottom) via CropBox.
bool split_pdf_in_half(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    bool horizontal,
    int& out_pages_created,
    std::string& out_error);

// 14. Organize / Reverse / Delete / Reorder Pages:
//     spec examples: "reverse", "delete:2,4-6", "3,1,1,2-5", "insert_blank:2"
bool organize_pdf_pages(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& spec,
    int& out_final_pages,
    std::string& out_error);

// 15. Standardize Page Dimensions: losslessly scales & centers all pages onto uniform A4/Letter size.
//     size_preset: 0=A4 Portrait, 1=A4 Landscape, 2=US Letter Portrait, 3=US Letter Landscape
bool standardize_pdf_page_size(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int size_preset,
    bool fill_instead_of_fit,
    std::string& out_error);

// 16. N-Up (2, 4, 6, or 9 pages per A4 sheet) via native PDFium FPDF_ImportNPagesToOne.
bool nup_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int pages_per_sheet,
    bool landscape,
    std::string& out_error);

// 17. Crop Margins (mm) losslessly across all pages (trims scanner borders/headers).
bool crop_pdf_margins(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    double left_mm,
    double top_mm,
    double right_mm,
    double bottom_mm,
    std::string& out_error);

// 18. Add Page Numbers ("1", "Page 1 / N") and/or Header & Footer (full Greek+English Unicode).
bool add_page_numbers_header_footer_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& header_text,
    const std::string& footer_text,
    bool add_page_numbers,
    bool format_x_of_y,
    int number_position, // 0=Bottom-Center, 1=Bottom-Right, 2=Bottom-Left, 3=Top-Right, 4=Top-Center
    int font_size_pt,
    std::string& out_error);

// 19. Flatten Forms, Strip Annotations (comments/highlights), and/or Sanitize Metadata.
bool flatten_and_strip_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    bool flatten_forms,
    bool strip_annotations,
    bool strip_metadata,
    int& out_annots_removed,
    std::string& out_error);

// 20. Convert Multi-Page TIFF / JPG / PNG / BMP / WebP files into a single clean PDF (via Windows WIC).
bool convert_images_or_tiff_to_pdf(
    const std::vector<std::wstring>& input_files,
    const std::wstring& out_pdf,
    bool enhance_scan,
    int& out_pages_added,
    std::string& out_error);

// 21. Export PDF pages to PNG or JPEG images in `out_dir`.
bool export_pdf_to_images(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    bool as_png,
    int dpi,
    std::vector<std::wstring>& out_files,
    std::string& out_error);

// 22. Fast native PDFium visual preview renderer for the MainWindow PDF preview pane (top-down 32bpp BGRA).
bool render_pdf_page_preview_bgra(
    const std::wstring& pdf_path,
    int page_idx_0based,
    int max_w,
    int max_h,
    std::vector<uint8_t>& out_bgra,
    int& out_w,
    int& out_h,
    int& out_page_count);

// 23. Quick single-page lossless edits used by the MainWindow "Edit PDF" menu.
bool rotate_single_page_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int page_idx_0based,
    int delta_deg_cw,
    std::string& out_error);

bool delete_single_page_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int page_idx_0based,
    std::string& out_error);

} // namespace docvault

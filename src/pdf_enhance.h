#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace docvault {

// =============================================================================
// Portable pure-C++20 algorithms adapted from PdfCraft (MIT / Apache-2.0):
//  1. Camera / Scan Enhancement (corner detection, homography warp, shadow clean)
//  2. OCR Preprocessing (deskew, 3x3 median denoise, Sauvola + InverseTransform)
//  3. Built-in PII Detectors (ISO 13616 IBAN, Luhn Credit Card, Phone, Email)
//  4. Word-Level Myers Diff + Separable 11x11 Gaussian SSIM
// =============================================================================

struct Point2D {
    double x = 0.0;
    double y = 0.0;
};

struct ImageBgr {
    int width = 0;
    int height = 0;
    int stride = 0; // bytes per row (>= width * 3), top-down BGR24
    std::vector<uint8_t> pixels;
};

enum class ScanLook {
    Original = 0,
    Colour = 1,
    Greyscale = 2,
    BlackWhite = 3
};

// Detects the 4 corners (TL, TR, BR, BL) of a photographed document page.
// Returns std::nullopt when no confident convex quadrilateral is found.
std::optional<std::array<Point2D, 4>> detect_document_quad_bgr(const ImageBgr& img);

// Perspective-warps the given 4 corners (any order) to an upright rectangle.
bool warp_quad_bgr(const ImageBgr& src, const std::array<Point2D, 4>& quad, ImageBgr& out);

// Cleans uneven lighting / shadows / room-light casts while keeping ink crisp.
// level: 0..100 (recommended 75 for Colour/Greyscale, 55 for BlackWhite).
bool clean_scan_bgr(
    const ImageBgr& src,
    ScanLook look,
    int level,
    bool edge_shadows,
    ImageBgr& out);

// One-shot camera photo enhancer: optionally auto-crops & perspective-warps,
// then removes shadows & evens out paper lighting.
bool enhance_camera_photo_bgr(
    const ImageBgr& src,
    ScanLook look,
    int level,
    bool auto_crop_perspective,
    bool& out_cropped,
    ImageBgr& out);

// =============================================================================
// OCR Preprocessing + Exact Inverse Affine Mapping
// =============================================================================
struct InverseTransform2D {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0, e = 0.0, f = 0.0;

    Point2D apply(double x, double y) const {
        return { a * x + c * y + e, b * x + d * y + f };
    }

    // Maps normalized [x1, y1, x2, y2] in preprocessed image back to normalized [0..1] in original image.
    void map_norm_box(
        double proc_w, double proc_h,
        double orig_w, double orig_h,
        double& x1, double& y1, double& x2, double& y2) const;
};

struct OcrPreprocessOptions {
    bool deskew = true;
    bool denoise = false;
    bool binarize = false; // Sauvola (best for Tesseract; leave false for neural PaddleOCR)
};

// Applies conservative deskew / denoise / Sauvola to a top-down BGR24 image.
// Sets out_changed = false if image was already straight/clean and no steps modified pixels.
bool preprocess_ocr_bgr(
    const ImageBgr& src,
    const OcrPreprocessOptions& opts,
    ImageBgr& out,
    InverseTransform2D& out_inverse,
    bool& out_changed);

// =============================================================================
// Built-in PII Pattern Matching (IBAN, Credit Card, Phone, Email)
// =============================================================================
enum PiiFlags : uint32_t {
    PII_NONE        = 0,
    PII_IBAN        = 1u << 0,
    PII_CREDIT_CARD = 1u << 1,
    PII_PHONE       = 1u << 2,
    PII_EMAIL       = 1u << 3,
    PII_ALL         = PII_IBAN | PII_CREDIT_CARD | PII_PHONE | PII_EMAIL
};

struct PiiSpan {
    size_t start = 0; // character index in input UTF-16 wstring
    size_t length = 0;
    uint32_t kind = PII_NONE;
    std::wstring matched;
};

// Scans UTF-16 text (e.g. from PDFium text page or OCR box) and returns non-overlapping PII spans.
std::vector<PiiSpan> find_pii_spans_wide(const std::wstring& text, uint32_t flags);

// =============================================================================
// Word-Level Myers Diff + Separable 11x11 Gaussian SSIM
// =============================================================================
struct DiffWord {
    std::string text;
    int page = 0; // 0-based page index
};

enum class DiffKind {
    Inserted = 0,
    Deleted = 1,
    Replaced = 2
};

struct DiffChange {
    DiffKind kind = DiffKind::Replaced;
    int old_page = 0;
    int new_page = 0;
    std::string old_text;
    std::string new_text;
};

struct DiffComparison {
    std::vector<DiffChange> changes;
    size_t old_words = 0;
    size_t new_words = 0;

    size_t count(DiffKind k) const;
    bool identical() const { return changes.empty(); }
};

DiffComparison compare_word_streams(const std::vector<DiffWord>& old_words, const std::vector<DiffWord>& new_words);

// Structural Similarity (SSIM) in [-1, 1] between two equal-sized top-down BGR24 images.
// Returns std::nullopt if dimensions differ or are empty.
std::optional<double> compute_ssim_bgr(const ImageBgr& a, const ImageBgr& b);

} // namespace docvault

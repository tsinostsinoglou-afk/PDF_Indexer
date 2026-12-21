#include "pdf_text_editor.h"
#include "pdf_ocr.h"
#include "text_utils.h"

#include <commctrl.h>
#include <commdlg.h>
#include <windowsx.h>

#include <fpdf_edit.h>
#include <fpdf_save.h>
#include <fpdf_text.h>
#include <fpdfview.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace docvault {

namespace fs = std::filesystem;

namespace {

// =============================================================================
// Low-level PDFium memory read/write & atomic save helpers
// =============================================================================
struct EditorMemWriter : FPDF_FILEWRITE {
    std::vector<uint8_t> data;
    static int WriteBlockImpl(FPDF_FILEWRITE* self, const void* buf, unsigned long size) {
        auto* w = static_cast<EditorMemWriter*>(self);
        const auto* bytes = static_cast<const uint8_t*>(buf);
        w->data.insert(w->data.end(), bytes, bytes + size);
        return 1;
    }
    EditorMemWriter() {
        version = 1;
        WriteBlock = &EditorMemWriter::WriteBlockImpl;
    }
};

bool read_bytes(const std::wstring& path, std::vector<uint8_t>& out) {
    return read_file_bytes(path, out);
}

bool write_bytes_atomic(const std::wstring& path, const void* data, size_t len, std::string& out_error) {
    std::wstring lp = to_win32_long_path(path);
    std::wstring tmp = lp + L".dvedit";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        out_error = "Could not write output file (close the PDF if it is open in another viewer).";
        return false;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t rem = len;
    bool ok = true;
    while (rem > 0) {
        DWORD chunk = static_cast<DWORD>((std::min<size_t>)(rem, 4 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0) { ok = false; break; }
        p += written;
        rem -= written;
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        out_error = "Failed writing PDF bytes.";
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), lp.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        out_error = "Could not overwrite PDF (close it if open in Adobe/Edge/Chrome, or use Save As...).";
        return false;
    }
    return true;
}

// =============================================================================
// Font Matching Engine: Maps PDF font names + weight + italic -> Windows TrueType
// raw .ttf bytes via GDI GetFontData (with full Greek + English Unicode support!)
// =============================================================================
struct MatchedFontSpec {
    std::wstring windows_family = L"Arial";
    bool bold = false;
    bool italic = false;
    std::string raw_pdf_name;
};

std::string strip_pdf_subset_prefix(const std::string& name) {
    // Strip 6 uppercase letters + '+' (e.g. "ABCDEE+Calibri-Bold" -> "Calibri-Bold")
    if (name.size() > 7 && name[6] == '+') {
        bool all_upper = true;
        for (int i = 0; i < 6; ++i) {
            if (name[i] < 'A' || name[i] > 'Z') { all_upper = false; break; }
        }
        if (all_upper) return name.substr(7);
    }
    return name;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

MatchedFontSpec resolve_windows_font_from_pdf(
    const std::string& base_name,
    const std::string& family_name,
    int pdf_weight,
    int italic_angle,
    int pdf_flags) {

    MatchedFontSpec spec;
    std::string clean_base = strip_pdf_subset_prefix(base_name);
    std::string clean_fam = strip_pdf_subset_prefix(family_name);
    spec.raw_pdf_name = !clean_fam.empty() ? clean_fam : clean_base;

    std::string low_base = to_lower_ascii(clean_base);
    std::string low_fam = to_lower_ascii(clean_fam);
    std::string combined = low_fam + " " + low_base;

    spec.bold = (pdf_weight >= 600) ||
                (pdf_flags & (1 << 18)) != 0 ||
                combined.find("bold") != std::string::npos ||
                combined.find("black") != std::string::npos ||
                combined.find("heavy") != std::string::npos ||
                combined.find("semibold") != std::string::npos ||
                combined.find("demi") != std::string::npos ||
                low_base.find("-bd") != std::string::npos ||
                low_base.find("bdmt") != std::string::npos;

    spec.italic = (italic_angle != 0) ||
                  (pdf_flags & (1 << 6)) != 0 ||
                  combined.find("italic") != std::string::npos ||
                  combined.find("oblique") != std::string::npos ||
                  low_base.find("-it") != std::string::npos;

    auto has = [&](const char* needle) { return combined.find(needle) != std::string::npos; };

    if (has("calibri"))           spec.windows_family = L"Calibri";
    else if (has("cambria"))      spec.windows_family = L"Cambria";
    else if (has("segoe"))        spec.windows_family = L"Segoe UI";
    else if (has("tahoma"))       spec.windows_family = L"Tahoma";
    else if (has("verdana"))      spec.windows_family = L"Verdana";
    else if (has("georgia"))      spec.windows_family = L"Georgia";
    else if (has("trebuchet"))    spec.windows_family = L"Trebuchet MS";
    else if (has("consolas"))     spec.windows_family = L"Consolas";
    else if (has("courier"))      spec.windows_family = L"Courier New";
    else if (has("times"))        spec.windows_family = L"Times New Roman";
    else if (has("garamond"))     spec.windows_family = L"Garamond";
    else if (has("palatino"))     spec.windows_family = L"Palatino Linotype";
    else if (has("comic"))        spec.windows_family = L"Comic Sans MS";
    else if (has("impact"))       spec.windows_family = L"Impact";
    else if (has("arial"))        spec.windows_family = L"Arial";
    else if (has("helvetica"))    spec.windows_family = L"Arial";
    else if (has("nimbussan"))    spec.windows_family = L"Arial";
    else if (has("liberation sans")) spec.windows_family = L"Arial";
    else if (has("liberation serif")) spec.windows_family = L"Times New Roman";
    else if (has("liberation mono"))  spec.windows_family = L"Courier New";
    else if (has("dejavu serif")) spec.windows_family = L"Times New Roman";
    else if (has("dejavu sans mono")) spec.windows_family = L"Courier New";
    else if (!clean_fam.empty()) {
        // Try exact Windows family name first (GetFontData will cleanly fall back to Arial if absent)
        spec.windows_family = utf8_to_wide(clean_fam);
    } else if (pdf_flags & (1 << 0)) {
        spec.windows_family = L"Courier New";      // FixedPitch
    } else if (pdf_flags & (1 << 1)) {
        spec.windows_family = L"Times New Roman";  // Serif
    } else {
        spec.windows_family = L"Arial";
    }

    return spec;
}

bool extract_windows_ttf_bytes(const std::wstring& family, bool bold, bool italic, std::vector<uint8_t>& out_ttf) {
    out_ttf.clear();
    static std::mutex s_cache_mu;
    static std::map<std::wstring, std::vector<uint8_t>> s_cache;
    std::wstring key = family + (bold ? L"|B" : L"|R") + (italic ? L"|I" : L"|N");
    {
        std::lock_guard<std::mutex> lk(s_cache_mu);
        auto it = s_cache.find(key);
        if (it != s_cache.end() && !it->second.empty()) {
            out_ttf = it->second;
            return true;
        }
    }

    auto try_face = [&](const std::wstring& face, bool b, bool it_flag, std::vector<uint8_t>& dst) -> bool {
        HDC hdc = CreateCompatibleDC(nullptr);
        if (!hdc) return false;
        LOGFONTW lf{};
        lf.lfHeight = -24;
        lf.lfWeight = b ? FW_BOLD : FW_NORMAL;
        lf.lfItalic = it_flag ? TRUE : FALSE;
        lf.lfCharSet = GREEK_CHARSET; // Ensure Greek-capable TrueType font
        lf.lfOutPrecision = OUT_TT_ONLY_PRECIS;
        lf.lfQuality = ANTIALIASED_QUALITY;
        wcsncpy_s(lf.lfFaceName, LF_FACESIZE, face.c_str(), _TRUNCATE);

        HFONT hf = CreateFontIndirectW(&lf);
        if (!hf) { DeleteDC(hdc); return false; }
        HGDIOBJ old = SelectObject(hdc, hf);

        // Verify GDI actually resolved a TrueType outline (not a TTC/bitmap that fails GetFontData)
        DWORD sz = GetFontData(hdc, 0, 0, nullptr, 0);
        bool ok = false;
        if (sz != GDI_ERROR && sz > 4096 && sz < 32 * 1024 * 1024) {
            dst.resize(sz);
            if (GetFontData(hdc, 0, 0, dst.data(), sz) == sz) {
                // Verify TrueType SFNT signature (0x00010000 or 'true'); PDFium CID TTF requires TrueType outlines
                bool is_ttf = (dst.size() >= 4 &&
                    ((dst[0] == 0x00 && dst[1] == 0x01 && dst[2] == 0x00 && dst[3] == 0x00) ||
                     (dst[0] == 't' && dst[1] == 'r' && dst[2] == 'u' && dst[3] == 'e')));
                if (is_ttf) ok = true;
                else dst.clear();
            } else {
                dst.clear();
            }
        }
        SelectObject(hdc, old);
        DeleteObject(hf);
        DeleteDC(hdc);
        return ok;
    };

    bool ok = try_face(family, bold, italic, out_ttf);
    if (!ok && family != L"Arial") ok = try_face(L"Arial", bold, italic, out_ttf);
    if (!ok) ok = try_face(L"Arial", false, false, out_ttf);
    if (!ok) {
        // Direct disk fallback
        const wchar_t* paths[] = { L"C:\\Windows\\Fonts\\arial.ttf", L"C:\\Windows\\Fonts\\segoeui.ttf" };
        for (const wchar_t* p : paths) {
            if (read_bytes(p, out_ttf)) { ok = true; break; }
        }
    }

    if (ok) {
        std::lock_guard<std::mutex> lk(s_cache_mu);
        s_cache[key] = out_ttf;
    }
    return ok;
}

// =============================================================================
// Digital Text Object Metadata extracted from a PDF page
// =============================================================================
struct PageTextItem {
    int obj_index = -1;
    std::wstring text;
    // Normalized [0..1] display box (top-left origin)
    double nx1 = 0.0, ny1 = 0.0, nx2 = 0.0, ny2 = 0.0;
    // Original PDF coordinates & style
    float left_pt = 0.0f, bottom_pt = 0.0f, right_pt = 0.0f, top_pt = 0.0f;
    FS_MATRIX matrix{ 1, 0, 0, 1, 0, 0 };
    float font_size = 12.0f;
    float effective_size = 12.0f;
    unsigned int r = 0, g = 0, b = 0, a = 255;
    MatchedFontSpec font_spec;
};

struct PageSnapshot {
    int page_count = 0;
    double page_w_pt = 595.28;
    double page_h_pt = 841.89;
    int bmp_w = 0;
    int bmp_h = 0;
    std::vector<uint8_t> bgra; // top-down 32bpp BGRA
    std::vector<PageTextItem> text_items;
};

bool load_page_snapshot(const std::vector<uint8_t>& pdf_bytes, int page_idx, int max_w, int max_h, PageSnapshot& out) {
    out = PageSnapshot{};
    if (pdf_bytes.empty()) return false;

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) return false;
    out.page_count = FPDF_GetPageCount(doc);
    if (out.page_count <= 0) { FPDF_CloseDocument(doc); return false; }
    int idx = (std::clamp)(page_idx, 0, out.page_count - 1);

    FPDF_PAGE pg = FPDF_LoadPage(doc, idx);
    if (!pg) { FPDF_CloseDocument(doc); return false; }

    out.page_w_pt = FPDF_GetPageWidth(pg);
    out.page_h_pt = FPDF_GetPageHeight(pg);
    if (out.page_w_pt <= 1.0) out.page_w_pt = 595.28;
    if (out.page_h_pt <= 1.0) out.page_h_pt = 841.89;

    // 1. Render visual page image
    double sc = (std::min)(static_cast<double>(max_w) / out.page_w_pt, static_cast<double>(max_h) / out.page_h_pt);
    int rw = (std::max)(1, static_cast<int>(std::lround(out.page_w_pt * sc)));
    int rh = (std::max)(1, static_cast<int>(std::lround(out.page_h_pt * sc)));

    FPDF_BITMAP bmp = FPDFBitmap_Create(rw, rh, 0);
    if (bmp) {
        FPDFBitmap_FillRect(bmp, 0, 0, rw, rh, 0xFFFFFFFF);
        FPDF_RenderPageBitmap(bmp, pg, 0, 0, rw, rh, 0, FPDF_ANNOT | FPDF_LCD_TEXT);
        int stride = FPDFBitmap_GetStride(bmp);
        const auto* buf = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp));
        if (buf && stride >= rw * 4) {
            out.bmp_w = rw;
            out.bmp_h = rh;
            out.bgra.resize(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4);
            for (int y = 0; y < rh; ++y) {
                std::memcpy(out.bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(rw) * 4,
                            buf + static_cast<size_t>(y) * static_cast<size_t>(stride),
                            static_cast<size_t>(rw) * 4);
            }
        }
        FPDFBitmap_Destroy(bmp);
    }

    // 2. Enumerate visible digital text objects + exact font family, bold/italic, size & RGB color
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
    int obj_cnt = FPDFPage_CountObjects(pg);
    for (int i = 0; i < obj_cnt; ++i) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pg, i);
        if (!obj || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;

        // Skip invisible OCR text layer objects!
        FPDF_TEXT_RENDERMODE rmode = FPDFTextObj_GetTextRenderMode(obj);
        if (rmode == FPDF_TEXTRENDERMODE_INVISIBLE) continue;

        unsigned long bytes_needed = FPDFTextObj_GetText(obj, tp, nullptr, 0);
        if (bytes_needed <= 2) continue;
        std::vector<FPDF_WCHAR> wbuf(bytes_needed / 2 + 1, 0);
        FPDFTextObj_GetText(obj, tp, wbuf.data(), static_cast<unsigned long>(wbuf.size() * 2));
        std::wstring ws(reinterpret_cast<const wchar_t*>(wbuf.data()));
        while (!ws.empty() && (ws.back() == L'\0' || ws.back() == L'\r' || ws.back() == L'\n')) ws.pop_back();
        if (trim(wide_to_utf8(ws)).empty()) continue;

        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) continue;
        if (r - l < 0.5f || t - b < 0.5f) continue;

        PageTextItem item;
        item.obj_index = i;
        item.text = std::move(ws);
        item.left_pt = l;
        item.bottom_pt = b;
        item.right_pt = r;
        item.top_pt = t;
        item.nx1 = (std::clamp)(static_cast<double>(l) / out.page_w_pt, 0.0, 1.0);
        item.nx2 = (std::clamp)(static_cast<double>(r) / out.page_w_pt, 0.0, 1.0);
        item.ny1 = (std::clamp)(1.0 - static_cast<double>(t) / out.page_h_pt, 0.0, 1.0);
        item.ny2 = (std::clamp)(1.0 - static_cast<double>(b) / out.page_h_pt, 0.0, 1.0);

        FPDFPageObj_GetMatrix(obj, &item.matrix);
        FPDFTextObj_GetFontSize(obj, &item.font_size);
        double mat_scale = std::hypot(static_cast<double>(item.matrix.a), static_cast<double>(item.matrix.b));
        if (mat_scale < 0.05) mat_scale = 1.0;
        item.effective_size = static_cast<float>((std::clamp)(item.font_size * mat_scale, 4.0, 144.0));

        if (!FPDFPageObj_GetFillColor(obj, &item.r, &item.g, &item.b, &item.a)) {
            item.r = 0; item.g = 0; item.b = 0; item.a = 255;
        }

        FPDF_FONT font = FPDFTextObj_GetFont(obj);
        std::string base_name, fam_name;
        int weight = 400, italic_ang = 0, flags = 0;
        if (font) {
            size_t bn_len = FPDFFont_GetBaseFontName(font, nullptr, 0);
            if (bn_len > 1) {
                base_name.resize(bn_len);
                FPDFFont_GetBaseFontName(font, base_name.data(), bn_len);
                if (!base_name.empty() && base_name.back() == '\0') base_name.pop_back();
            }
            size_t fn_len = FPDFFont_GetFamilyName(font, nullptr, 0);
            if (fn_len > 1) {
                fam_name.resize(fn_len);
                FPDFFont_GetFamilyName(font, fam_name.data(), fn_len);
                if (!fam_name.empty() && fam_name.back() == '\0') fam_name.pop_back();
            }
            weight = FPDFFont_GetWeight(font);
            FPDFFont_GetItalicAngle(font, &italic_ang);
            flags = FPDFFont_GetFlags(font);
        }
        item.font_spec = resolve_windows_font_from_pdf(base_name, fam_name, weight, italic_ang, flags);
        out.text_items.push_back(std::move(item));
    }

    if (tp) FPDFText_ClosePage(tp);
    FPDF_ClosePage(pg);
    FPDF_CloseDocument(doc);
    return !out.bgra.empty();
}

// Samples median paper background color around rectangle edges + dark ink color inside rectangle
void sample_patch_colors(
    const PageSnapshot& snap,
    double nx1, double ny1, double nx2, double ny2,
    unsigned int& out_bg_r, unsigned int& out_bg_g, unsigned int& out_bg_b,
    unsigned int& out_ink_r, unsigned int& out_ink_g, unsigned int& out_ink_b) {

    out_bg_r = 255; out_bg_g = 255; out_bg_b = 255;
    out_ink_r = 15; out_ink_g = 15; out_ink_b = 15;
    if (snap.bgra.empty() || snap.bmp_w <= 2 || snap.bmp_h <= 2) return;

    int x1 = (std::clamp)(static_cast<int>(std::lround(nx1 * snap.bmp_w)), 0, snap.bmp_w - 1);
    int y1 = (std::clamp)(static_cast<int>(std::lround(ny1 * snap.bmp_h)), 0, snap.bmp_h - 1);
    int x2 = (std::clamp)(static_cast<int>(std::lround(nx2 * snap.bmp_w)), 0, snap.bmp_w - 1);
    int y2 = (std::clamp)(static_cast<int>(std::lround(ny2 * snap.bmp_h)), 0, snap.bmp_h - 1);
    if (x1 > x2) std::swap(x1, x2);
    if (y1 > y2) std::swap(y1, y2);

    std::vector<uint8_t> br, bg, bb;
    auto push_px = [&](int x, int y, std::vector<uint8_t>& vr, std::vector<uint8_t>& vg, std::vector<uint8_t>& vb) {
        x = (std::clamp)(x, 0, snap.bmp_w - 1);
        y = (std::clamp)(y, 0, snap.bmp_h - 1);
        size_t off = (static_cast<size_t>(y) * static_cast<size_t>(snap.bmp_w) + static_cast<size_t>(x)) * 4;
        vb.push_back(snap.bgra[off + 0]);
        vg.push_back(snap.bgra[off + 1]);
        vr.push_back(snap.bgra[off + 2]);
    };

    // Sample perimeter ring 2px outside the box for paper color
    for (int x = x1; x <= x2; x += (std::max)(1, (x2 - x1) / 24)) {
        push_px(x, y1 - 2, br, bg, bb);
        push_px(x, y2 + 2, br, bg, bb);
    }
    for (int y = y1; y <= y2; y += (std::max)(1, (y2 - y1) / 12)) {
        push_px(x1 - 2, y, br, bg, bb);
        push_px(x2 + 2, y, br, bg, bb);
    }
    if (!br.empty()) {
        std::sort(br.begin(), br.end());
        std::sort(bg.begin(), bg.end());
        std::sort(bb.begin(), bb.end());
        // Use 75th percentile of perimeter (bright paper, ignoring stray border lines)
        size_t idx = (br.size() * 3) / 4;
        out_bg_r = br[idx];
        out_bg_g = bg[idx];
        out_bg_b = bb[idx];
    }

    // Sample darkest 10% pixels inside box for ink color
    struct Px { int lum; uint8_t r, g, b; };
    std::vector<Px> inside;
    int step_x = (std::max)(1, (x2 - x1) / 40);
    int step_y = (std::max)(1, (y2 - y1) / 20);
    for (int y = y1; y <= y2; y += step_y) {
        for (int x = x1; x <= x2; x += step_x) {
            size_t off = (static_cast<size_t>(y) * static_cast<size_t>(snap.bmp_w) + static_cast<size_t>(x)) * 4;
            uint8_t b = snap.bgra[off + 0], g = snap.bgra[off + 1], r = snap.bgra[off + 2];
            int lum = (r * 30 + g * 59 + b * 11) / 100;
            inside.push_back({ lum, r, g, b });
        }
    }
    if (!inside.empty()) {
        std::sort(inside.begin(), inside.end(), [](const Px& a, const Px& b) { return a.lum < b.lum; });
        const Px& dark = inside[inside.size() / 20]; // 5th percentile darkest ink pixel
        if (dark.lum < 200) {
            out_ink_r = dark.r;
            out_ink_g = dark.g;
            out_ink_b = dark.b;
        }
    }
}

// =============================================================================
// Core PDF Mutation Functions (In-Memory Buffer -> Supports Unlimited Undo!)
// =============================================================================
bool apply_digital_text_edit_mem(
    const std::vector<uint8_t>& in_pdf,
    int page_idx,
    int target_obj_index,
    const std::wstring& new_text,
    const std::wstring& font_family,
    bool bold,
    bool italic,
    float font_size_pt,
    unsigned int r, unsigned int g, unsigned int b,
    const FS_MATRIX& orig_matrix,
    float orig_font_size,
    std::vector<uint8_t>& out_pdf,
    std::string& out_error) {

    std::vector<uint8_t> ttf_bytes;
    if (!new_text.empty() && !extract_windows_ttf_bytes(font_family, bold, italic, ttf_bytes)) {
        out_error = "Could not load matching Windows TrueType font.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(in_pdf.data(), static_cast<int>(in_pdf.size()), nullptr);
    if (!doc) { out_error = "PDFium could not open PDF."; return false; }

    FPDF_PAGE pg = FPDF_LoadPage(doc, page_idx);
    if (!pg) { FPDF_CloseDocument(doc); out_error = "Could not load page."; return false; }

    FPDF_PAGEOBJECT old_obj = FPDFPage_GetObject(pg, target_obj_index);
    if (!old_obj || FPDFPageObj_GetType(old_obj) != FPDF_PAGEOBJ_TEXT) {
        FPDF_ClosePage(pg);
        FPDF_CloseDocument(doc);
        out_error = "Target text object no longer matches.";
        return false;
    }

    FPDF_FONT cid_font = nullptr;
    if (!new_text.empty()) {
        cid_font = FPDFText_LoadFont(doc, ttf_bytes.data(), static_cast<uint32_t>(ttf_bytes.size()),
                                     FPDF_FONT_TRUETYPE, TRUE);
        if (!cid_font) {
            FPDF_ClosePage(pg);
            FPDF_CloseDocument(doc);
            out_error = "Failed embedding Unicode TrueType font.";
            return false;
        }
    }

    // Remove the original text object cleanly (zero whiteout box — preserves background graphics/shading!)
    FPDFPage_RemoveObject(pg, old_obj);
    FPDFPageObj_Destroy(old_obj);

    if (!new_text.empty() && cid_font) {
        double orig_scale = std::hypot(static_cast<double>(orig_matrix.a), static_cast<double>(orig_matrix.b));
        if (orig_scale < 0.05) orig_scale = 1.0;
        double desired_eff = (std::clamp)(static_cast<double>(font_size_pt), 4.0, 144.0);
        double orig_eff = (std::max)(1.0, static_cast<double>(orig_font_size) * orig_scale);
        double ratio = desired_eff / orig_eff;

        FPDF_PAGEOBJECT tobj = FPDFPageObj_CreateTextObj(doc, cid_font, (std::max)(1.0f, orig_font_size));
        if (tobj) {
            FPDFText_SetText(tobj, reinterpret_cast<FPDF_WIDESTRING>(new_text.c_str()));
            FPDFPageObj_SetFillColor(tobj, r, g, b, 255);
            // Preserve exact rotation/position baseline from original matrix while honoring user font size
            FPDFPageObj_Transform(
                tobj,
                orig_matrix.a * ratio, orig_matrix.b * ratio,
                orig_matrix.c * ratio, orig_matrix.d * ratio,
                orig_matrix.e, orig_matrix.f);
            FPDFPage_InsertObject(pg, tobj);
        }
    }

    FPDFPage_GenerateContent(pg);
    FPDF_ClosePage(pg);

    EditorMemWriter writer;
    FPDF_BOOL saved = FPDF_SaveAsCopy(doc, &writer, FPDF_SUBSET_NEW_FONTS | FPDF_NO_INCREMENTAL);
    if (cid_font) FPDFFont_Close(cid_font);
    FPDF_CloseDocument(doc);

    if (!saved || writer.data.empty()) {
        out_error = "Failed saving edited PDF buffer.";
        return false;
    }
    out_pdf = std::move(writer.data);
    return true;
}

bool apply_patch_or_add_text_mem(
    const std::vector<uint8_t>& in_pdf,
    int page_idx,
    bool draw_patch_bg,
    double nx1, double ny1, double nx2, double ny2,
    unsigned int bg_r, unsigned int bg_g, unsigned int bg_b,
    const std::wstring& new_text,
    const std::wstring& font_family,
    bool bold,
    bool italic,
    float font_size_pt,
    unsigned int r, unsigned int g, unsigned int b,
    std::vector<uint8_t>& out_pdf,
    std::string& out_error) {

    std::vector<uint8_t> ttf_bytes;
    if (!new_text.empty() && !extract_windows_ttf_bytes(font_family, bold, italic, ttf_bytes)) {
        out_error = "Could not load matching Windows TrueType font.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(in_pdf.data(), static_cast<int>(in_pdf.size()), nullptr);
    if (!doc) { out_error = "PDFium could not open PDF."; return false; }

    FPDF_PAGE pg = FPDF_LoadPage(doc, page_idx);
    if (!pg) { FPDF_CloseDocument(doc); out_error = "Could not load page."; return false; }

    double pw = FPDF_GetPageWidth(pg);
    double ph = FPDF_GetPageHeight(pg);
    if (nx1 > nx2) std::swap(nx1, nx2);
    if (ny1 > ny2) std::swap(ny1, ny2);

    double x_pt = nx1 * pw;
    double y_bot_pt = (1.0 - ny2) * ph;
    double w_pt = (std::max)(2.0, (nx2 - nx1) * pw);
    double h_pt = (std::max)(4.0, (ny2 - ny1) * ph);

    if (draw_patch_bg) {
        FPDF_PAGEOBJECT rect = FPDFPageObj_CreateNewRect(
            static_cast<float>(x_pt - 1.0),
            static_cast<float>(y_bot_pt - 1.0),
            static_cast<float>(w_pt + 2.0),
            static_cast<float>(h_pt + 2.0));
        if (rect) {
            FPDFPageObj_SetFillColor(rect, bg_r, bg_g, bg_b, 255);
            FPDFPath_SetDrawMode(rect, FPDF_FILLMODE_WINDING, FALSE);
            FPDFPage_InsertObject(pg, rect);
        }
    }

    FPDF_FONT cid_font = nullptr;
    if (!new_text.empty()) {
        cid_font = FPDFText_LoadFont(doc, ttf_bytes.data(), static_cast<uint32_t>(ttf_bytes.size()),
                                     FPDF_FONT_TRUETYPE, TRUE);
        if (!cid_font) {
            FPDF_ClosePage(pg);
            FPDF_CloseDocument(doc);
            out_error = "Failed embedding Unicode TrueType font.";
            return false;
        }

        float fsize = (std::clamp)(font_size_pt, 5.0f, 144.0f);
        // Support multi-line input split on '\n'
        std::wistringstream wss(new_text);
        std::wstring line;
        int line_idx = 0;
        double start_y = draw_patch_bg ? (y_bot_pt + (std::max)(1.0, (h_pt - fsize) * 0.5) + fsize * 0.12)
                                       : ((1.0 - ny1) * ph - fsize * 0.85);
        while (std::getline(wss, line)) {
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (!line.empty()) {
                FPDF_PAGEOBJECT tobj = FPDFPageObj_CreateTextObj(doc, cid_font, fsize);
                if (tobj) {
                    FPDFText_SetText(tobj, reinterpret_cast<FPDF_WIDESTRING>(line.c_str()));
                    FPDFPageObj_SetFillColor(tobj, r, g, b, 255);
                    double ly = start_y - static_cast<double>(line_idx) * (fsize * 1.22);
                    FPDFPageObj_Transform(tobj, 1.0, 0.0, 0.0, 1.0, x_pt, ly);
                    FPDFPage_InsertObject(pg, tobj);
                }
            }
            ++line_idx;
        }
    }

    FPDFPage_GenerateContent(pg);
    FPDF_ClosePage(pg);

    EditorMemWriter writer;
    FPDF_BOOL saved = FPDF_SaveAsCopy(doc, &writer, FPDF_SUBSET_NEW_FONTS | FPDF_NO_INCREMENTAL);
    if (cid_font) FPDFFont_Close(cid_font);
    FPDF_CloseDocument(doc);

    if (!saved || writer.data.empty()) {
        out_error = "Failed saving edited PDF buffer.";
        return false;
    }
    out_pdf = std::move(writer.data);
    return true;
}

bool move_text_object_mem(
    const std::vector<uint8_t>& in_pdf,
    int page_idx,
    int target_obj_index,
    double dx_pt,
    double dy_pt,
    std::vector<uint8_t>& out_pdf,
    std::string& out_error) {

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(in_pdf.data(), static_cast<int>(in_pdf.size()), nullptr);
    if (!doc) { out_error = "PDFium could not open PDF."; return false; }

    FPDF_PAGE pg = FPDF_LoadPage(doc, page_idx);
    if (!pg) { FPDF_CloseDocument(doc); out_error = "Could not load page."; return false; }

    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pg, target_obj_index);
    if (!obj || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) {
        FPDF_ClosePage(pg);
        FPDF_CloseDocument(doc);
        out_error = "Selected text object could not be moved.";
        return false;
    }

    FPDFPageObj_Transform(obj, 1.0, 0.0, 0.0, 1.0, dx_pt, dy_pt);
    FPDFPage_GenerateContent(pg);
    FPDF_ClosePage(pg);

    EditorMemWriter writer;
    FPDF_BOOL saved = FPDF_SaveAsCopy(doc, &writer, FPDF_NO_INCREMENTAL);
    FPDF_CloseDocument(doc);
    if (!saved || writer.data.empty()) {
        out_error = "Failed saving moved text object.";
        return false;
    }
    out_pdf = std::move(writer.data);
    return true;
}
// =============================================================================
// Interactive Win32 PDF Text Editor Dialog
// =============================================================================
enum EditorCtrlId {
    ID_ED_CANVAS = 5001,
    ID_ED_PREV,
    ID_ED_NEXT,
    ID_ED_ZOOM_OUT,
    ID_ED_ZOOM_RESET,
    ID_ED_ZOOM_IN,
    ID_ED_MODE,
    ID_ED_TEXT,
    ID_ED_FONT,
    ID_ED_SIZE,
    ID_ED_BOLD,
    ID_ED_ITALIC,
    ID_ED_COLOR,
    ID_ED_APPLY,
    ID_ED_UNDO,
    ID_ED_REDO,
    ID_ED_SAVE,
    ID_ED_SAVE_AS,
    ID_ED_CLOSE
};

const wchar_t* kFontChoices[] = {
    L"Auto (Keep Original Font)",
    L"Arial",
    L"Calibri",
    L"Times New Roman",
    L"Segoe UI",
    L"Tahoma",
    L"Verdana",
    L"Cambria",
    L"Georgia",
    L"Courier New"
};

const wchar_t* kColorChoices[] = {
    L"Auto (Match Original / Ink)",
    L"Black",
    L"Dark Gray",
    L"Navy Blue",
    L"Dark Red",
    L"Dark Green"
};

struct EditorState {
    HINSTANCE hInst = nullptr;
    HFONT font = nullptr;
    std::wstring orig_path;
    int page_idx = 0;

    std::vector<uint8_t> cur_pdf;
    std::vector<std::vector<uint8_t>> undo_stack;
    std::vector<std::vector<uint8_t>> redo_stack;
    bool dirty = false;
    bool done = false;
    PdfTextEditOutcome outcome;

    PageSnapshot snap;
    HBITMAP hbmp = nullptr;
    RECT img_rect{}; // Where the rendered page sits inside canvas client coordinates

    // Smooth mouse-wheel zoom & pan
    double zoom = 1.0;
    double pan_x = 0.0;
    double pan_y = 0.0;
    bool panning = false;
    POINT pan_start_pt{};
    double pan_start_x = 0.0;
    double pan_start_y = 0.0;

    // Modes: 0 = Click/Move Digital Text, 1 = Drag Replace Scanned Text, 2 = Add/Move Text, 3 = Hand Pan
    int mode = 0;
    int selected_text_idx = -1;
    bool has_drag_box = false;
    bool dragging = false;
    double sel_nx1 = 0.0, sel_ny1 = 0.0, sel_nx2 = 0.0, sel_ny2 = 0.0;

    // Interactive drag-to-move for text elements & pending placement box + Left-click hold pan
    bool moving_text_obj = false;
    int move_item_idx = -1;
    double move_start_nx = 0.0, move_start_ny = 0.0;
    double move_cur_dx_n = 0.0, move_cur_dy_n = 0.0;
    bool move_dragged_far = false;
    bool moving_placement = false;
    bool pending_left_pan = false;
    POINT left_down_pt{};
    double left_down_nx = 0.0, left_down_ny = 0.0;

    // Sampled / matched colors for current selection
    unsigned int matched_r = 0, matched_g = 0, matched_b = 0;
    unsigned int patch_bg_r = 255, patch_bg_g = 255, patch_bg_b = 255;
    MatchedFontSpec last_font_spec;

    // Controls
    HWND hwnd = nullptr;
    HWND canvas = nullptr;
    HWND btn_prev = nullptr;
    HWND lbl_page = nullptr;
    HWND btn_next = nullptr;
    HWND btn_zoom_out = nullptr;
    HWND btn_zoom_reset = nullptr;
    HWND btn_zoom_in = nullptr;
    HWND cmb_mode = nullptr;
    HWND lbl_detected = nullptr;
    HWND edt_text = nullptr;
    HWND cmb_font = nullptr;
    HWND edt_size = nullptr;
    HWND chk_bold = nullptr;
    HWND chk_italic = nullptr;
    HWND cmb_color = nullptr;
    HWND btn_apply = nullptr;
    HWND btn_undo = nullptr;
    HWND btn_redo = nullptr;
    HWND btn_save = nullptr;
    HWND btn_save_as = nullptr;
    HWND lbl_status = nullptr;
};

void update_zoom_button_text(EditorState* st) {
    if (!st || !st->btn_zoom_reset) return;
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%d%%", static_cast<int>(std::lround(st->zoom * 100.0)));
    SetWindowTextW(st->btn_zoom_reset, buf);
}

void compute_editor_img_rect(const EditorState* st, int cw, int ch, RECT& out_rc) {
    out_rc = { 0, 0, 0, 0 };
    if (!st || st->snap.bmp_w <= 0 || st->snap.bmp_h <= 0) return;
    const int pad = 12;
    int aw = (std::max)(1, cw - 2 * pad);
    int ah = (std::max)(1, ch - 2 * pad);
    double fit_sc = (std::min)(static_cast<double>(aw) / st->snap.bmp_w, static_cast<double>(ah) / st->snap.bmp_h);
    double sc = fit_sc * st->zoom;
    int dw = (std::max)(1, static_cast<int>(std::lround(st->snap.bmp_w * sc)));
    int dh = (std::max)(1, static_cast<int>(std::lround(st->snap.bmp_h * sc)));
    int dx = static_cast<int>(std::lround((cw - dw) * 0.5 + st->pan_x));
    int dy = static_cast<int>(std::lround((ch - dh) * 0.5 + st->pan_y));
    out_rc = { dx, dy, dx + dw, dy + dh };
}

void apply_editor_zoom(EditorState* st, double new_zoom, bool has_anchor, int anchor_x, int anchor_y) {
    if (!st || !st->canvas) return;
    RECT crc{};
    GetClientRect(st->canvas, &crc);
    int cw = (std::max)(1, static_cast<int>(crc.right - crc.left));
    int ch = (std::max)(1, static_cast<int>(crc.bottom - crc.top));

    RECT old_rc{};
    compute_editor_img_rect(st, cw, ch, old_rc);
    double nx = 0.5, ny = 0.5;
    if (has_anchor && old_rc.right > old_rc.left && old_rc.bottom > old_rc.top) {
        nx = static_cast<double>(anchor_x - old_rc.left) / static_cast<double>(old_rc.right - old_rc.left);
        ny = static_cast<double>(anchor_y - old_rc.top) / static_cast<double>(old_rc.bottom - old_rc.top);
    }

    st->zoom = (std::clamp)(new_zoom, 0.5, 4.5);
    if (std::fabs(st->zoom - 1.0) < 0.03) {
        st->zoom = 1.0;
        st->pan_x = 0.0;
        st->pan_y = 0.0;
    } else if (has_anchor) {
        st->pan_x = 0.0;
        st->pan_y = 0.0;
        RECT base_rc{};
        compute_editor_img_rect(st, cw, ch, base_rc);
        double new_px = base_rc.left + nx * static_cast<double>(base_rc.right - base_rc.left);
        double new_py = base_rc.top + ny * static_cast<double>(base_rc.bottom - base_rc.top);
        st->pan_x = static_cast<double>(anchor_x) - new_px;
        st->pan_y = static_cast<double>(anchor_y) - new_py;
    }

    update_zoom_button_text(st);
    InvalidateRect(st->canvas, nullptr, TRUE);
}

void refresh_editor_page(EditorState* st) {
    if (st->hbmp) { DeleteObject(st->hbmp); st->hbmp = nullptr; }
    st->selected_text_idx = -1;
    st->has_drag_box = false;

    // Render at high resolution so zoomed-in small text remains razor-sharp
    load_page_snapshot(st->cur_pdf, st->page_idx, 1800, 2400, st->snap);
    if (st->snap.page_count > 0 && st->page_idx >= st->snap.page_count) {
        st->page_idx = st->snap.page_count - 1;
    }

    if (!st->snap.bgra.empty() && st->snap.bmp_w > 0 && st->snap.bmp_h > 0) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = st->snap.bmp_w;
        bmi.bmiHeader.biHeight = -st->snap.bmp_h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC hdc = GetDC(st->hwnd);
        HBITMAP hb = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(st->hwnd, hdc);
        if (hb && bits) {
            std::memcpy(bits, st->snap.bgra.data(), st->snap.bgra.size());
            st->hbmp = hb;
        }
    }

    // Auto-select most helpful mode if page is a pure scan (0 visible digital text objects)
    if (st->snap.text_items.empty() && st->mode == 0) {
        st->mode = 1;
        if (st->cmb_mode) SendMessageW(st->cmb_mode, CB_SETCURSEL, 1, 0);
        SetWindowTextW(st->lbl_detected, L"Scanned page detected: Drag a box over any word to patch & retype.");
    } else if (!st->snap.text_items.empty() && st->mode == 0) {
        std::wstring info = L"Digital PDF (" + std::to_wstring(st->snap.text_items.size()) +
                            L" editable text blocks) — Click any text on the page!";
        SetWindowTextW(st->lbl_detected, info.c_str());
    }

    std::wstring pg_lbl = L"Page " + std::to_wstring(st->page_idx + 1) + L" / " + std::to_wstring((std::max)(1, st->snap.page_count));
    SetWindowTextW(st->lbl_page, pg_lbl.c_str());
    EnableWindow(st->btn_prev, st->page_idx > 0 ? TRUE : FALSE);
    EnableWindow(st->btn_next, (st->page_idx + 1) < st->snap.page_count ? TRUE : FALSE);
    EnableWindow(st->btn_undo, !st->undo_stack.empty() ? TRUE : FALSE);
    if (st->btn_redo) EnableWindow(st->btn_redo, !st->redo_stack.empty() ? TRUE : FALSE);
    InvalidateRect(st->canvas, nullptr, TRUE);
}

bool client_pt_to_norm(const EditorState* st, int x, int y, double& nx, double& ny) {
    int iw = st->img_rect.right - st->img_rect.left;
    int ih = st->img_rect.bottom - st->img_rect.top;
    if (iw <= 0 || ih <= 0) return false;
    nx = (std::clamp)(static_cast<double>(x - st->img_rect.left) / static_cast<double>(iw), 0.0, 1.0);
    ny = (std::clamp)(static_cast<double>(y - st->img_rect.top) / static_cast<double>(ih), 0.0, 1.0);
    return true;
}

void select_digital_item(EditorState* st, int idx) {
    st->selected_text_idx = idx;
    st->has_drag_box = false;
    if (idx < 0 || idx >= static_cast<int>(st->snap.text_items.size())) return;

    const auto& it = st->snap.text_items[static_cast<size_t>(idx)];
    st->last_font_spec = it.font_spec;
    st->matched_r = it.r;
    st->matched_g = it.g;
    st->matched_b = it.b;

    SetWindowTextW(st->edt_text, it.text.c_str());
    SendMessageW(st->cmb_font, CB_SETCURSEL, 0, 0); // Auto (Keep Original Font)
    SendMessageW(st->cmb_color, CB_SETCURSEL, 0, 0); // Auto (Match Original)

    wchar_t szbuf[32];
    std::swprintf(szbuf, 32, L"%.1f", it.effective_size);
    SetWindowTextW(st->edt_size, szbuf);
    SendMessageW(st->chk_bold, BM_SETCHECK, it.font_spec.bold ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(st->chk_italic, BM_SETCHECK, it.font_spec.italic ? BST_CHECKED : BST_UNCHECKED, 0);

    std::wstring info = L"Matched Font: " + it.font_spec.windows_family +
                        (it.font_spec.bold ? L" Bold" : L"") +
                        (it.font_spec.italic ? L" Italic" : L"") +
                        L", " + szbuf + L" pt";
    if (!it.font_spec.raw_pdf_name.empty()) {
        info += L" (PDF: " + utf8_to_wide(it.font_spec.raw_pdf_name) + L")";
    }
    SetWindowTextW(st->lbl_detected, info.c_str());
    SetFocus(st->edt_text);
    SendMessageW(st->edt_text, EM_SETSEL, 0, -1);
    InvalidateRect(st->canvas, nullptr, TRUE);
}

int hit_test_text_item(const EditorState* st, double nx, double ny) {
    if (!st) return -1;
    int best = -1;
    double best_area = 1e9;
    for (size_t i = 0; i < st->snap.text_items.size(); ++i) {
        const auto& it = st->snap.text_items[i];
        if (nx >= it.nx1 - 0.008 && nx <= it.nx2 + 0.008 &&
            ny >= it.ny1 - 0.008 && ny <= it.ny2 + 0.008) {
            double area = (it.nx2 - it.nx1) * (it.ny2 - it.ny1);
            if (area < best_area) { best_area = area; best = static_cast<int>(i); }
        }
    }
    return best;
}

LRESULT CALLBACK editor_canvas_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<EditorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<EditorState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
        case WM_ERASEBKGND: return 1;

        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                if (st->panning || st->moving_text_obj || st->moving_placement || st->mode == 3) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return TRUE;
                }
                if (st->mode == 0 || st->mode == 2) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    ScreenToClient(hwnd, &pt);
                    double nx = 0, ny = 0;
                    if (client_pt_to_norm(st, pt.x, pt.y, nx, ny)) {
                        if (hit_test_text_item(st, nx, ny) >= 0) {
                            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                            return TRUE;
                        }
                        if (st->zoom > 1.01) {
                            SetCursor(LoadCursorW(nullptr, IDC_HAND));
                            return TRUE;
                        }
                    }
                }
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            int z = GET_WHEEL_DELTA_WPARAM(wParam);
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            double factor = (z > 0) ? 1.18 : (1.0 / 1.18);
            apply_editor_zoom(st, st->zoom * factor, true, pt.x, pt.y);
            return 0;
        }

        case WM_MBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            st->panning = true;
            st->pan_start_pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            st->pan_start_x = st->pan_x;
            st->pan_start_y = st->pan_y;
            SetCapture(hwnd);
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return 0;
        }

        case WM_MBUTTONUP:
        case WM_RBUTTONUP: {
            if (st->panning) {
                int dx = GET_X_LPARAM(lParam) - st->pan_start_pt.x;
                int dy = GET_Y_LPARAM(lParam) - st->pan_start_pt.y;
                st->panning = false;
                ReleaseCapture();
                // Simple right-click without drag resets zoom to 100% Fit
                if (msg == WM_RBUTTONUP && std::abs(dx) < 4 && std::abs(dy) < 4 && st->zoom != 1.0) {
                    apply_editor_zoom(st, 1.0, false, 0, 0);
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);
            double nx = 0, ny = 0;
            bool inside_img = client_pt_to_norm(st, x, y, nx, ny);

            // Hand/Pan mode OR holding Spacebar: hold Left-click & drag to move zoomed document
            if (st->mode == 3 || (GetKeyState(VK_SPACE) & 0x8000) != 0) {
                st->panning = true;
                st->pan_start_pt = { x, y };
                st->pan_start_x = st->pan_x;
                st->pan_start_y = st->pan_y;
                SetCapture(hwnd);
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return 0;
            }
            if (!inside_img) return 0;

            if (st->mode == 0) {
                int best = hit_test_text_item(st, nx, ny);
                if (best >= 0) {
                    // Click to select OR hold & drag to move this text element!
                    st->moving_text_obj = true;
                    st->move_item_idx = best;
                    st->move_start_nx = nx;
                    st->move_start_ny = ny;
                    st->move_cur_dx_n = 0.0;
                    st->move_cur_dy_n = 0.0;
                    st->move_dragged_far = false;
                    st->left_down_pt = { x, y };
                    SetCapture(hwnd);
                } else if (st->zoom > 1.01) {
                    // Zoomed in on empty space: hold & drag with left cursor to pan the document!
                    st->panning = true;
                    st->pan_start_pt = { x, y };
                    st->pan_start_x = st->pan_x;
                    st->pan_start_y = st->pan_y;
                    SetCapture(hwnd);
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                } else {
                    SetWindowTextW(st->lbl_status, L"No digital text at click — switch Mode to 'Replace Scanned Text' or 'Add New Text'.");
                }
            } else if (st->mode == 1) {
                st->selected_text_idx = -1;
                st->dragging = true;
                st->has_drag_box = true;
                st->sel_nx1 = st->sel_nx2 = nx;
                st->sel_ny1 = st->sel_ny2 = ny;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, TRUE);
            } else if (st->mode == 2) {
                // 1) If clicking inside existing pending placement box, drag to reposition it
                if (st->has_drag_box &&
                    nx >= st->sel_nx1 - 0.008 && nx <= st->sel_nx2 + 0.008 &&
                    ny >= st->sel_ny1 - 0.008 && ny <= st->sel_ny2 + 0.008) {
                    st->moving_placement = true;
                    st->move_start_nx = nx;
                    st->move_start_ny = ny;
                    st->left_down_pt = { x, y };
                    SetCapture(hwnd);
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return 0;
                }
                // 2) If clicking on any newly added (or existing) text element, drag to move it!
                int best = hit_test_text_item(st, nx, ny);
                if (best >= 0) {
                    st->moving_text_obj = true;
                    st->move_item_idx = best;
                    st->move_start_nx = nx;
                    st->move_start_ny = ny;
                    st->move_cur_dx_n = 0.0;
                    st->move_cur_dy_n = 0.0;
                    st->move_dragged_far = false;
                    st->left_down_pt = { x, y };
                    SetCapture(hwnd);
                    return 0;
                }
                // 3) Empty space: short click sets new text spot; hold & drag when zoomed pans document!
                st->pending_left_pan = true;
                st->left_down_pt = { x, y };
                st->left_down_nx = nx;
                st->left_down_ny = ny;
                st->pan_start_pt = { x, y };
                st->pan_start_x = st->pan_x;
                st->pan_start_y = st->pan_y;
                SetCapture(hwnd);
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);

            if (st->pending_left_pan) {
                if (st->zoom > 1.01 && (std::abs(x - st->left_down_pt.x) >= 5 || std::abs(y - st->left_down_pt.y) >= 5)) {
                    st->pending_left_pan = false;
                    st->panning = true;
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                }
            }

            if (st->panning) {
                st->pan_x = st->pan_start_x + static_cast<double>(x - st->pan_start_pt.x);
                st->pan_y = st->pan_start_y + static_cast<double>(y - st->pan_start_pt.y);
                InvalidateRect(hwnd, nullptr, TRUE);
                return 0;
            }

            if (st->moving_text_obj) {
                double nx = 0, ny = 0;
                if (client_pt_to_norm(st, x, y, nx, ny)) {
                    if (!st->move_dragged_far && (std::abs(x - st->left_down_pt.x) >= 4 || std::abs(y - st->left_down_pt.y) >= 4)) {
                        st->move_dragged_far = true;
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    }
                    if (st->move_dragged_far) {
                        st->move_cur_dx_n = nx - st->move_start_nx;
                        st->move_cur_dy_n = ny - st->move_start_ny;
                        InvalidateRect(hwnd, nullptr, TRUE);
                    }
                }
                return 0;
            }

            if (st->moving_placement) {
                double nx = 0, ny = 0;
                if (client_pt_to_norm(st, x, y, nx, ny)) {
                    double dnx = nx - st->move_start_nx;
                    double dny = ny - st->move_start_ny;
                    double bw = st->sel_nx2 - st->sel_nx1;
                    double bh = st->sel_ny2 - st->sel_ny1;
                    st->sel_nx1 = (std::clamp)(st->sel_nx1 + dnx, 0.0, (std::max)(0.0, 1.0 - bw));
                    st->sel_ny1 = (std::clamp)(st->sel_ny1 + dny, 0.0, (std::max)(0.0, 1.0 - bh));
                    st->sel_nx2 = st->sel_nx1 + bw;
                    st->sel_ny2 = st->sel_ny1 + bh;
                    st->move_start_nx = nx;
                    st->move_start_ny = ny;
                    InvalidateRect(hwnd, nullptr, TRUE);
                }
                return 0;
            }

            if (st->dragging && st->mode == 1) {
                client_pt_to_norm(st, x, y, st->sel_nx2, st->sel_ny2);
                InvalidateRect(hwnd, nullptr, TRUE);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (st->panning) {
                st->panning = false;
                ReleaseCapture();
                return 0;
            }
            if (st->pending_left_pan) {
                st->pending_left_pan = false;
                ReleaseCapture();
                // Short click on empty space in Mode 2 -> place new text box
                st->selected_text_idx = -1;
                st->has_drag_box = true;
                st->sel_nx1 = st->left_down_nx;
                st->sel_ny1 = st->left_down_ny;
                st->sel_nx2 = (std::min)(1.0, st->left_down_nx + 0.24);
                st->sel_ny2 = (std::min)(1.0, st->left_down_ny + 0.032);
                SetWindowTextW(st->lbl_detected, L"New text spot set (drag box to adjust) — type text & click Apply Edit.");
                SetFocus(st->edt_text);
                InvalidateRect(hwnd, nullptr, TRUE);
                return 0;
            }
            if (st->moving_placement) {
                st->moving_placement = false;
                ReleaseCapture();
                SetWindowTextW(st->lbl_status, L"Moved text placement box — click 'Apply Edit to Page' to stamp.");
                InvalidateRect(hwnd, nullptr, TRUE);
                return 0;
            }
            if (st->moving_text_obj) {
                int idx = st->move_item_idx;
                bool dragged = st->move_dragged_far;
                double dnx = st->move_cur_dx_n;
                double dny = st->move_cur_dy_n;
                st->moving_text_obj = false;
                st->move_item_idx = -1;
                st->move_dragged_far = false;
                st->move_cur_dx_n = 0.0;
                st->move_cur_dy_n = 0.0;
                ReleaseCapture();

                if (dragged && idx >= 0 && idx < static_cast<int>(st->snap.text_items.size())) {
                    const auto& it = st->snap.text_items[static_cast<size_t>(idx)];
                    double dx_pt = dnx * st->snap.page_w_pt;
                    double dy_pt = -dny * st->snap.page_h_pt;
                    std::vector<uint8_t> next_pdf;
                    std::string err;
                    if (move_text_object_mem(st->cur_pdf, st->page_idx, it.obj_index, dx_pt, dy_pt, next_pdf, err) && !next_pdf.empty()) {
                        st->undo_stack.push_back(std::move(st->cur_pdf));
                        st->redo_stack.clear();
                        st->cur_pdf = std::move(next_pdf);
                        st->dirty = true;
                        refresh_editor_page(st);
                        SetWindowTextW(st->lbl_status, L"Moved text element! Press Ctrl+Z to undo, or Save PDF when ready.");
                    } else {
                        MessageBoxW(st->hwnd, utf8_to_wide(err).c_str(), L"Move Text Error", MB_OK | MB_ICONERROR);
                    }
                } else if (idx >= 0 && idx < static_cast<int>(st->snap.text_items.size())) {
                    // Short click on a text element selects it (switch to Mode 0 if clicked in Mode 2 so Apply edits it in place!)
                    if (st->mode == 2) {
                        st->mode = 0;
                        SendMessageW(st->cmb_mode, CB_SETCURSEL, 0, 0);
                    }
                    select_digital_item(st, idx);
                }
                return 0;
            }
            if (st->dragging) {
                st->dragging = false;
                ReleaseCapture();
                if (st->sel_nx1 > st->sel_nx2) std::swap(st->sel_nx1, st->sel_nx2);
                if (st->sel_ny1 > st->sel_ny2) std::swap(st->sel_ny1, st->sel_ny2);
                if (st->sel_nx2 - st->sel_nx1 > 0.005 && st->sel_ny2 - st->sel_ny1 > 0.005) {
                    sample_patch_colors(st->snap, st->sel_nx1, st->sel_ny1, st->sel_nx2, st->sel_ny2,
                                        st->patch_bg_r, st->patch_bg_g, st->patch_bg_b,
                                        st->matched_r, st->matched_g, st->matched_b);
                    double est_pt = (std::clamp)((st->sel_ny2 - st->sel_ny1) * st->snap.page_h_pt * 0.78, 6.0, 72.0);
                    wchar_t szbuf[32];
                    std::swprintf(szbuf, 32, L"%.1f", est_pt);
                    SetWindowTextW(st->edt_size, szbuf);
                    std::wstring msg_w = L"Sampled paper & ink colors | Estimated size: " + std::wstring(szbuf) + L" pt";
                    SetWindowTextW(st->lbl_detected, msg_w.c_str());
                    SetFocus(st->edt_text);
                }
                InvalidateRect(hwnd, nullptr, TRUE);
            }
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int cw = (std::max)(1, static_cast<int>(rc.right - rc.left));
            int ch = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP back = CreateCompatibleBitmap(hdc, cw, ch);
            HGDIOBJ old_back = SelectObject(mem, back);

            HBRUSH bg = CreateSolidBrush(RGB(52, 56, 64));
            FillRect(mem, &rc, bg);
            DeleteObject(bg);

            if (st->hbmp && st->snap.bmp_w > 0 && st->snap.bmp_h > 0) {
                compute_editor_img_rect(st, cw, ch, st->img_rect);
                int dx = st->img_rect.left;
                int dy = st->img_rect.top;
                int dw = (std::max)(1, static_cast<int>(st->img_rect.right - st->img_rect.left));
                int dh = (std::max)(1, static_cast<int>(st->img_rect.bottom - st->img_rect.top));

                RECT sh{ dx + 4, dy + 4, dx + dw + 4, dy + dh + 4 };
                HBRUSH shb = CreateSolidBrush(RGB(28, 30, 36));
                FillRect(mem, &sh, shb);
                DeleteObject(shb);

                HDC sdc = CreateCompatibleDC(hdc);
                HGDIOBJ old_s = SelectObject(sdc, st->hbmp);
                SetStretchBltMode(mem, HALFTONE);
                SetBrushOrgEx(mem, 0, 0, nullptr);
                StretchBlt(mem, dx, dy, dw, dh, sdc, 0, 0, st->snap.bmp_w, st->snap.bmp_h, SRCCOPY);
                SelectObject(sdc, old_s);
                DeleteDC(sdc);

                // Draw subtle interactive boxes around clickable/movable text objects in Mode 0 & Mode 2
                if ((st->mode == 0 || st->mode == 2) && !st->snap.text_items.empty()) {
                    HPEN p_norm = CreatePen(st->mode == 2 ? PS_DOT : PS_SOLID, 1, RGB(140, 185, 245));
                    HPEN p_sel = CreatePen(PS_SOLID, 2, RGB(220, 38, 38));
                    HGDIOBJ old_p = SelectObject(mem, p_norm);
                    HGDIOBJ old_b = SelectObject(mem, GetStockObject(NULL_BRUSH));
                    for (size_t i = 0; i < st->snap.text_items.size(); ++i) {
                        const auto& it = st->snap.text_items[i];
                        int bx1 = dx + static_cast<int>(std::lround(it.nx1 * dw));
                        int by1 = dy + static_cast<int>(std::lround(it.ny1 * dh));
                        int bx2 = dx + static_cast<int>(std::lround(it.nx2 * dw));
                        int by2 = dy + static_cast<int>(std::lround(it.ny2 * dh));
                        SelectObject(mem, (static_cast<int>(i) == st->selected_text_idx) ? p_sel : p_norm);
                        Rectangle(mem, bx1 - 1, by1 - 1, bx2 + 1, by2 + 1);
                    }
                    SelectObject(mem, old_b);
                    SelectObject(mem, old_p);
                    DeleteObject(p_norm);
                    DeleteObject(p_sel);
                }

                // Live ghost preview while dragging a text element to a new position
                if (st->moving_text_obj && st->move_dragged_far &&
                    st->move_item_idx >= 0 && st->move_item_idx < static_cast<int>(st->snap.text_items.size())) {
                    const auto& it = st->snap.text_items[static_cast<size_t>(st->move_item_idx)];
                    int gx1 = dx + static_cast<int>(std::lround((it.nx1 + st->move_cur_dx_n) * dw));
                    int gy1 = dy + static_cast<int>(std::lround((it.ny1 + st->move_cur_dy_n) * dh));
                    int gx2 = dx + static_cast<int>(std::lround((it.nx2 + st->move_cur_dx_n) * dw));
                    int gy2 = dy + static_cast<int>(std::lround((it.ny2 + st->move_cur_dy_n) * dh));
                    HPEN p_mv = CreatePen(PS_DASH, 2, RGB(22, 163, 74));
                    HGDIOBJ old_p = SelectObject(mem, p_mv);
                    HGDIOBJ old_b = SelectObject(mem, GetStockObject(NULL_BRUSH));
                    Rectangle(mem, gx1 - 1, gy1 - 1, gx2 + 1, gy2 + 1);
                    SelectObject(mem, old_b);
                    SelectObject(mem, old_p);
                    DeleteObject(p_mv);
                }

                // Draw drag/placement selection box in Mode 1 or 2
                if (st->has_drag_box) {
                    double x1 = (std::min)(st->sel_nx1, st->sel_nx2);
                    double y1 = (std::min)(st->sel_ny1, st->sel_ny2);
                    double x2 = (std::max)(st->sel_nx1, st->sel_nx2);
                    double y2 = (std::max)(st->sel_ny1, st->sel_ny2);
                    int bx1 = dx + static_cast<int>(std::lround(x1 * dw));
                    int by1 = dy + static_cast<int>(std::lround(y1 * dh));
                    int bx2 = dx + static_cast<int>(std::lround(x2 * dw));
                    int by2 = dy + static_cast<int>(std::lround(y2 * dh));
                    HPEN p_drag = CreatePen(PS_DASH, 2, RGB(37, 99, 235));
                    HGDIOBJ old_p = SelectObject(mem, p_drag);
                    HGDIOBJ old_b = SelectObject(mem, GetStockObject(NULL_BRUSH));
                    Rectangle(mem, bx1, by1, (std::max)(bx1 + 6, bx2), (std::max)(by1 + 6, by2));
                    SelectObject(mem, old_b);
                    SelectObject(mem, old_p);
                    DeleteObject(p_drag);
                }
            }

            BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old_back);
            DeleteObject(back);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

std::wstring read_edit_w(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    s.resize(static_cast<size_t>(len));
    return s;
}

void resolve_selected_color(EditorState* st, unsigned int& r, unsigned int& g, unsigned int& b) {
    int sel = static_cast<int>(SendMessageW(st->cmb_color, CB_GETCURSEL, 0, 0));
    switch (sel) {
        case 1: r = 0;   g = 0;   b = 0;   break; // Black
        case 2: r = 70;  g = 70;  b = 70;  break; // Dark Gray
        case 3: r = 20;  g = 55;  b = 140; break; // Navy Blue
        case 4: r = 175; g = 25;  b = 25;  break; // Dark Red
        case 5: r = 20;  g = 115; b = 55;  break; // Dark Green
        default: r = st->matched_r; g = st->matched_g; b = st->matched_b; break;
    }
}

LRESULT CALLBACK editor_dlg_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<EditorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<EditorState*>(cs->lpCreateParams);
            st->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                            int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            static bool s_can_reg = false;
            const wchar_t* kCanCls = L"DocVaultPdfTextEditorCanvas";
            if (!s_can_reg) {
                WNDCLASSEXW wc{};
                wc.cbSize = sizeof(wc);
                wc.lpfnWndProc = editor_canvas_proc;
                wc.hInstance = cs->hInstance;
                wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
                wc.lpszClassName = kCanCls;
                RegisterClassExW(&wc);
                s_can_reg = true;
            }

            // Left: Page navigation + Zoom controls + live interactive PDF canvas
            st->btn_prev = make(L"BUTTON", L"< Prev", BS_PUSHBUTTON | WS_TABSTOP, 0, 12, 10, 62, 26, ID_ED_PREV);
            st->lbl_page = make(L"STATIC", L"Page 1 / 1", SS_CENTER | SS_CENTERIMAGE, 0, 78, 12, 92, 22, 0);
            st->btn_next = make(L"BUTTON", L"Next >", BS_PUSHBUTTON | WS_TABSTOP, 0, 174, 10, 62, 26, ID_ED_NEXT);
            st->btn_zoom_out   = make(L"BUTTON", L"-", BS_PUSHBUTTON | WS_TABSTOP, 0, 248, 10, 26, 26, ID_ED_ZOOM_OUT);
            st->btn_zoom_reset = make(L"BUTTON", L"100%", BS_PUSHBUTTON | WS_TABSTOP, 0, 276, 10, 48, 26, ID_ED_ZOOM_RESET);
            st->btn_zoom_in    = make(L"BUTTON", L"+", BS_PUSHBUTTON | WS_TABSTOP, 0, 326, 10, 26, 26, ID_ED_ZOOM_IN);
            make(L"STATIC", L"Wheel = Zoom | Hold-Drag = Pan / Move Text | Right-Click = 100%", SS_CENTERIMAGE, 0, 358, 12, 326, 22, 0);

            st->canvas = CreateWindowExW(WS_EX_CLIENTEDGE, kCanCls, L"", WS_CHILD | WS_VISIBLE,
                                         12, 42, 668, 666, hwnd,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_ED_CANVAS)),
                                         cs->hInstance, st);

            // Right: Inspector & Font-Preserving Text Editor controls
            int rx = 694;
            int rw = 352;
            int y = 12;

            make(L"STATIC", L"Edit Mode:", 0, 0, rx, y, rw, 18, 0); y += 20;
            st->cmb_mode = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, rx, y, rw, 120, ID_ED_MODE);
            SendMessageW(st->cmb_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1. Click / Drag Text to Edit or Move (Keep Font)"));
            SendMessageW(st->cmb_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"2. Drag Box to Replace Scanned Text"));
            SendMessageW(st->cmb_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"3. Click to Add New Text (Drag Any Element to Move)"));
            SendMessageW(st->cmb_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"4. Pan / Hand Tool (Hold & Move Page)"));
            SendMessageW(st->cmb_mode, CB_SETCURSEL, 0, 0);
            y += 32;

            st->lbl_detected = make(L"STATIC", L"Click any text block on the page to match its exact font.", 0, 0, rx, y, rw, 36, 0);
            y += 42;

            make(L"STATIC", L"Replacement / New Text (Greek && English Unicode):", 0, 0, rx, y, rw, 18, 0); y += 20;
            st->edt_text = make(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | ES_WANTRETURN | WS_TABSTOP,
                                WS_EX_CLIENTEDGE, rx, y, rw, 96, ID_ED_TEXT);
            y += 106;

            make(L"STATIC", L"Font Family (Auto preserves PDF font):", 0, 0, rx, y, rw, 18, 0); y += 20;
            st->cmb_font = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, rx, y, rw, 220, ID_ED_FONT);
            for (const wchar_t* f : kFontChoices) SendMessageW(st->cmb_font, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(f));
            SendMessageW(st->cmb_font, CB_SETCURSEL, 0, 0);
            y += 32;

            make(L"STATIC", L"Size (pt):", SS_CENTERIMAGE, 0, rx, y, 64, 24, 0);
            st->edt_size = make(L"EDIT", L"11.0", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, rx + 68, y, 64, 24, ID_ED_SIZE);
            st->chk_bold = make(L"BUTTON", L"Bold", BS_AUTOCHECKBOX | WS_TABSTOP, 0, rx + 148, y + 2, 66, 22, ID_ED_BOLD);
            st->chk_italic = make(L"BUTTON", L"Italic", BS_AUTOCHECKBOX | WS_TABSTOP, 0, rx + 220, y + 2, 70, 22, ID_ED_ITALIC);
            y += 34;

            make(L"STATIC", L"Text Color:", 0, 0, rx, y, rw, 18, 0); y += 20;
            st->cmb_color = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, rx, y, rw, 160, ID_ED_COLOR);
            for (const wchar_t* c : kColorChoices) SendMessageW(st->cmb_color, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(c));
            SendMessageW(st->cmb_color, CB_SETCURSEL, 0, 0);
            y += 36;

            st->btn_apply = make(L"BUTTON", L"Apply Edit to Page", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, rx, y, 166, 32, ID_ED_APPLY);
            st->btn_undo  = make(L"BUTTON", L"Undo (Ctrl+Z)", BS_PUSHBUTTON | WS_TABSTOP, 0, rx + 172, y, 92, 32, ID_ED_UNDO);
            st->btn_redo  = make(L"BUTTON", L"Redo", BS_PUSHBUTTON | WS_TABSTOP, 0, rx + 270, y, 82, 32, ID_ED_REDO);
            y += 44;

            make(L"STATIC", L"Save Changes:", 0, 0, rx, y, rw, 18, 0); y += 22;
            st->btn_save    = make(L"BUTTON", L"Save PDF (Overwrite)", BS_PUSHBUTTON | WS_TABSTOP, 0, rx, y, 172, 32, ID_ED_SAVE);
            st->btn_save_as = make(L"BUTTON", L"Save As Copy...", BS_PUSHBUTTON | WS_TABSTOP, 0, rx + 180, y, 172, 32, ID_ED_SAVE_AS);
            y += 46;

            st->lbl_status = make(L"STATIC", L"Ready. All edits preserve Unicode Greek & keep original PDF quality.", 0, 0, rx, y, rw, 48, 0);

            make(L"BUTTON", L"Close", BS_PUSHBUTTON | WS_TABSTOP, 0, rx + rw - 96, 678, 96, 30, ID_ED_CLOSE);

            refresh_editor_page(st);
            return 0;
        }

        case WM_COMMAND: {
            if (!st) break;
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);

            if (id == ID_ED_PREV && code == BN_CLICKED && st->page_idx > 0) {
                --st->page_idx;
                st->zoom = 1.0; st->pan_x = 0.0; st->pan_y = 0.0;
                update_zoom_button_text(st);
                refresh_editor_page(st);
                return 0;
            }
            if (id == ID_ED_NEXT && code == BN_CLICKED && (st->page_idx + 1) < st->snap.page_count) {
                ++st->page_idx;
                st->zoom = 1.0; st->pan_x = 0.0; st->pan_y = 0.0;
                update_zoom_button_text(st);
                refresh_editor_page(st);
                return 0;
            }
            if (id == ID_ED_ZOOM_OUT && code == BN_CLICKED) {
                apply_editor_zoom(st, st->zoom / 1.2, false, 0, 0);
                return 0;
            }
            if (id == ID_ED_ZOOM_RESET && code == BN_CLICKED) {
                apply_editor_zoom(st, 1.0, false, 0, 0);
                return 0;
            }
            if (id == ID_ED_ZOOM_IN && code == BN_CLICKED) {
                apply_editor_zoom(st, st->zoom * 1.2, false, 0, 0);
                return 0;
            }
            if (id == ID_ED_MODE && code == CBN_SELCHANGE) {
                st->mode = static_cast<int>(SendMessageW(st->cmb_mode, CB_GETCURSEL, 0, 0));
                st->selected_text_idx = -1;
                st->has_drag_box = false;
                if (st->mode == 0) SetWindowTextW(st->lbl_detected, L"Click any blue box to edit (keep font), drag any text to move it, or drag empty space when zoomed.");
                else if (st->mode == 1) SetWindowTextW(st->lbl_detected, L"Drag a box over scanned text — paper & ink colors auto-matched (hold Space+drag to pan).");
                else if (st->mode == 2) SetWindowTextW(st->lbl_detected, L"Click empty space to place new text, or click & drag any added/existing text to move it!");
                else SetWindowTextW(st->lbl_detected, L"Hand Tool: Hold & drag anywhere on the page to pan (Wheel to zoom, Right-click = 100%).");
                InvalidateRect(st->canvas, nullptr, TRUE);
                return 0;
            }

            if (id == ID_ED_APPLY && code == BN_CLICKED) {
                std::wstring new_txt = read_edit_w(st->edt_text);
                int font_sel = static_cast<int>(SendMessageW(st->cmb_font, CB_GETCURSEL, 0, 0));
                std::wstring chosen_family = (font_sel > 0 && font_sel < static_cast<int>(std::size(kFontChoices)))
                    ? std::wstring(kFontChoices[font_sel])
                    : st->last_font_spec.windows_family;
                bool bold = (SendMessageW(st->chk_bold, BM_GETCHECK, 0, 0) == BST_CHECKED);
                bool italic = (SendMessageW(st->chk_italic, BM_GETCHECK, 0, 0) == BST_CHECKED);
                float fsize = 11.0f;
                try { fsize = std::stof(wide_to_utf8(read_edit_w(st->edt_size))); } catch (...) { fsize = 11.0f; }
                unsigned int r = 0, g = 0, b = 0;
                resolve_selected_color(st, r, g, b);

                std::vector<uint8_t> next_pdf;
                std::string err;
                bool ok = false;

                if (st->mode == 3) {
                    MessageBoxW(hwnd, L"Switch Edit Mode from 'Pan / Hand Tool' back to Mode 1, 2, or 3 to edit/add text.", L"Hand Tool Active", MB_OK | MB_ICONINFORMATION);
                    return 0;
                }
                if (st->mode == 0) {
                    if (st->selected_text_idx < 0 || st->selected_text_idx >= static_cast<int>(st->snap.text_items.size())) {
                        MessageBoxW(hwnd, L"Click a text block on the page first (or switch Mode for scanned PDFs).", L"Select Text", MB_OK | MB_ICONINFORMATION);
                        return 0;
                    }
                    const auto& it = st->snap.text_items[static_cast<size_t>(st->selected_text_idx)];
                    if (font_sel == 0) chosen_family = it.font_spec.windows_family;
                    ok = apply_digital_text_edit_mem(
                        st->cur_pdf, st->page_idx, it.obj_index, new_txt,
                        chosen_family, bold, italic, fsize, r, g, b,
                        it.matrix, it.font_size, next_pdf, err);
                } else {
                    if (!st->has_drag_box) {
                        MessageBoxW(hwnd, st->mode == 1
                            ? L"Drag a rectangle over the scanned text you want to replace first."
                            : L"Click on the page where you want to add new text first.",
                            L"Select Location", MB_OK | MB_ICONINFORMATION);
                        return 0;
                    }
                    ok = apply_patch_or_add_text_mem(
                        st->cur_pdf, st->page_idx, st->mode == 1,
                        st->sel_nx1, st->sel_ny1, st->sel_nx2, st->sel_ny2,
                        st->patch_bg_r, st->patch_bg_g, st->patch_bg_b,
                        new_txt, chosen_family, bold, italic, fsize, r, g, b,
                        next_pdf, err);
                }

                if (ok && !next_pdf.empty()) {
                    st->undo_stack.push_back(std::move(st->cur_pdf));
                    st->redo_stack.clear();
                    st->cur_pdf = std::move(next_pdf);
                    st->dirty = true;
                    refresh_editor_page(st);
                    SetWindowTextW(st->lbl_status, L"Edit applied! Drag any text to move, Ctrl+Z to undo, or Save PDF.");
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Edit Text Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_ED_UNDO && code == BN_CLICKED && !st->undo_stack.empty()) {
                st->redo_stack.push_back(std::move(st->cur_pdf));
                st->cur_pdf = std::move(st->undo_stack.back());
                st->undo_stack.pop_back();
                st->dirty = !st->undo_stack.empty();
                refresh_editor_page(st);
                SetWindowTextW(st->lbl_status, L"Undid last action (Ctrl+Y to redo).");
                return 0;
            }

            if (id == ID_ED_REDO && code == BN_CLICKED && !st->redo_stack.empty()) {
                st->undo_stack.push_back(std::move(st->cur_pdf));
                st->cur_pdf = std::move(st->redo_stack.back());
                st->redo_stack.pop_back();
                st->dirty = true;
                refresh_editor_page(st);
                SetWindowTextW(st->lbl_status, L"Redid action.");
                return 0;
            }

            if (id == ID_ED_SAVE && code == BN_CLICKED) {
                std::string err;
                if (write_bytes_atomic(st->orig_path, st->cur_pdf.data(), st->cur_pdf.size(), err)) {
                    st->dirty = false;
                    st->outcome.saved = true;
                    st->outcome.saved_path = st->orig_path;
                    st->outcome.status_message = "Saved edited PDF text successfully.";
                    SetWindowTextW(st->lbl_status, L"Saved directly to original PDF!");
                    MessageBoxW(hwnd, (L"Saved text edits to:\n" + st->orig_path).c_str(), L"Saved", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Save Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_ED_SAVE_AS && code == BN_CLICKED) {
                fs::path p(st->orig_path);
                std::wstring sug = (p.parent_path() / (p.stem().wstring() + L"_edited.pdf")).wstring();
                wchar_t buf[MAX_PATH]{};
                wcsncpy_s(buf, MAX_PATH, sug.c_str(), _TRUNCATE);
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"PDF Files (*.pdf)\0*.pdf\0";
                ofn.lpstrFile = buf;
                ofn.nMaxFile = MAX_PATH;
                ofn.lpstrDefExt = L"pdf";
                ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
                if (GetSaveFileNameW(&ofn)) {
                    std::string err;
                    if (write_bytes_atomic(buf, st->cur_pdf.data(), st->cur_pdf.size(), err)) {
                        st->dirty = false;
                        st->outcome.saved = true;
                        st->outcome.saved_path = buf;
                        st->outcome.status_message = "Saved edited PDF copy.";
                        SetWindowTextW(st->lbl_status, L"Saved edited copy!");
                        MessageBoxW(hwnd, (std::wstring(L"Saved edited PDF to:\n") + buf).c_str(), L"Saved", MB_OK | MB_ICONINFORMATION);
                    } else {
                        MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Save Error", MB_OK | MB_ICONERROR);
                    }
                }
                return 0;
            }

            if (id == ID_ED_CLOSE && code == BN_CLICKED) {
                SendMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            break;
        }

        case WM_CLOSE: {
            if (st && st->dirty) {
                if (MessageBoxW(hwnd, L"You have unsaved text edits. Close without saving?",
                                L"Unsaved Edits", MB_YESNO | MB_ICONWARNING) != IDYES) {
                    return 0;
                }
            }
            if (st) {
                if (st->hbmp) { DeleteObject(st->hbmp); st->hbmp = nullptr; }
                st->done = true;
            }
            DestroyWindow(hwnd);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

PdfTextEditOutcome show_pdf_text_editor_dialog(
    HWND parent,
    HINSTANCE hInstance,
    HFONT ui_font,
    const std::wstring& pdf_path,
    int initial_page_0based) {

    PdfTextEditOutcome empty_out;
    EditorState st;
    st.hInst = hInstance;
    st.font = ui_font;
    st.orig_path = pdf_path;
    st.page_idx = (std::max)(0, initial_page_0based);

    if (!read_bytes(pdf_path, st.cur_pdf) || st.cur_pdf.empty()) {
        MessageBoxW(parent, L"Could not open the selected PDF file for editing.", L"Edit PDF Text", MB_OK | MB_ICONERROR);
        return empty_out;
    }

    static bool reg = false;
    const wchar_t* kCls = L"DocVaultPdfTextEditorDlgClass";
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = editor_dlg_proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        reg = true;
    }

    const int dlg_w = 1072;
    const int dlg_h = 758;
    RECT pr{};
    GetWindowRect(parent, &pr);
    int x = (std::max)(10, static_cast<int>(pr.left + ((pr.right - pr.left) - dlg_w) / 2));
    int y = (std::max)(10, static_cast<int>(pr.top + ((pr.bottom - pr.top) - dlg_h) / 2));

    std::wstring title = L"Edit PDF Text (Keep Original Font) — " + fs::path(pdf_path).filename().wstring();
    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kCls, title.c_str(),
                                WS_CAPTION | WS_SYSMENU | WS_POPUP | WS_VISIBLE,
                                x, y, dlg_w, dlg_h, parent, nullptr, hInstance, &st);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_MOUSEWHEEL && st.canvas) {
            POINT pt{ GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam) };
            if (WindowFromPoint(pt) == st.canvas) {
                SendMessageW(st.canvas, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
                continue;
            }
        }
        if (msg.message == WM_KEYDOWN) {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(hDlg, WM_CLOSE, 0, 0);
                continue;
            }
            if (ctrl && (msg.wParam == 'Z' || msg.wParam == 'z')) {
                HWND foc = GetFocus();
                bool edit_can_undo = (foc == st.edt_text || foc == st.edt_size) &&
                                     (SendMessageW(foc, EM_CANUNDO, 0, 0) != 0);
                if (shift) {
                    SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(ID_ED_REDO, BN_CLICKED), 0);
                    continue;
                }
                if (!edit_can_undo) {
                    SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(ID_ED_UNDO, BN_CLICKED), 0);
                    continue;
                }
            }
            if (ctrl && (msg.wParam == 'Y' || msg.wParam == 'y')) {
                SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(ID_ED_REDO, BN_CLICKED), 0);
                continue;
            }
            if (ctrl && (msg.wParam == 'S' || msg.wParam == 's')) {
                SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(ID_ED_SAVE, BN_CLICKED), 0);
                continue;
            }
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
    return st.outcome;
}

} // namespace docvault

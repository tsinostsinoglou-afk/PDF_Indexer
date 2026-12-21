#include "pdf_tools.h"
#include "pdf_enhance.h"
#include "pdf_ocr.h"
#include "text_utils.h"

#include <windows.h>
#include <bcrypt.h>
#include <objidl.h>
#include <wincodec.h>

#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_flatten.h>
#include <fpdf_ppo.h>
#include <fpdf_save.h>
#include <fpdf_text.h>
#include <fpdf_transformpage.h>
#include <fpdfview.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <queue>
#include <sstream>

namespace docvault {

namespace fs = std::filesystem;

namespace {

// -----------------------------------------------------------------------------
// Low-level PDFium / File / WIC / Font helpers
// -----------------------------------------------------------------------------
struct PdfMemWriter : FPDF_FILEWRITE {
    std::vector<uint8_t> data;
    static int WriteBlockImpl(FPDF_FILEWRITE* self, const void* buf, unsigned long size) {
        auto* w = static_cast<PdfMemWriter*>(self);
        const auto* bytes = static_cast<const uint8_t*>(buf);
        w->data.insert(w->data.end(), bytes, bytes + size);
        return 1;
    }
    PdfMemWriter() {
        version = 1;
        WriteBlock = &PdfMemWriter::WriteBlockImpl;
    }
};

struct PdfMemAccess : FPDF_FILEACCESS {
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    static int GetBlockImpl(void* param, unsigned long position, unsigned char* pBuf, unsigned long size) {
        auto* a = static_cast<PdfMemAccess*>(param);
        if (!a || position > a->len || size > a->len - position) return 0;
        std::memcpy(pBuf, a->ptr + position, size);
        return 1;
    }
    PdfMemAccess(const uint8_t* data, size_t size) : ptr(data), len(size) {
        m_FileLen = static_cast<unsigned long>(size);
        m_GetBlock = &PdfMemAccess::GetBlockImpl;
        m_Param = this;
    }
};

bool write_file_atomic(const std::wstring& path, const void* data, size_t len, std::string& out_error) {
    fs::path target(path);
    std::error_code ec;
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
    }

    std::wstring lp = to_win32_long_path(path);
    std::wstring tmp = lp + L".dvtmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        out_error = "Could not create output file: " + wide_to_utf8(path);
        return false;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t rem = len;
    bool ok = true;
    while (rem > 0) {
        DWORD chunk = static_cast<DWORD>((std::min<size_t>)(rem, 4 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        p += written;
        rem -= written;
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        out_error = "Failed writing output bytes.";
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), lp.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        out_error = "Failed saving output file (close the PDF if it is open in another viewer).";
        return false;
    }
    return true;
}

bool save_pdf_doc(FPDF_DOCUMENT doc, const std::wstring& out_path, FPDF_DWORD flags, int version, std::string& out_error) {
    PdfMemWriter writer;
    FPDF_BOOL ok = (version > 0)
        ? FPDF_SaveWithVersion(doc, &writer, flags, version)
        : FPDF_SaveAsCopy(doc, &writer, flags);
    if (!ok || writer.data.empty()) {
        out_error = "PDFium failed to serialize PDF document.";
        return false;
    }
    return write_file_atomic(out_path, writer.data.data(), writer.data.size(), out_error);
}

const std::vector<uint8_t>& get_system_unicode_ttf() {
    static std::vector<uint8_t> cached;
    static std::once_flag once;
    std::call_once(once, []() {
        const wchar_t* candidates[] = {
            L"C:\\Windows\\Fonts\\arial.ttf",
            L"C:\\Windows\\Fonts\\segoeui.ttf",
            L"C:\\Windows\\Fonts\\tahoma.ttf",
            L"C:\\Windows\\Fonts\\calibri.ttf"
        };
        for (const wchar_t* path : candidates) {
            if (read_file_bytes(path, cached) && !cached.empty()) break;
        }
    });
    return cached;
}

std::wstring make_tool_temp_bmp(int tag) {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    wchar_t fn[128]{};
    static std::atomic<uint64_t> seq{ 0 };
    swprintf_s(fn, L"docvault_tool_%lu_%llu_%d.bmp", GetCurrentProcessId(), seq.fetch_add(1) + 1, tag);
    return std::wstring(temp_dir) + fn;
}

struct RenderedPageBgr {
    int width = 0;
    int height = 0;
    int stride = 0;
    double page_w_pt = 0.0;
    double page_h_pt = 0.0;
    std::vector<uint8_t> pixels; // top-down BGR24
};

// Caller must hold pdfium_global_mutex()
bool render_page_bgr_locked(FPDF_DOCUMENT doc, int page_index, int dpi, int max_dim, RenderedPageBgr& out) {
    FPDF_PAGE page = FPDF_LoadPage(doc, page_index);
    if (!page) return false;

    double pt_w = FPDF_GetPageWidth(page);
    double pt_h = FPDF_GetPageHeight(page);
    if (pt_w <= 0.0 || pt_h <= 0.0) {
        FPDF_ClosePage(page);
        return false;
    }

    double scale = static_cast<double>((std::clamp)(dpi, 72, 350)) / 72.0;
    int w = static_cast<int>(std::lround(pt_w * scale));
    int h = static_cast<int>(std::lround(pt_h * scale));
    if (w > max_dim || h > max_dim) {
        double r = static_cast<double>(max_dim) / static_cast<double>((std::max)(w, h));
        w = static_cast<int>(std::lround(w * r));
        h = static_cast<int>(std::lround(h * r));
    }
    w = (std::max)(w, 64);
    h = (std::max)(h, 64);

    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGR, nullptr, 0);
    if (!bmp) {
        FPDF_ClosePage(page);
        return false;
    }

    FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);
    FPDF_RenderPageBitmap(bmp, page, 0, 0, w, h, 0, FPDF_ANNOT | FPDF_PRINTING);

    int src_stride = FPDFBitmap_GetStride(bmp);
    const uint8_t* src = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp));

    out.width = w;
    out.height = h;
    out.stride = src_stride;
    out.page_w_pt = pt_w;
    out.page_h_pt = pt_h;
    out.pixels.assign(src, src + static_cast<size_t>(src_stride) * static_cast<size_t>(h));

    FPDFBitmap_Destroy(bmp);
    FPDF_ClosePage(page);
    return true;
}

bool write_bgr_as_bmp(const RenderedPageBgr& img, const std::wstring& path) {
    int row_bytes = img.width * 3;
    int bmp_stride = (row_bytes + 3) & ~3;
    uint32_t pixel_bytes = static_cast<uint32_t>(bmp_stride) * static_cast<uint32_t>(img.height);
    uint32_t total = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + pixel_bytes;

    std::vector<uint8_t> buf(total, 0);
    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = total;

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = img.width;
    bih.biHeight = img.height;
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = pixel_bytes;

    std::memcpy(buf.data(), &bfh, sizeof(bfh));
    std::memcpy(buf.data() + sizeof(bfh), &bih, sizeof(bih));

    uint8_t* dst = buf.data() + bfh.bfOffBits;
    for (int y = 0; y < img.height; ++y) {
        const uint8_t* srow = img.pixels.data() + static_cast<size_t>(img.height - 1 - y) * static_cast<size_t>(img.stride);
        uint8_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(bmp_stride);
        std::memcpy(drow, srow, static_cast<size_t>(row_bytes));
    }

    std::string dummy;
    return write_file_atomic(path, buf.data(), buf.size(), dummy);
}

// Encode top-down BGR24 buffer to JPEG or PNG in memory via Windows Imaging Component (WIC)
bool encode_bgr_wic(
    const uint8_t* bgr_data,
    int width,
    int height,
    int stride,
    bool as_png,
    float jpeg_quality,
    bool grayscale,
    std::vector<uint8_t>& out_bytes) {

    out_bytes.clear();
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(co_hr);

    IWICImagingFactory* factory = nullptr;
    IStream* mem_stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* props = nullptr;

    auto cleanup = [&]() {
        if (props) props->Release();
        if (frame) frame->Release();
        if (encoder) encoder->Release();
        if (mem_stream) mem_stream->Release();
        if (factory) factory->Release();
        if (need_uninit) CoUninitialize();
    };

    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        cleanup();
        return false;
    }
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream))) {
        cleanup();
        return false;
    }
    if (FAILED(factory->CreateEncoder(as_png ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg, nullptr, &encoder))) {
        cleanup();
        return false;
    }
    if (FAILED(encoder->Initialize(mem_stream, WICBitmapEncoderNoCache))) {
        cleanup();
        return false;
    }
    if (FAILED(encoder->CreateNewFrame(&frame, &props))) {
        cleanup();
        return false;
    }

    if (!as_png && props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = (std::clamp)(jpeg_quality, 0.15f, 0.98f);
        props->Write(1, &opt, &var);
    }

    if (FAILED(frame->Initialize(props))) {
        cleanup();
        return false;
    }
    if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) {
        cleanup();
        return false;
    }

    std::vector<uint8_t> gray_buf;
    const uint8_t* src_ptr = bgr_data;
    UINT src_stride = static_cast<UINT>(stride);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;

    if (grayscale) {
        fmt = GUID_WICPixelFormat8bppGray;
        src_stride = static_cast<UINT>(width);
        gray_buf.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
        for (int y = 0; y < height; ++y) {
            const uint8_t* srow = bgr_data + static_cast<size_t>(y) * static_cast<size_t>(stride);
            uint8_t* drow = gray_buf.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
            for (int x = 0; x < width; ++x) {
                int b = srow[x * 3 + 0];
                int g = srow[x * 3 + 1];
                int r = srow[x * 3 + 2];
                drow[x] = static_cast<uint8_t>((r * 77 + g * 150 + b * 29) >> 8);
            }
        }
        src_ptr = gray_buf.data();
    }

    WICPixelFormatGUID target_fmt = fmt;
    if (FAILED(frame->SetPixelFormat(&target_fmt))) {
        cleanup();
        return false;
    }

    // If encoder insisted on 24bppBGR even for grayscale, feed 24bpp gray-tinted BGR
    std::vector<uint8_t> bgr_gray_fallback;
    if (grayscale && target_fmt != GUID_WICPixelFormat8bppGray) {
        bgr_gray_fallback.resize(static_cast<size_t>(width) * 3 * static_cast<size_t>(height));
        for (int y = 0; y < height; ++y) {
            const uint8_t* grow = gray_buf.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
            uint8_t* drow = bgr_gray_fallback.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 3;
            for (int x = 0; x < width; ++x) {
                uint8_t v = grow[x];
                drow[x * 3 + 0] = v;
                drow[x * 3 + 1] = v;
                drow[x * 3 + 2] = v;
            }
        }
        src_ptr = bgr_gray_fallback.data();
        src_stride = static_cast<UINT>(width * 3);
    }

    if (FAILED(frame->WritePixels(static_cast<UINT>(height), src_stride,
                                  src_stride * static_cast<UINT>(height),
                                  const_cast<BYTE*>(src_ptr)))) {
        cleanup();
        return false;
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        cleanup();
        return false;
    }

    HGLOBAL hMem = nullptr;
    if (SUCCEEDED(GetHGlobalFromStream(mem_stream, &hMem)) && hMem) {
        STATSTG stat{};
        if (SUCCEEDED(mem_stream->Stat(&stat, STATFLAG_NONAME))) {
            SIZE_T sz = static_cast<SIZE_T>(stat.cbSize.QuadPart);
            void* p = GlobalLock(hMem);
            if (p && sz > 0) {
                out_bytes.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + sz);
                GlobalUnlock(hMem);
            }
        }
    }

    cleanup();
    return !out_bytes.empty();
}

// Decode any image (JPEG/PNG/BMP/WebP) from memory via WIC into BGR24 + dimensions
bool decode_image_wic(const std::vector<uint8_t>& blob, RenderedPageBgr& out) {
    if (blob.empty()) return false;
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(co_hr);

    IWICImagingFactory* factory = nullptr;
    IWICStream* wic_stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;

    auto cleanup = [&]() {
        if (conv) conv->Release();
        if (frame) frame->Release();
        if (decoder) decoder->Release();
        if (wic_stream) wic_stream->Release();
        if (factory) factory->Release();
        if (need_uninit) CoUninitialize();
    };

    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        cleanup();
        return false;
    }
    if (FAILED(factory->CreateStream(&wic_stream)) ||
        FAILED(wic_stream->InitializeFromMemory(const_cast<BYTE*>(blob.data()), static_cast<DWORD>(blob.size())))) {
        cleanup();
        return false;
    }
    if (FAILED(factory->CreateDecoderFromStream(wic_stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame))) {
        cleanup();
        return false;
    }
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (w == 0 || h == 0) {
        cleanup();
        return false;
    }

    if (FAILED(factory->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        cleanup();
        return false;
    }

    int stride = static_cast<int>(w) * 3;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.stride = stride;
    out.pixels.resize(static_cast<size_t>(stride) * static_cast<size_t>(h));

    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(out.pixels.size()), out.pixels.data()))) {
        cleanup();
        return false;
    }

    cleanup();
    return true;
}

// Caller must hold pdfium_global_mutex()
bool append_jpeg_page_locked(FPDF_DOCUMENT doc, int page_idx, const std::vector<uint8_t>& jpeg, double page_w_pt, double page_h_pt) {
    FPDF_PAGE page = FPDFPage_New(doc, page_idx, page_w_pt, page_h_pt);
    if (!page) return false;

    FPDF_PAGEOBJECT img = FPDFPageObj_NewImageObj(doc);
    if (!img) {
        FPDF_ClosePage(page);
        return false;
    }

    PdfMemAccess access(jpeg.data(), jpeg.size());
    if (!FPDFImageObj_LoadJpegFileInline(&page, 1, img, &access)) {
        FPDFPageObj_Destroy(img);
        FPDF_ClosePage(page);
        return false;
    }

    FPDFImageObj_SetMatrix(img, page_w_pt, 0.0, 0.0, page_h_pt, 0.0, 0.0);
    FPDFPage_InsertObject(page, img);
    FPDFPage_GenerateContent(page);
    FPDF_ClosePage(page);
    return true;
}

bool is_bgr_image_blank(const RenderedPageBgr& img, int threshold, double white_percent) {
    if (img.width <= 0 || img.height <= 0 || img.pixels.empty()) return true;
    int cutoff = (std::clamp)(255 - threshold, 0, 255);
    int64_t white = 0;
    int64_t total = static_cast<int64_t>(img.width) * static_cast<int64_t>(img.height);
    for (int y = 0; y < img.height; ++y) {
        const uint8_t* row = img.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(img.stride);
        for (int x = 0; x < img.width; ++x) {
            if (row[x * 3 + 0] >= cutoff && row[x * 3 + 1] >= cutoff && row[x * 3 + 2] >= cutoff) {
                ++white;
            }
        }
    }
    double pct = (static_cast<double>(white) / static_cast<double>(total)) * 100.0;
    return pct >= white_percent;
}

std::string csv_escape(const std::string& field) {
    bool needs_quotes = false;
    for (char c : field) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) return field;
    std::string out = "\"";
    for (char c : field) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::string sanitize_filename_segment(const std::string& utf8, size_t max_chars) {
    std::wstring w = utf8_to_wide(utf8);
    std::wstring out;
    const std::wstring illegal = L"<>:\"/\\|?*";
    bool prev_sep = false;
    for (wchar_t ch : w) {
        if (ch < 0x20 || illegal.find(ch) != std::wstring::npos) {
            if (!prev_sep && !out.empty()) {
                out.push_back(L'_');
                prev_sep = true;
            }
            continue;
        }
        if (ch == L' ' || ch == L'\t') {
            if (!prev_sep && !out.empty()) {
                out.push_back(L'_');
                prev_sep = true;
            }
            continue;
        }
        out.push_back(ch);
        prev_sep = false;
        if (out.size() >= max_chars) break;
    }
    while (!out.empty() && (out.back() == L'_' || out.back() == L'.' || out.back() == L'-')) {
        out.pop_back();
    }
    return wide_to_utf8(out);
}

// -----------------------------------------------------------------------------
// Pure Native C++ PDF 1.4 Standard Security Handler (128-bit RC4, V=2, R=3)
// Uses Windows BCrypt MD5 + standard RC4 — zero external dependencies!
// -----------------------------------------------------------------------------
bool md5_bytes(const uint8_t* data, size_t len, uint8_t out16[16]) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = false;
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
            BCryptFinishHash(hHash, out16, 16, 0) == 0) {
            ok = true;
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

void rc4_transform(const uint8_t* key, size_t key_len, const uint8_t* in, uint8_t* out, size_t len) {
    uint8_t S[256];
    for (int i = 0; i < 256; ++i) S[i] = static_cast<uint8_t>(i);
    uint8_t j = 0;
    for (int i = 0; i < 256; ++i) {
        j = static_cast<uint8_t>(j + S[i] + key[i % key_len]);
        std::swap(S[i], S[j]);
    }
    uint8_t i = 0;
    j = 0;
    for (size_t k = 0; k < len; ++k) {
        i = static_cast<uint8_t>(i + 1);
        j = static_cast<uint8_t>(j + S[i]);
        std::swap(S[i], S[j]);
        out[k] = in[k] ^ S[static_cast<uint8_t>(S[i] + S[j])];
    }
}

std::string bytes_to_hex_upper(const uint8_t* b, size_t len) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(b[i] >> 4) & 0xF]);
        out.push_back(kHex[b[i] & 0xF]);
    }
    return out;
}

void pad_pdf_password(const std::string& pwd, uint8_t out32[32]) {
    static const uint8_t kPad[32] = {
        0x28,0xBF,0x4E,0x5E,0x4E,0x75,0x8A,0x41,0x64,0x00,0x4E,0x56,0xFF,0xFA,0x01,0x08,
        0x2E,0x2E,0x00,0xB6,0xD0,0x68,0x3E,0x80,0x2F,0x0C,0xA9,0xFE,0x64,0x53,0x69,0x7A
    };
    size_t n = (std::min<size_t>)(pwd.size(), 32);
    if (n > 0) std::memcpy(out32, pwd.data(), n);
    if (n < 32) std::memcpy(out32 + n, kPad, 32 - n);
}

bool encrypt_pdf14_buffer_rc4_128(
    const std::vector<uint8_t>& plain_pdf,
    const std::string& user_pwd,
    const std::string& owner_pwd,
    std::vector<uint8_t>& out_pdf,
    std::string& out_error,
    int32_t P_val = -4) {

    std::string src(reinterpret_cast<const char*>(plain_pdf.data()), plain_pdf.size());

    // Locate classic PDF 1.4 xref & trailer
    size_t startxref_pos = src.rfind("startxref");
    size_t trailer_pos = (startxref_pos != std::string::npos) ? src.rfind("trailer", startxref_pos) : std::string::npos;
    size_t xref_pos = (trailer_pos != std::string::npos) ? src.rfind("xref", trailer_pos) : std::string::npos;
    if (xref_pos == std::string::npos || trailer_pos == std::string::npos) {
        out_error = "Could not locate PDF 1.4 xref table for encryption.";
        return false;
    }

    // Parse trailer dictionary (/Size, /Root, /Info)
    size_t td_start = src.find("<<", trailer_pos);
    size_t td_end = src.find(">>", td_start);
    if (td_start == std::string::npos || td_end == std::string::npos) {
        out_error = "Malformed PDF trailer dictionary.";
        return false;
    }
    std::string trailer_dict = src.substr(td_start + 2, td_end - (td_start + 2));

    // Generate deterministic 16-byte document ID via MD5 of content + timestamp
    uint8_t doc_id[16]{};
    {
        std::vector<uint8_t> seed;
        size_t take = (std::min<size_t>)(plain_pdf.size(), 4096);
        seed.insert(seed.end(), plain_pdf.begin(), plain_pdf.begin() + take);
        ULONGLONG ticks = GetTickCount64();
        const auto* tp = reinterpret_cast<const uint8_t*>(&ticks);
        seed.insert(seed.end(), tp, tp + sizeof(ticks));
        if (!md5_bytes(seed.data(), seed.size(), doc_id)) {
            out_error = "MD5 provider failed.";
            return false;
        }
    }

    // Step 1: Compute /O (32 bytes, Algorithm 3, R=3)
    uint8_t owner_pad[32], user_pad[32];
    pad_pdf_password(owner_pwd.empty() ? user_pwd : owner_pwd, owner_pad);
    pad_pdf_password(user_pwd, user_pad);

    uint8_t o_key[16]{};
    md5_bytes(owner_pad, 32, o_key);
    for (int i = 0; i < 50; ++i) md5_bytes(o_key, 16, o_key);

    uint8_t O_val[32];
    std::memcpy(O_val, user_pad, 32);
    for (int i = 0; i < 20; ++i) {
        uint8_t tk[16];
        for (int k = 0; k < 16; ++k) tk[k] = static_cast<uint8_t>(o_key[k] ^ i);
        rc4_transform(tk, 16, O_val, O_val, 32);
    }

    // Step 2: Compute 16-byte File Encryption Key (Algorithm 2, R=3)
    std::vector<uint8_t> key_in;
    key_in.insert(key_in.end(), user_pad, user_pad + 32);
    key_in.insert(key_in.end(), O_val, O_val + 32);
    uint8_t p_le[4] = {
        static_cast<uint8_t>(P_val & 0xFF),
        static_cast<uint8_t>((P_val >> 8) & 0xFF),
        static_cast<uint8_t>((P_val >> 16) & 0xFF),
        static_cast<uint8_t>((P_val >> 24) & 0xFF)
    };
    key_in.insert(key_in.end(), p_le, p_le + 4);
    key_in.insert(key_in.end(), doc_id, doc_id + 16);

    uint8_t file_key[16]{};
    md5_bytes(key_in.data(), key_in.size(), file_key);
    for (int i = 0; i < 50; ++i) md5_bytes(file_key, 16, file_key);

    // Step 3: Compute /U (32 bytes, Algorithm 5, R=3)
    uint8_t pad_plus_id[48];
    pad_pdf_password("", pad_plus_id); // first 32 bytes = standard padding string
    std::memcpy(pad_plus_id + 32, doc_id, 16);
    uint8_t u_hash[16]{};
    md5_bytes(pad_plus_id, 48, u_hash);
    for (int i = 0; i < 20; ++i) {
        uint8_t tk[16];
        for (int k = 0; k < 16; ++k) tk[k] = static_cast<uint8_t>(file_key[k] ^ i);
        rc4_transform(tk, 16, u_hash, u_hash, 16);
    }
    uint8_t U_val[32]{};
    std::memcpy(U_val, u_hash, 16);

    // Step 4: Parse all indirect objects before xref, encrypt their streams & strings, rebuild xref
    struct PdfObj {
        int num = 0;
        int gen = 0;
        std::string body;
    };
    std::map<int, PdfObj> objects;
    int max_obj_num = 0;

    // Parse existing xref offsets to find every live object cleanly
    {
        std::istringstream xss(src.substr(xref_pos + 4, trailer_pos - (xref_pos + 4)));
        int start_num = 0, count = 0;
        while (xss >> start_num >> count) {
            for (int i = 0; i < count; ++i) {
                long long offset = 0;
                int gen = 0;
                char type = 'f';
                if (!(xss >> offset >> gen >> type)) break;
                int obj_num = start_num + i;
                if (obj_num > max_obj_num) max_obj_num = obj_num;
                if (type == 'n' && offset > 0 && static_cast<size_t>(offset) < xref_pos) {
                    size_t pos = static_cast<size_t>(offset);
                    size_t obj_kw = src.find("obj", pos);
                    if (obj_kw == std::string::npos || obj_kw > pos + 32) continue;
                    size_t body_start = obj_kw + 3;
                    if (body_start < src.size() && src[body_start] == '\r') ++body_start;
                    if (body_start < src.size() && src[body_start] == '\n') ++body_start;
                    size_t endobj = src.find("endobj", body_start);
                    if (endobj == std::string::npos || endobj > xref_pos) continue;
                    objects[obj_num] = PdfObj{ obj_num, gen, src.substr(body_start, endobj - body_start) };
                }
            }
        }
    }

    if (objects.empty()) {
        out_error = "No PDF indirect objects found for encryption.";
        return false;
    }

    auto derive_obj_key = [&](int obj_num, int gen, uint8_t out_key[16]) {
        uint8_t buf[21];
        std::memcpy(buf, file_key, 16);
        buf[16] = static_cast<uint8_t>(obj_num & 0xFF);
        buf[17] = static_cast<uint8_t>((obj_num >> 8) & 0xFF);
        buf[18] = static_cast<uint8_t>((obj_num >> 16) & 0xFF);
        buf[19] = static_cast<uint8_t>(gen & 0xFF);
        buf[20] = static_cast<uint8_t>((gen >> 8) & 0xFF);
        md5_bytes(buf, 21, out_key);
    };

    auto encrypt_obj_body = [&](const std::string& body, const uint8_t obj_key[16]) -> std::string {
        // Split dictionary/non-stream part vs stream payload if present
        size_t stream_kw = std::string::npos;
        size_t i = 0;
        std::string out;
        out.reserve(body.size() + 32);

        // Encrypt literal strings (...) and hex strings <...> outside streams
        while (i < body.size()) {
            // Check for stream keyword at dictionary end
            if (body.compare(i, 6, "stream") == 0 &&
                (i == 0 || body[i - 1] == '\n' || body[i - 1] == '\r' || body[i - 1] == ' ' || body[i - 1] == '>') &&
                i + 6 < body.size() && (body[i + 6] == '\n' || body[i + 6] == '\r')) {
                stream_kw = i;
                break;
            }

            if (body[i] == '<' && i + 1 < body.size() && body[i + 1] == '<') {
                out += "<<";
                i += 2;
            } else if (body[i] == '>' && i + 1 < body.size() && body[i + 1] == '>') {
                out += ">>";
                i += 2;
            } else if (body[i] == '<') {
                size_t close = body.find('>', i + 1);
                if (close == std::string::npos) {
                    out.push_back(body[i++]);
                    continue;
                }
                std::string hex = body.substr(i + 1, close - i - 1);
                std::vector<uint8_t> raw;
                int hi = -1;
                for (char ch : hex) {
                    int v = -1;
                    if (ch >= '0' && ch <= '9') v = ch - '0';
                    else if (ch >= 'a' && ch <= 'f') v = 10 + (ch - 'a');
                    else if (ch >= 'A' && ch <= 'F') v = 10 + (ch - 'A');
                    if (v >= 0) {
                        if (hi < 0) hi = v;
                        else { raw.push_back(static_cast<uint8_t>((hi << 4) | v)); hi = -1; }
                    }
                }
                if (hi >= 0) raw.push_back(static_cast<uint8_t>(hi << 4));
                if (!raw.empty()) rc4_transform(obj_key, 16, raw.data(), raw.data(), raw.size());
                out.push_back('<');
                out += bytes_to_hex_upper(raw.data(), raw.size());
                out.push_back('>');
                i = close + 1;
            } else if (body[i] == '(') {
                ++i;
                std::vector<uint8_t> raw;
                int parens = 1;
                while (i < body.size() && parens > 0) {
                    char c = body[i++];
                    if (c == '\\' && i < body.size()) {
                        char e = body[i++];
                        if (e == 'n') raw.push_back('\n');
                        else if (e == 'r') raw.push_back('\r');
                        else if (e == 't') raw.push_back('\t');
                        else if (e == 'b') raw.push_back('\b');
                        else if (e == 'f') raw.push_back('\f');
                        else if (e >= '0' && e <= '7') {
                            int val = e - '0';
                            for (int d = 0; d < 2 && i < body.size() && body[i] >= '0' && body[i] <= '7'; ++d) {
                                val = (val << 3) | (body[i++] - '0');
                            }
                            raw.push_back(static_cast<uint8_t>(val & 0xFF));
                        } else if (e == '\r') {
                            if (i < body.size() && body[i] == '\n') ++i;
                        } else if (e == '\n') {
                            // line continuation
                        } else {
                            raw.push_back(static_cast<uint8_t>(e));
                        }
                    } else if (c == '(') {
                        ++parens;
                        raw.push_back('(');
                    } else if (c == ')') {
                        --parens;
                        if (parens > 0) raw.push_back(')');
                    } else {
                        raw.push_back(static_cast<uint8_t>(c));
                    }
                }
                if (!raw.empty()) rc4_transform(obj_key, 16, raw.data(), raw.data(), raw.size());
                out.push_back('<');
                out += bytes_to_hex_upper(raw.data(), raw.size());
                out.push_back('>');
            } else {
                out.push_back(body[i++]);
            }
        }

        if (stream_kw != std::string::npos) {
            size_t data_start = stream_kw + 6;
            if (data_start < body.size() && body[data_start] == '\r' &&
                data_start + 1 < body.size() && body[data_start + 1] == '\n') {
                data_start += 2;
            } else if (data_start < body.size() && body[data_start] == '\n') {
                data_start += 1;
            }
            size_t endstream = body.rfind("endstream");
            if (endstream != std::string::npos && endstream >= data_start) {
                size_t data_end = endstream;
                if (data_end > data_start && body[data_end - 1] == '\n') --data_end;
                if (data_end > data_start && body[data_end - 1] == '\r') --data_end;
                size_t slen = data_end - data_start;
                std::vector<uint8_t> enc(slen);
                if (slen > 0) {
                    rc4_transform(obj_key, 16,
                                  reinterpret_cast<const uint8_t*>(body.data() + data_start),
                                  enc.data(), slen);
                }
                out += body.substr(stream_kw, data_start - stream_kw);
                out.append(reinterpret_cast<const char*>(enc.data()), enc.size());
                out += body.substr(data_end);
            } else {
                out += body.substr(stream_kw);
            }
        }
        return out;
    };

    // Assemble encrypted PDF 1.4
    std::string result = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
    int encrypt_obj_num = max_obj_num + 1;
    std::vector<size_t> new_offsets(static_cast<size_t>(encrypt_obj_num) + 1, 0);

    for (const auto& [num, obj] : objects) {
        new_offsets[static_cast<size_t>(num)] = result.size();
        uint8_t obj_key[16]{};
        derive_obj_key(num, obj.gen, obj_key);
        std::string enc_body = encrypt_obj_body(obj.body, obj_key);
        result += std::to_string(num) + " " + std::to_string(obj.gen) + " obj\n" + enc_body;
        if (!result.empty() && result.back() != '\n') result.push_back('\n');
        result += "endobj\n";
    }

    // Add /Encrypt dictionary object (unencrypted)
    new_offsets[static_cast<size_t>(encrypt_obj_num)] = result.size();
    result += std::to_string(encrypt_obj_num) + " 0 obj\n<< /Filter /Standard /V 2 /R 3 /Length 128 /P " +
              std::to_string(P_val) + " /O <" + bytes_to_hex_upper(O_val, 32) + "> /U <" +
              bytes_to_hex_upper(U_val, 32) + "> >>\nendobj\n";

    // Write clean xref table
    size_t new_xref_pos = result.size();
    int total_size = encrypt_obj_num + 1;
    result += "xref\n0 " + std::to_string(total_size) + "\n";
    result += "0000000000 65535 f \n";
    for (int i = 1; i < total_size; ++i) {
        char entry[32];
        if (new_offsets[static_cast<size_t>(i)] > 0) {
            std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", new_offsets[static_cast<size_t>(i)]);
        } else {
            std::snprintf(entry, sizeof(entry), "0000000000 65535 f \n");
        }
        result += entry;
    }

    // Clean trailer: strip old /Size, /Encrypt, /ID, /Prev and inject updated ones
    auto strip_key = [&](std::string& td, const std::string& key) {
        size_t p = td.find(key);
        if (p == std::string::npos) return;
        size_t q = p + key.size();
        while (q < td.size() && td[q] == ' ') ++q;
        if (q < td.size() && td[q] == '[') {
            size_t e = td.find(']', q);
            if (e != std::string::npos) td.erase(p, e - p + 1);
        } else {
            while (q < td.size() && td[q] != '/' && td[q] != '\n' && td[q] != '\r') ++q;
            td.erase(p, q - p);
        }
    };
    strip_key(trailer_dict, "/Size");
    strip_key(trailer_dict, "/Encrypt");
    strip_key(trailer_dict, "/ID");
    strip_key(trailer_dict, "/Prev");

    std::string id_hex = bytes_to_hex_upper(doc_id, 16);
    result += "trailer\n<< " + trim(trailer_dict) +
              " /Size " + std::to_string(total_size) +
              " /Encrypt " + std::to_string(encrypt_obj_num) + " 0 R" +
              " /ID [<" + id_hex + "><" + id_hex + ">] >>\nstartxref\n" +
              std::to_string(new_xref_pos) + "\n%%EOF\n";

    out_pdf.assign(reinterpret_cast<const uint8_t*>(result.data()),
                   reinterpret_cast<const uint8_t*>(result.data()) + result.size());
    return true;
}

} // namespace

// =============================================================================
// 1. Make Searchable PDF (embeds invisible Unicode Greek+English OCR text layer)
//    Supports all 4 OCR engines: Tesseract TSV, PaddleOCR, Windows OCR, Hybrid
// =============================================================================
bool make_searchable_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    int& out_pages_ocrd,
    std::string& out_error,
    const SearchablePdfOptions* opts) {

    out_pages_ocrd = 0;
    SearchablePdfOptions eff;
    if (opts) {
        eff = *opts;
    } else {
        eff.engine = settings.ocr_engine;
        eff.dpi = (std::max)(settings.render_dpi, 260);
        eff.binarize = (eff.engine == OcrEngine::Tesseract);
        eff.force_reocr = false;
    }
    eff.dpi = (std::clamp)(eff.dpi, 144, 384);

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    const auto& font_ttf = get_system_unicode_ttf();
    if (font_ttf.empty()) {
        out_error = "Could not load Windows Arial/SegoeUI TrueType font for Unicode text layer.";
        return false;
    }

    ensure_pdfium_ready();
    FPDF_DOCUMENT doc = nullptr;
    int page_count = 0;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (!doc) {
            out_error = "PDFium could not open the PDF.";
            return false;
        }
        page_count = FPDF_GetPageCount(doc);
    }

    FPDF_FONT cid_font = nullptr;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        cid_font = FPDFText_LoadFont(doc, font_ttf.data(), static_cast<uint32_t>(font_ttf.size()),
                                     FPDF_FONT_TRUETYPE, TRUE);
    }
    if (!cid_font) {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_CloseDocument(doc);
        out_error = "Failed to load CID TrueType font into PDF.";
        return false;
    }

    bool all_ok = true;
    for (int i = 0; i < page_count; ++i) {
        if (cancel_flag.load()) {
            out_error = "Cancelled";
            all_ok = false;
            break;
        }

        bool has_text = false;
        RenderedPageBgr img;
        {
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            if (!eff.force_reocr) {
                FPDF_PAGE pg = FPDF_LoadPage(doc, i);
                if (pg) {
                    FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
                    if (tp) {
                        has_text = (FPDFText_CountChars(tp) >= 25);
                        FPDFText_ClosePage(tp);
                    }
                    FPDF_ClosePage(pg);
                }
            }
            if (!has_text) {
                render_page_bgr_locked(doc, i, eff.dpi, 3600, img);
            }
        }
        if (has_text || img.pixels.empty()) continue;

        RenderedPageBgr ocr_img = img;
        InverseTransform2D ocr_inv;
        bool ocr_deskewed = false;
        if (settings.ocr_preprocess_scans || eff.binarize) {
            ImageBgr src_b{ img.width, img.height, img.stride, img.pixels };
            ImageBgr proc_b;
            OcrPreprocessOptions popts;
            popts.deskew = settings.ocr_preprocess_scans;
            popts.denoise = false;
            popts.binarize = eff.binarize;
            if (preprocess_ocr_bgr(src_b, popts, proc_b, ocr_inv, ocr_deskewed) && ocr_deskewed) {
                ocr_img.width = proc_b.width;
                ocr_img.height = proc_b.height;
                ocr_img.stride = proc_b.stride;
                ocr_img.pixels = std::move(proc_b.pixels);
            }
        }

        std::wstring bmp_path = make_tool_temp_bmp(i + 1);
        if (!write_bgr_as_bmp(ocr_img, bmp_path)) continue;

        std::vector<OcrTextBox> boxes;
        int rot_deg = 0;
        std::string eng_lbl;
        std::string ocr_err;
        bool ocr_ok = ocr_image_boxes_with_engine(
            eff.engine, settings, bmp_path, ocr_img.width, ocr_img.height,
            false, cancel_flag, boxes, rot_deg, eng_lbl, ocr_err);
        DeleteFileW(bmp_path.c_str());

        if (ocr_ok && ocr_deskewed) {
            for (auto& b : boxes) {
                ocr_inv.map_norm_box(
                    static_cast<double>(ocr_img.width), static_cast<double>(ocr_img.height),
                    static_cast<double>(img.width), static_cast<double>(img.height),
                    b.x1, b.y1, b.x2, b.y2);
            }
        }

        if (!ocr_ok) {
            out_error = ocr_err;
            all_ok = false;
            break;
        }

        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
        if (pg) {
            for (const auto& b : boxes) {
                std::wstring wtxt = utf8_to_wide(b.text);
                if (wtxt.empty()) continue;

                double box_w_pt = (std::max)(0.004, b.x2 - b.x1) * img.page_w_pt;
                double box_h_pt = (std::max)(0.004, b.y2 - b.y1) * img.page_h_pt;
                float font_size = static_cast<float>((std::clamp)(box_h_pt * 0.88, 5.0, 72.0));

                FPDF_PAGEOBJECT tobj = FPDFPageObj_CreateTextObj(doc, cid_font, font_size);
                if (!tobj) continue;

                FPDFText_SetText(tobj, reinterpret_cast<FPDF_WIDESTRING>(wtxt.c_str()));
                FPDFTextObj_SetTextRenderMode(tobj, FPDF_TEXTRENDERMODE_INVISIBLE);

                // Stretch horizontally to match the exact word bounding box width tightly
                float l = 0, bt = 0, r = 0, t = 0;
                double sx = 1.0;
                if (FPDFPageObj_GetBounds(tobj, &l, &bt, &r, &t) && (r - l) > 0.5f) {
                    sx = (std::clamp)(box_w_pt / static_cast<double>(r - l), 0.30, 3.0);
                }

                double pdf_x = b.x1 * img.page_w_pt;
                double pdf_y = (1.0 - b.y2) * img.page_h_pt + box_h_pt * 0.12;
                FPDFPageObj_Transform(tobj, sx, 0.0, 0.0, 1.0, pdf_x, pdf_y);
                FPDFPage_InsertObject(pg, tobj);
            }
            FPDFPage_GenerateContent(pg);
            FPDF_ClosePage(pg);
            ++out_pages_ocrd;
        }
    }

    if (all_ok) {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        all_ok = save_pdf_doc(doc, out_pdf, FPDF_SUBSET_NEW_FONTS | FPDF_NO_INCREMENTAL, 0, out_error);
    }

    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDFFont_Close(cid_font);
        FPDF_CloseDocument(doc);
    }
    return all_ok;
}

// =============================================================================
// 2. Auto-Rotate & Permanently Fix PDF
// =============================================================================
bool auto_rotate_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    int& out_pages_rotated,
    std::string& out_error) {

    out_pages_rotated = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    FPDF_DOCUMENT doc = nullptr;
    int page_count = 0;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (!doc) {
            out_error = "PDFium could not open the PDF.";
            return false;
        }
        page_count = FPDF_GetPageCount(doc);
    }

    bool ok = true;
    for (int i = 0; i < page_count; ++i) {
        if (cancel_flag.load()) {
            out_error = "Cancelled";
            ok = false;
            break;
        }

        RenderedPageBgr img;
        {
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            render_page_bgr_locked(doc, i, 150, 2000, img);
        }
        if (img.pixels.empty()) continue;

        std::wstring bmp_path = make_tool_temp_bmp(1000 + i);
        if (!write_bgr_as_bmp(img, bmp_path)) continue;

        std::vector<OcrTextBox> boxes;
        int rot_deg = 0;
        std::string ocr_err;
        bool ocr_ok = paddle_ocr_image_boxes(settings, bmp_path, true, cancel_flag, boxes, rot_deg, ocr_err);
        DeleteFileW(bmp_path.c_str());

        if (!ocr_ok) {
            out_error = ocr_err;
            ok = false;
            break;
        }

        if (rot_deg == 90 || rot_deg == 180 || rot_deg == 270) {
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            FPDF_PAGE pg = FPDF_LoadPage(doc, i);
            if (pg) {
                int cur = FPDFPage_GetRotation(pg); // 0..3 (each step = 90 deg CW)
                int next = (cur + (rot_deg / 90)) % 4;
                FPDFPage_SetRotation(pg, next);
                FPDF_ClosePage(pg);
                ++out_pages_rotated;
            }
        }
    }

    if (ok) {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    }

    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_CloseDocument(doc);
    }
    return ok;
}

// =============================================================================
// 3. Remove Blank Pages (Stirling BlankPageController algorithm in pure C++)
// =============================================================================
bool remove_blank_pages_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int threshold,
    double white_percent,
    int& out_removed_count,
    std::string& out_error) {

    out_removed_count = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open the PDF.";
        return false;
    }

    int n = FPDF_GetPageCount(src);
    std::vector<int> keep_indices;
    for (int i = 0; i < n; ++i) {
        bool has_text = false;
        FPDF_PAGE pg = FPDF_LoadPage(src, i);
        if (pg) {
            FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
            if (tp) {
                has_text = (FPDFText_CountChars(tp) > 5);
                FPDFText_ClosePage(tp);
            }
            FPDF_ClosePage(pg);
        }
        if (has_text) {
            keep_indices.push_back(i);
            continue;
        }
        RenderedPageBgr img;
        if (render_page_bgr_locked(src, i, 120, 1600, img) && is_bgr_image_blank(img, threshold, white_percent)) {
            ++out_removed_count;
        } else {
            keep_indices.push_back(i);
        }
    }

    if (keep_indices.empty()) {
        FPDF_CloseDocument(src);
        out_error = "All pages were detected as blank; refusing to create an empty PDF.";
        return false;
    }

    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst || !FPDF_ImportPagesByIndex(dst, src, keep_indices.data(),
                                         static_cast<unsigned long>(keep_indices.size()), 0)) {
        if (dst) FPDF_CloseDocument(dst);
        FPDF_CloseDocument(src);
        out_error = "Failed copying non-blank pages.";
        return false;
    }

    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    FPDF_CloseDocument(src);
    return ok;
}

// =============================================================================
// 4. Smart Auto-Rename (Metadata + Stirling Largest-Heading PDFium fallback)
// =============================================================================
std::string suggest_smart_filename(const DocumentRecord& doc) {
    // Pass 1: Structured invoice/receipt name from extracted fields
    std::vector<std::string> parts;
    if (!doc.issue_date.empty()) parts.push_back(sanitize_filename_segment(doc.issue_date, 16));
    if (!doc.vendor.empty()) parts.push_back(sanitize_filename_segment(doc.vendor, 36));
    if (!doc.doc_type.empty() && doc.doc_type != "Other") parts.push_back(sanitize_filename_segment(doc.doc_type, 16));
    if (!doc.doc_number.empty()) parts.push_back(sanitize_filename_segment(doc.doc_number, 24));

    if (parts.size() >= 2) {
        std::string joined;
        for (const auto& p : parts) {
            if (p.empty()) continue;
            if (!joined.empty()) joined += "_";
            joined += p;
        }
        if (joined.size() >= 4) return joined + ".pdf";
    }

    // Pass 2: Stirling AutoRenameController algorithm — largest-font heading on Page 1 via PDFium
    std::vector<uint8_t> pdf_bytes;
    if (read_file_bytes(utf8_to_wide(doc.file_path), pdf_bytes) && !pdf_bytes.empty()) {
        ensure_pdfium_ready();
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_DOCUMENT fdoc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (fdoc) {
            FPDF_PAGE pg = FPDF_LoadPage(fdoc, 0);
            if (pg) {
                FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
                if (tp) {
                    int n = (std::min)(FPDFText_CountChars(tp), 1500);
                    double best_size = 0.0;
                    std::wstring best_line;
                    std::wstring cur_line;
                    double cur_max = 0.0;

                    auto flush_line = [&]() {
                        std::string utf8 = trim(wide_to_utf8(cur_line));
                        if (utf8.size() >= 4 && cur_max > best_size) {
                            best_size = cur_max;
                            best_line = cur_line;
                        }
                        cur_line.clear();
                        cur_max = 0.0;
                    };

                    for (int i = 0; i < n; ++i) {
                        unsigned int ch = FPDFText_GetUnicode(tp, i);
                        if (ch == '\r' || ch == '\n') {
                            flush_line();
                            continue;
                        }
                        if (ch >= 0x20) {
                            double sz = FPDFText_GetFontSize(tp, i);
                            if (sz > cur_max) cur_max = sz;
                            cur_line.push_back(static_cast<wchar_t>(ch));
                        }
                    }
                    flush_line();
                    FPDFText_ClosePage(tp);

                    if (!best_line.empty()) {
                        std::string clean = sanitize_filename_segment(wide_to_utf8(best_line), 64);
                        if (clean.size() >= 4) {
                            FPDF_ClosePage(pg);
                            FPDF_CloseDocument(fdoc);
                            return clean + ".pdf";
                        }
                    }
                }
                FPDF_ClosePage(pg);
            }
            FPDF_CloseDocument(fdoc);
        }
    }

    // Pass 3: First clean non-empty line of OCR text
    if (!doc.full_text.empty()) {
        std::istringstream iss(doc.full_text);
        std::string line;
        for (int tries = 0; tries < 10 && std::getline(iss, line); ++tries) {
            std::string clean = sanitize_filename_segment(trim(line), 56);
            if (clean.size() >= 4) {
                if (!doc.issue_date.empty()) return doc.issue_date + "_" + clean + ".pdf";
                return clean + ".pdf";
            }
        }
    }

    return doc.file_name;
}

// =============================================================================
// 5. Extract Multi-Receipt Scans (Pure C++ connected-component cropper)
// =============================================================================
bool extract_multi_receipts_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    bool save_as_pdf,
    std::vector<std::wstring>& out_files,
    std::string& out_error) {

    out_files.clear();
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    std::error_code ec;
    fs::create_directories(fs::path(out_dir), ec);
    std::wstring stem = fs::path(in_pdf).stem().wstring();

    ensure_pdfium_ready();
    FPDF_DOCUMENT src = nullptr;
    int page_count = 0;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (!src) {
            out_error = "PDFium could not open the PDF.";
            return false;
        }
        page_count = FPDF_GetPageCount(src);
    }

    int receipt_idx = 0;
    for (int p = 0; p < page_count; ++p) {
        RenderedPageBgr img;
        {
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            render_page_bgr_locked(src, p, 200, 2800, img);
        }
        if (img.width < 100 || img.height < 100) continue;

        // Estimate background RGB from border pixels
        int64_t sb = 0, sg = 0, sr = 0, cnt = 0;
        for (int x = 0; x < img.width; x += 4) {
            for (int y : { 2, img.height - 3 }) {
                const uint8_t* px = img.pixels.data() + static_cast<size_t>(y) * img.stride + x * 3;
                sb += px[0]; sg += px[1]; sr += px[2]; ++cnt;
            }
        }
        int bg_b = static_cast<int>(sb / (std::max<int64_t>)(cnt, 1));
        int bg_g = static_cast<int>(sg / (std::max<int64_t>)(cnt, 1));
        int bg_r = static_cast<int>(sr / (std::max<int64_t>)(cnt, 1));

        // Downsample 4x into binary foreground mask
        const int ds = 4;
        int gw = (std::max)(1, img.width / ds);
        int gh = (std::max)(1, img.height / ds);
        std::vector<uint8_t> mask(static_cast<size_t>(gw) * static_cast<size_t>(gh), 0);

        for (int gy = 0; gy < gh; ++gy) {
            const uint8_t* row = img.pixels.data() + static_cast<size_t>(gy * ds) * img.stride;
            for (int gx = 0; gx < gw; ++gx) {
                const uint8_t* px = row + (gx * ds) * 3;
                int diff = std::abs(int(px[0]) - bg_b) + std::abs(int(px[1]) - bg_g) + std::abs(int(px[2]) - bg_r);
                if (diff > 55) mask[static_cast<size_t>(gy) * gw + gx] = 1;
            }
        }

        // Morphological dilation (radius 4 on downsampled grid -> bridges text lines inside each receipt)
        std::vector<uint8_t> dil(mask.size(), 0);
        const int rad = 4;
        for (int gy = 0; gy < gh; ++gy) {
            for (int gx = 0; gx < gw; ++gx) {
                if (!mask[static_cast<size_t>(gy) * gw + gx]) continue;
                int y0 = (std::max)(0, gy - rad), y1 = (std::min)(gh - 1, gy + rad);
                int x0 = (std::max)(0, gx - rad), x1 = (std::min)(gw - 1, gx + rad);
                for (int yy = y0; yy <= y1; ++yy) {
                    std::memset(&dil[static_cast<size_t>(yy) * gw + x0], 1, static_cast<size_t>(x1 - x0 + 1));
                }
            }
        }

        // BFS connected components
        struct Box { int x1, y1, x2, y2; };
        std::vector<Box> boxes;
        std::vector<uint8_t> vis(dil.size(), 0);
        int min_w = (std::max)(12, gw / 10);
        int min_h = (std::max)(12, gh / 10);

        for (int gy = 0; gy < gh; ++gy) {
            for (int gx = 0; gx < gw; ++gx) {
                size_t idx = static_cast<size_t>(gy) * gw + gx;
                if (!dil[idx] || vis[idx]) continue;

                int bx1 = gx, by1 = gy, bx2 = gx, by2 = gy;
                std::queue<std::pair<int, int>> q;
                q.push({ gx, gy });
                vis[idx] = 1;

                while (!q.empty()) {
                    auto [cx, cy] = q.front();
                    q.pop();
                    bx1 = (std::min)(bx1, cx); by1 = (std::min)(by1, cy);
                    bx2 = (std::max)(bx2, cx); by2 = (std::max)(by2, cy);
                    const int dx[4] = { 1, -1, 0, 0 };
                    const int dy[4] = { 0, 0, 1, -1 };
                    for (int k = 0; k < 4; ++k) {
                        int nx = cx + dx[k], ny = cy + dy[k];
                        if (nx >= 0 && nx < gw && ny >= 0 && ny < gh) {
                            size_t ni = static_cast<size_t>(ny) * gw + nx;
                            if (dil[ni] && !vis[ni]) {
                                vis[ni] = 1;
                                q.push({ nx, ny });
                            }
                        }
                    }
                }

                if ((bx2 - bx1) >= min_w && (by2 - by1) >= min_h) {
                    boxes.push_back({ bx1 * ds, by1 * ds, (std::min)(img.width, (bx2 + 1) * ds), (std::min)(img.height, (by2 + 1) * ds) });
                }
            }
        }

        // Sort top-to-bottom, left-to-right
        std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) {
            if (std::abs(a.y1 - b.y1) > 80) return a.y1 < b.y1;
            return a.x1 < b.x1;
        });

        for (const auto& b : boxes) {
            int pad = 16;
            int x1 = (std::max)(0, b.x1 - pad);
            int y1 = (std::max)(0, b.y1 - pad);
            int x2 = (std::min)(img.width, b.x2 + pad);
            int y2 = (std::min)(img.height, b.y2 + pad);
            int cw = x2 - x1;
            int ch = y2 - y1;
            if (cw < 40 || ch < 40) continue;

            std::vector<uint8_t> crop(static_cast<size_t>(cw) * 3 * static_cast<size_t>(ch));
            for (int y = 0; y < ch; ++y) {
                const uint8_t* srow = img.pixels.data() + static_cast<size_t>(y1 + y) * img.stride + x1 * 3;
                uint8_t* drow = crop.data() + static_cast<size_t>(y) * static_cast<size_t>(cw) * 3;
                std::memcpy(drow, srow, static_cast<size_t>(cw) * 3);
            }

            ++receipt_idx;
            std::wstring out_path = (fs::path(out_dir) / (stem + L"_receipt_" + std::to_wstring(receipt_idx) +
                                     (save_as_pdf ? L".pdf" : L".png"))).wstring();

            if (save_as_pdf) {
                std::vector<uint8_t> jpeg;
                if (encode_bgr_wic(crop.data(), cw, ch, cw * 3, false, 0.85f, false, jpeg)) {
                    std::lock_guard<std::mutex> lk(pdfium_global_mutex());
                    FPDF_DOCUMENT out_doc = FPDF_CreateNewDocument();
                    if (out_doc) {
                        double pw = static_cast<double>(cw) * 72.0 / 200.0;
                        double ph = static_cast<double>(ch) * 72.0 / 200.0;
                        if (append_jpeg_page_locked(out_doc, 0, jpeg, pw, ph)) {
                            std::string serr;
                            if (save_pdf_doc(out_doc, out_path, FPDF_NO_INCREMENTAL, 0, serr)) {
                                out_files.push_back(out_path);
                            }
                        }
                        FPDF_CloseDocument(out_doc);
                    }
                }
            } else {
                std::vector<uint8_t> png;
                std::string serr;
                if (encode_bgr_wic(crop.data(), cw, ch, cw * 3, true, 1.0f, false, png) &&
                    write_file_atomic(out_path, png.data(), png.size(), serr)) {
                    out_files.push_back(out_path);
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_CloseDocument(src);
    }

    if (out_files.empty()) {
        out_error = "No distinct receipts/regions were detected on the scanned pages.";
        return false;
    }
    return true;
}

// =============================================================================
// 6a. Merge PDFs (Native PDFium FPDF_ImportPages)
// =============================================================================
bool merge_pdfs(const std::vector<std::wstring>& in_pdfs, const std::wstring& out_pdf, std::string& out_error) {
    if (in_pdfs.size() < 2) {
        out_error = "Select at least 2 PDF files to merge.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst) {
        out_error = "Failed creating destination PDF.";
        return false;
    }

    int insert_at = 0;
    for (const auto& p : in_pdfs) {
        std::vector<uint8_t> bytes;
        if (!read_file_bytes(p, bytes) || bytes.empty()) {
            FPDF_CloseDocument(dst);
            out_error = "Could not read: " + wide_to_utf8(p);
            return false;
        }
        FPDF_DOCUMENT src = FPDF_LoadMemDocument(bytes.data(), static_cast<int>(bytes.size()), nullptr);
        if (!src) {
            FPDF_CloseDocument(dst);
            out_error = "Could not open PDF: " + wide_to_utf8(p);
            return false;
        }
        int cnt = FPDF_GetPageCount(src);
        if (!FPDF_ImportPages(dst, src, nullptr, insert_at)) {
            FPDF_CloseDocument(src);
            FPDF_CloseDocument(dst);
            out_error = "Failed importing pages from: " + wide_to_utf8(p);
            return false;
        }
        insert_at += cnt;
        FPDF_CloseDocument(src);
    }

    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    return ok;
}

// =============================================================================
// 6b. Split PDF by Ranges / Every-N / Individual Pages
// =============================================================================
bool split_pdf_by_ranges(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    const std::string& spec,
    std::vector<std::wstring>& out_files,
    std::string& out_error) {

    out_files.clear();
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    std::error_code ec;
    fs::create_directories(fs::path(out_dir), ec);
    std::wstring stem = fs::path(in_pdf).stem().wstring();

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int total = FPDF_GetPageCount(src);

    std::vector<std::vector<int>> groups;
    std::string cleaned = trim(spec);
    std::string low_clean = cleaned;
    for (char& c : low_clean) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (cleaned.empty()) {
        for (int i = 0; i < total; ++i) groups.push_back({ i });
    } else if (low_clean == "odd") {
        std::vector<int> g;
        for (int i = 0; i < total; i += 2) g.push_back(i);
        if (!g.empty()) groups.push_back(std::move(g));
    } else if (low_clean == "even") {
        std::vector<int> g;
        for (int i = 1; i < total; i += 2) g.push_back(i);
        if (!g.empty()) groups.push_back(std::move(g));
    } else if (low_clean == "odd+even" || low_clean == "even-odd") {
        std::vector<int> go, ge;
        for (int i = 0; i < total; ++i) ((i % 2 == 0) ? go : ge).push_back(i);
        if (!go.empty()) groups.push_back(std::move(go));
        if (!ge.empty()) groups.push_back(std::move(ge));
    } else if (low_clean.rfind("every:", 0) == 0) {
        int step = 1;
        try { step = (std::max)(1, std::stoi(cleaned.substr(6))); } catch (...) { step = 1; }
        for (int i = 0; i < total; i += step) {
            std::vector<int> g;
            for (int k = i; k < (std::min)(total, i + step); ++k) g.push_back(k);
            groups.push_back(std::move(g));
        }
    } else {
        // Comma-separated groups: "1-3, 4-5, 6"
        std::istringstream ss(cleaned);
        std::string token;
        while (std::getline(ss, token, ',')) {
            token = trim(token);
            if (token.empty()) continue;
            std::vector<int> g;
            size_t dash = token.find('-');
            try {
                if (dash != std::string::npos) {
                    int a = std::stoi(trim(token.substr(0, dash)));
                    int b = std::stoi(trim(token.substr(dash + 1)));
                    if (a > b) std::swap(a, b);
                    for (int p = (std::max)(1, a); p <= (std::min)(total, b); ++p) g.push_back(p - 1);
                } else {
                    int p = std::stoi(token);
                    if (p >= 1 && p <= total) g.push_back(p - 1);
                }
            } catch (...) {}
            if (!g.empty()) groups.push_back(std::move(g));
        }
    }

    if (groups.empty()) {
        FPDF_CloseDocument(src);
        out_error = "Invalid page range specification (examples: 1-3, 4-5 or every:2).";
        return false;
    }

    for (size_t gi = 0; gi < groups.size(); ++gi) {
        FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
        if (!dst) continue;
        if (FPDF_ImportPagesByIndex(dst, src, groups[gi].data(), static_cast<unsigned long>(groups[gi].size()), 0)) {
            std::wstring out_p = (fs::path(out_dir) / (stem + L"_part" + std::to_wstring(gi + 1) + L".pdf")).wstring();
            std::string serr;
            if (save_pdf_doc(dst, out_p, FPDF_NO_INCREMENTAL, 0, serr)) {
                out_files.push_back(out_p);
            }
        }
        FPDF_CloseDocument(dst);
    }

    FPDF_CloseDocument(src);
    if (out_files.empty()) {
        out_error = "No split PDFs were produced.";
        return false;
    }
    return true;
}

// =============================================================================
// 6c. Auto-Split Batch Scan at Blank Separator Pages
// =============================================================================
bool auto_split_pdf_by_blanks(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    int threshold,
    double white_percent,
    std::vector<std::wstring>& out_files,
    std::string& out_error) {

    out_files.clear();
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    std::error_code ec;
    fs::create_directories(fs::path(out_dir), ec);
    std::wstring stem = fs::path(in_pdf).stem().wstring();

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }

    int n = FPDF_GetPageCount(src);
    std::vector<std::vector<int>> chunks;
    std::vector<int> cur;

    for (int i = 0; i < n; ++i) {
        bool blank = false;
        bool has_text = false;
        FPDF_PAGE pg = FPDF_LoadPage(src, i);
        if (pg) {
            FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
            if (tp) {
                has_text = (FPDFText_CountChars(tp) > 5);
                FPDFText_ClosePage(tp);
            }
            FPDF_ClosePage(pg);
        }
        if (!has_text) {
            RenderedPageBgr img;
            if (render_page_bgr_locked(src, i, 120, 1600, img)) {
                blank = is_bgr_image_blank(img, threshold, white_percent);
            }
        }
        if (blank) {
            if (!cur.empty()) {
                chunks.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(i);
        }
    }
    if (!cur.empty()) chunks.push_back(std::move(cur));

    for (size_t ci = 0; ci < chunks.size(); ++ci) {
        FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
        if (!dst) continue;
        if (FPDF_ImportPagesByIndex(dst, src, chunks[ci].data(), static_cast<unsigned long>(chunks[ci].size()), 0)) {
            std::wstring out_p = (fs::path(out_dir) / (stem + L"_doc" + std::to_wstring(ci + 1) + L".pdf")).wstring();
            std::string serr;
            if (save_pdf_doc(dst, out_p, FPDF_NO_INCREMENTAL, 0, serr)) {
                out_files.push_back(out_p);
            }
        }
        FPDF_CloseDocument(dst);
    }

    FPDF_CloseDocument(src);
    if (out_files.empty()) {
        out_error = "No non-blank documents were found to split.";
        return false;
    }
    return true;
}

// =============================================================================
// 7. Compress PDF (Smart Text-Preserving XObject Recompression OR Aggressive Rasterize)
// =============================================================================
bool compress_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int level,
    bool grayscale,
    int64_t& out_before_bytes,
    int64_t& out_after_bytes,
    std::string& out_error,
    bool smart_preserve_text) {

    out_before_bytes = 0;
    out_after_bytes = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }
    out_before_bytes = static_cast<int64_t>(pdf_bytes.size());

    int dpi = 150;
    float quality = 0.68f;
    int smart_max_dim = 1650;
    if (level <= 1) { dpi = 180; quality = 0.82f; smart_max_dim = 2200; }
    else if (level >= 3) { dpi = 115; quality = 0.50f; smart_max_dim = 1200; }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int n = FPDF_GetPageCount(src);

    bool ok = false;
    if (smart_preserve_text) {
        // Smart Mode (BentoPDF-inspired): recompress ONLY embedded Image XObjects in-place,
        // preserving 100% of selectable text, vector graphics, links, and OCR text layers!
        auto extract_bitmap_bgr = [](FPDF_BITMAP bmp, int max_dim, std::vector<uint8_t>& out_bgr, int& out_w, int& out_h) -> bool {
            int sw = FPDFBitmap_GetWidth(bmp);
            int sh = FPDFBitmap_GetHeight(bmp);
            int sstride = FPDFBitmap_GetStride(bmp);
            int fmt = FPDFBitmap_GetFormat(bmp);
            const auto* sbuf = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp));
            if (!sbuf || sw <= 0 || sh <= 0 || sstride <= 0) return false;

            int dw = sw, dh = sh;
            if (max_dim > 0 && (std::max)(sw, sh) > max_dim) {
                double sc = static_cast<double>(max_dim) / static_cast<double>((std::max)(sw, sh));
                dw = (std::max)(1, static_cast<int>(std::lround(sw * sc)));
                dh = (std::max)(1, static_cast<int>(std::lround(sh * sc)));
            }
            out_w = dw;
            out_h = dh;
            out_bgr.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 3);

            for (int y = 0; y < dh; ++y) {
                int sy = (dh == sh) ? y : (std::min)(sh - 1, static_cast<int>((static_cast<int64_t>(y) * sh) / dh));
                const uint8_t* srow = sbuf + static_cast<size_t>(sy) * static_cast<size_t>(sstride);
                uint8_t* drow = out_bgr.data() + static_cast<size_t>(y) * static_cast<size_t>(dw) * 3;
                for (int x = 0; x < dw; ++x) {
                    int sx = (dw == sw) ? x : (std::min)(sw - 1, static_cast<int>((static_cast<int64_t>(x) * sw) / dw));
                    if (fmt == FPDFBitmap_BGRA || fmt == FPDFBitmap_BGRx) {
                        uint8_t b = srow[sx * 4 + 0];
                        uint8_t g = srow[sx * 4 + 1];
                        uint8_t r = srow[sx * 4 + 2];
                        if (fmt == FPDFBitmap_BGRA) {
                            uint8_t a = srow[sx * 4 + 3];
                            b = static_cast<uint8_t>((b * a + 255 * (255 - a)) / 255);
                            g = static_cast<uint8_t>((g * a + 255 * (255 - a)) / 255);
                            r = static_cast<uint8_t>((r * a + 255 * (255 - a)) / 255);
                        }
                        drow[x * 3 + 0] = b;
                        drow[x * 3 + 1] = g;
                        drow[x * 3 + 2] = r;
                    } else if (fmt == FPDFBitmap_BGR) {
                        drow[x * 3 + 0] = srow[sx * 3 + 0];
                        drow[x * 3 + 1] = srow[sx * 3 + 1];
                        drow[x * 3 + 2] = srow[sx * 3 + 2];
                    } else if (fmt == FPDFBitmap_Gray) {
                        uint8_t v = srow[sx];
                        drow[x * 3 + 0] = v;
                        drow[x * 3 + 1] = v;
                        drow[x * 3 + 2] = v;
                    } else {
                        return false;
                    }
                }
            }
            return true;
        };

        for (int i = 0; i < n; ++i) {
            FPDF_PAGE pg = FPDF_LoadPage(src, i);
            if (!pg) continue;
            int obj_count = FPDFPage_CountObjects(pg);
            bool page_modified = false;
            for (int k = 0; k < obj_count; ++k) {
                FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pg, k);
                if (!obj || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;

                unsigned long raw_len = FPDFImageObj_GetImageDataRaw(obj, nullptr, 0);
                if (raw_len > 0 && raw_len < 8192) continue;

                FPDF_BITMAP bmp = FPDFImageObj_GetBitmap(obj);
                if (!bmp) continue;

                std::vector<uint8_t> bgr;
                int bw = 0, bh = 0;
                bool extracted = extract_bitmap_bgr(bmp, smart_max_dim, bgr, bw, bh);
                FPDFBitmap_Destroy(bmp);
                if (!extracted || bw < 32 || bh < 32) continue;

                std::vector<uint8_t> jpeg;
                if (!encode_bgr_wic(bgr.data(), bw, bh, bw * 3, false, quality, grayscale, jpeg) || jpeg.empty()) {
                    continue;
                }
                if (raw_len == 0 || jpeg.size() < static_cast<size_t>(raw_len * 0.92)) {
                    PdfMemAccess acc(jpeg.data(), jpeg.size());
                    if (FPDFImageObj_LoadJpegFileInline(&pg, 1, obj, &acc)) {
                        page_modified = true;
                    }
                }
            }
            if (page_modified) {
                FPDFPage_GenerateContent(pg);
            }
            FPDF_ClosePage(pg);
        }

        ok = save_pdf_doc(src, out_pdf, FPDF_SUBSET_NEW_FONTS | FPDF_NO_INCREMENTAL, 0, out_error);
        FPDF_CloseDocument(src);
    } else {
        FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
        if (!dst) {
            FPDF_CloseDocument(src);
            out_error = "Failed creating compressed PDF.";
            return false;
        }

        for (int i = 0; i < n; ++i) {
            RenderedPageBgr img;
            if (!render_page_bgr_locked(src, i, dpi, 2400, img)) continue;
            std::vector<uint8_t> jpeg;
            if (!encode_bgr_wic(img.pixels.data(), img.width, img.height, img.stride, false, quality, grayscale, jpeg)) {
                FPDF_CloseDocument(dst);
                FPDF_CloseDocument(src);
                out_error = "WIC JPEG encoding failed on page " + std::to_string(i + 1);
                return false;
            }
            append_jpeg_page_locked(dst, i, jpeg, img.page_w_pt, img.page_h_pt);
        }

        ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
        FPDF_CloseDocument(dst);
        FPDF_CloseDocument(src);
    }

    if (ok) {
        std::error_code ec;
        out_after_bytes = static_cast<int64_t>(fs::file_size(fs::path(out_pdf), ec));
    }
    return ok;
}

// =============================================================================
// 8. Export to CSV / Excel (UTF-8 with BOM so Excel renders Greek cleanly)
// =============================================================================
bool export_documents_to_csv(const std::vector<DocumentRecord>& docs, const std::wstring& out_csv, std::string& out_error) {
    std::ostringstream oss;
    oss << "\xEF\xBB\xBF"; // UTF-8 BOM for Microsoft Excel Greek compatibility
    oss << "Issue Date,Type,File Name,Vendor,Doc #,Items,Notes,Pages,OCR Engine,File Path\r\n";
    for (const auto& d : docs) {
        oss << csv_escape(d.issue_date) << ","
            << csv_escape(d.doc_type) << ","
            << csv_escape(d.file_name) << ","
            << csv_escape(d.vendor) << ","
            << csv_escape(d.doc_number) << ","
            << csv_escape(d.items) << ","
            << csv_escape(d.notes) << ","
            << d.page_count << ","
            << csv_escape(d.ocr_engine) << ","
            << csv_escape(d.file_path) << "\r\n";
    }
    std::string data = oss.str();
    return write_file_atomic(out_csv, data.data(), data.size(), out_error);
}

bool export_document_table_to_csv(const DocumentRecord& doc, const std::wstring& out_csv, std::string& out_error) {
    std::ostringstream oss;
    oss << "\xEF\xBB\xBF";
    oss << "Document,Issue Date,Vendor,Doc #\r\n";
    oss << csv_escape(doc.file_name) << "," << csv_escape(doc.issue_date) << ","
        << csv_escape(doc.vendor) << "," << csv_escape(doc.doc_number) << "\r\n\r\n";
    oss << "Col 1,Col 2,Col 3,Col 4,Col 5\r\n";

    const std::string& source = !doc.items.empty() ? doc.items : doc.full_text;
    std::istringstream iss(source);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim(line);
        if (line.empty()) continue;
        // Split on 2+ spaces (preserved by PaddleOCR column reconstruction) or tabs
        std::vector<std::string> cols;
        size_t i = 0;
        while (i < line.size()) {
            size_t next = line.find("  ", i);
            size_t tab = line.find('\t', i);
            if (tab != std::string::npos && (next == std::string::npos || tab < next)) next = tab;
            if (next == std::string::npos) {
                cols.push_back(trim(line.substr(i)));
                break;
            }
            cols.push_back(trim(line.substr(i, next - i)));
            i = next;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        }
        for (size_t c = 0; c < cols.size(); ++c) {
            if (c > 0) oss << ",";
            oss << csv_escape(cols[c]);
        }
        oss << "\r\n";
    }

    std::string data = oss.str();
    return write_file_atomic(out_csv, data.data(), data.size(), out_error);
}

// =============================================================================
// 9a. Redact Sensitive Text (Digital PDFium search + Scanned PaddleOCR + Burn-In)
// =============================================================================
bool redact_pdf_text(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::vector<std::string>& terms,
    const AppSettings& settings,
    bool permanent_burn_in,
    const std::atomic<bool>& cancel_flag,
    int& out_redactions,
    std::string& out_error,
    uint32_t pii_flags) {

    out_redactions = 0;
    std::vector<std::string> norm_terms;
    for (const auto& t : terms) {
        std::string nt = normalize_for_search(trim(t));
        if (!nt.empty()) norm_terms.push_back(nt);
    }
    if (norm_terms.empty() && pii_flags == PII_NONE) {
        out_error = "Enter at least one word to redact or choose a PII pattern preset.";
        return false;
    }

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    FPDF_DOCUMENT doc = nullptr;
    int page_count = 0;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (!doc) {
            out_error = "PDFium could not open input PDF.";
            return false;
        }
        page_count = FPDF_GetPageCount(doc);
    }

    std::vector<bool> page_redacted(static_cast<size_t>(page_count), false);

    for (int i = 0; i < page_count; ++i) {
        if (cancel_flag.load()) {
            out_error = "Cancelled";
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            FPDF_CloseDocument(doc);
            return false;
        }

        int char_count = 0;
        {
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            FPDF_PAGE pg = FPDF_LoadPage(doc, i);
            if (pg) {
                FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
                if (tp) {
                    char_count = FPDFText_CountChars(tp);
                    if (char_count > 0) {
                        for (const auto& raw_t : terms) {
                            std::wstring wt = utf8_to_wide(trim(raw_t));
                            if (wt.empty()) continue;
                            FPDF_SCHHANDLE sh = FPDFText_FindStart(tp, reinterpret_cast<FPDF_WIDESTRING>(wt.c_str()), 0, 0);
                            if (sh) {
                                while (FPDFText_FindNext(sh)) {
                                    int idx = FPDFText_GetSchResultIndex(sh);
                                    int cnt = FPDFText_GetSchCount(sh);
                                    int rcnt = FPDFText_CountRects(tp, idx, cnt);
                                    for (int r = 0; r < rcnt; ++r) {
                                        double l = 0, t = 0, ri = 0, b = 0;
                                        if (FPDFText_GetRect(tp, r, &l, &t, &ri, &b)) {
                                            FPDF_PAGEOBJECT rect = FPDFPageObj_CreateNewRect(
                                                static_cast<float>(l - 1.5),
                                                static_cast<float>(b - 1.5),
                                                static_cast<float>((ri - l) + 3.0),
                                                static_cast<float>((t - b) + 3.0));
                                            if (rect) {
                                                FPDFPageObj_SetFillColor(rect, 0, 0, 0, 255);
                                                FPDFPath_SetDrawMode(rect, FPDF_FILLMODE_WINDING, FALSE);
                                                FPDFPage_InsertObject(pg, rect);
                                                ++out_redactions;
                                                page_redacted[static_cast<size_t>(i)] = true;
                                            }
                                        }
                                    }
                                }
                                FPDFText_FindClose(sh);
                            }
                        }

                        // Built-in PII pattern redaction (ISO 13616 IBAN, Luhn Card, Phone, Email)
                        if (pii_flags != PII_NONE) {
                            std::wstring page_text(static_cast<size_t>(char_count) + 1, L'\0');
                            int written = FPDFText_GetText(tp, 0, char_count,
                                                           reinterpret_cast<unsigned short*>(page_text.data()));
                            if (written > 1) {
                                page_text.resize(static_cast<size_t>(written - 1));
                                auto spans = find_pii_spans_wide(page_text, pii_flags);
                                for (const auto& sp : spans) {
                                    int rcnt = FPDFText_CountRects(tp, static_cast<int>(sp.start), static_cast<int>(sp.length));
                                    for (int r = 0; r < rcnt; ++r) {
                                        double l = 0, t = 0, ri = 0, b = 0;
                                        if (FPDFText_GetRect(tp, r, &l, &t, &ri, &b)) {
                                            FPDF_PAGEOBJECT rect = FPDFPageObj_CreateNewRect(
                                                static_cast<float>(l - 1.5),
                                                static_cast<float>(b - 1.5),
                                                static_cast<float>((ri - l) + 3.0),
                                                static_cast<float>((t - b) + 3.0));
                                            if (rect) {
                                                FPDFPageObj_SetFillColor(rect, 0, 0, 0, 255);
                                                FPDFPath_SetDrawMode(rect, FPDF_FILLMODE_WINDING, FALSE);
                                                FPDFPage_InsertObject(pg, rect);
                                                ++out_redactions;
                                                page_redacted[static_cast<size_t>(i)] = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    FPDFText_ClosePage(tp);
                }
                if (page_redacted[static_cast<size_t>(i)]) {
                    FPDFPage_GenerateContent(pg);
                }
                FPDF_ClosePage(pg);
            }
        }

        // Scanned page (no embedded text): locate boxes via PaddleOCR
        if (char_count < 15) {
            RenderedPageBgr img;
            {
                std::lock_guard<std::mutex> lk(pdfium_global_mutex());
                render_page_bgr_locked(doc, i, settings.render_dpi, 2600, img);
            }
            if (!img.pixels.empty()) {
                std::wstring bmp_path = make_tool_temp_bmp(2000 + i);
                if (write_bgr_as_bmp(img, bmp_path)) {
                    std::vector<OcrTextBox> boxes;
                    int rot = 0;
                    std::string err;
                    if (paddle_ocr_image_boxes(settings, bmp_path, false, cancel_flag, boxes, rot, err)) {
                        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
                        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
                        if (pg) {
                            for (const auto& bx : boxes) {
                                std::string nb = normalize_for_search(bx.text);
                                bool hit = false;
                                for (const auto& nt : norm_terms) {
                                    if (nb.find(nt) != std::string::npos) { hit = true; break; }
                                }
                                if (!hit && pii_flags != PII_NONE) {
                                    if (!find_pii_spans_wide(utf8_to_wide(bx.text), pii_flags).empty()) {
                                        hit = true;
                                    }
                                }
                                if (hit) {
                                    float x = static_cast<float>(bx.x1 * img.page_w_pt - 2.0);
                                    float y = static_cast<float>((1.0 - bx.y2) * img.page_h_pt - 2.0);
                                    float w = static_cast<float>((bx.x2 - bx.x1) * img.page_w_pt + 4.0);
                                    float h = static_cast<float>((bx.y2 - bx.y1) * img.page_h_pt + 4.0);
                                    FPDF_PAGEOBJECT rect = FPDFPageObj_CreateNewRect(x, y, w, h);
                                    if (rect) {
                                        FPDFPageObj_SetFillColor(rect, 0, 0, 0, 255);
                                        FPDFPath_SetDrawMode(rect, FPDF_FILLMODE_WINDING, FALSE);
                                        FPDFPage_InsertObject(pg, rect);
                                        ++out_redactions;
                                        page_redacted[static_cast<size_t>(i)] = true;
                                    }
                                }
                            }
                            if (page_redacted[static_cast<size_t>(i)]) {
                                FPDFPage_GenerateContent(pg);
                            }
                            FPDF_ClosePage(pg);
                        }
                    }
                    DeleteFileW(bmp_path.c_str());
                }
            }
        }
    }

    std::lock_guard<std::mutex> lk(pdfium_global_mutex());
    bool ok = false;
    if (permanent_burn_in && out_redactions > 0) {
        // Burn redacted pages into raster JPEG images so hidden text cannot be copied underneath
        FPDF_DOCUMENT burned = FPDF_CreateNewDocument();
        for (int i = 0; i < page_count; ++i) {
            if (page_redacted[static_cast<size_t>(i)]) {
                RenderedPageBgr img;
                if (render_page_bgr_locked(doc, i, 200, 2800, img)) {
                    std::vector<uint8_t> jpeg;
                    if (encode_bgr_wic(img.pixels.data(), img.width, img.height, img.stride, false, 0.88f, false, jpeg)) {
                        append_jpeg_page_locked(burned, i, jpeg, img.page_w_pt, img.page_h_pt);
                        continue;
                    }
                }
            }
            int idx = i;
            FPDF_ImportPagesByIndex(burned, doc, &idx, 1, i);
        }
        ok = save_pdf_doc(burned, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
        FPDF_CloseDocument(burned);
    } else {
        ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    }
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 9b. Watermark / Stamp (Full Greek + English Unicode via Arial CID Font)
// =============================================================================
bool watermark_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& text,
    bool corner_stamp,
    int alpha_0_to_255,
    std::string& out_error) {

    std::wstring wtxt = utf8_to_wide(trim(text));
    if (wtxt.empty()) {
        out_error = "Watermark/stamp text cannot be empty.";
        return false;
    }

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }
    const auto& font_ttf = get_system_unicode_ttf();
    if (font_ttf.empty()) {
        out_error = "Could not load Windows TrueType font.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }

    FPDF_FONT font = FPDFText_LoadFont(doc, font_ttf.data(), static_cast<uint32_t>(font_ttf.size()),
                                       FPDF_FONT_TRUETYPE, TRUE);
    if (!font) {
        FPDF_CloseDocument(doc);
        out_error = "Failed loading TrueType font into PDF.";
        return false;
    }

    unsigned int alpha = static_cast<unsigned int>((std::clamp)(alpha_0_to_255, 25, 255));
    int n = FPDF_GetPageCount(doc);
    for (int i = 0; i < n; ++i) {
        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
        if (!pg) continue;
        double pw = FPDF_GetPageWidth(pg);
        double ph = FPDF_GetPageHeight(pg);

        float fsize = corner_stamp ? 18.0f : static_cast<float>((std::clamp)(pw / (std::max<double>)(wtxt.size() * 0.72, 6.0), 22.0, 64.0));
        FPDF_PAGEOBJECT tobj = FPDFPageObj_CreateTextObj(doc, font, fsize);
        if (tobj) {
            FPDFText_SetText(tobj, reinterpret_cast<FPDF_WIDESTRING>(wtxt.c_str()));
            if (corner_stamp) {
                // Crisp red stamp in top-right corner
                FPDFPageObj_SetFillColor(tobj, 190, 28, 28, alpha);
                float l = 0, b = 0, r = 0, t = 0;
                double tw = 120.0;
                if (FPDFPageObj_GetBounds(tobj, &l, &b, &r, &t)) tw = r - l;
                FPDFPageObj_Transform(tobj, 1.0, 0.0, 0.0, 1.0, (std::max)(24.0, pw - tw - 28.0), ph - 42.0);
            } else {
                // Centered 45-degree diagonal translucent watermark
                FPDFPageObj_SetFillColor(tobj, 160, 40, 40, alpha);
                float l = 0, b = 0, r = 0, t = 0;
                double tw = 200.0, th = fsize;
                if (FPDFPageObj_GetBounds(tobj, &l, &b, &r, &t)) { tw = r - l; th = t - b; }
                constexpr double c45 = 0.70710678;
                double tx = (pw * 0.5) - (tw * 0.5 * c45) + (th * 0.5 * c45);
                double ty = (ph * 0.5) - (tw * 0.5 * c45) - (th * 0.5 * c45);
                FPDFPageObj_Transform(tobj, c45, c45, -c45, c45, tx, ty);
            }
            FPDFPage_InsertObject(pg, tobj);
            FPDFPage_GenerateContent(pg);
        }
        FPDF_ClosePage(pg);
    }

    bool ok = save_pdf_doc(doc, out_pdf, FPDF_SUBSET_NEW_FONTS | FPDF_NO_INCREMENTAL, 0, out_error);
    FPDFFont_Close(font);
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 9b-2. Image / Logo / Signature Stamp Watermark (PNG with Alpha / JPG / BMP via WIC)
// =============================================================================
bool watermark_pdf_image(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::wstring& image_path,
    int position_mode,
    int alpha_0_to_255,
    int scale_percent,
    int angle_deg,
    int target_page_1based,
    std::string& out_error) {

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    std::vector<uint8_t> bgra;
    UINT img_w = 0, img_h = 0;
    {
        HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool need_uninit = SUCCEEDED(co_hr);
        IWICImagingFactory* factory = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* conv = nullptr;
        auto cleanup = [&]() {
            if (conv) conv->Release();
            if (frame) frame->Release();
            if (decoder) decoder->Release();
            if (factory) factory->Release();
            if (need_uninit) CoUninitialize();
        };
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
            FAILED(factory->CreateDecoderFromFilename(image_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) ||
            FAILED(factory->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
            FAILED(conv->GetSize(&img_w, &img_h)) || img_w == 0 || img_h == 0) {
            cleanup();
            out_error = "Could not decode watermark/stamp image (PNG/JPG/BMP supported).";
            return false;
        }
        UINT stride = img_w * 4;
        bgra.resize(static_cast<size_t>(stride) * static_cast<size_t>(img_h));
        if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(bgra.size()), bgra.data()))) {
            cleanup();
            out_error = "Failed reading watermark image pixels.";
            return false;
        }
        cleanup();
    }

    int alpha_clamped = (std::clamp)(alpha_0_to_255, 10, 255);
    if (alpha_clamped < 255) {
        for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
            bgra[i + 3] = static_cast<uint8_t>((static_cast<int>(bgra[i + 3]) * alpha_clamped) / 255);
        }
    }

    double sc_pct = static_cast<double>((std::clamp)(scale_percent, 5, 95)) / 100.0;
    double rad = static_cast<double>(angle_deg) * 3.14159265358979323846 / 180.0;
    double cs = std::cos(rad);
    double sn = std::sin(rad);

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }

    int n = FPDF_GetPageCount(doc);
    for (int i = 0; i < n; ++i) {
        if (target_page_1based > 0 && (i + 1) != target_page_1based) continue;
        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
        if (!pg) continue;
        double pw = FPDF_GetPageWidth(pg);
        double ph = FPDF_GetPageHeight(pg);

        FPDF_BITMAP bmp = FPDFBitmap_CreateEx(static_cast<int>(img_w), static_cast<int>(img_h),
                                              FPDFBitmap_BGRA, bgra.data(), static_cast<int>(img_w * 4));
        FPDF_PAGEOBJECT iobj = FPDFPageObj_NewImageObj(doc);
        if (bmp && iobj && FPDFImageObj_SetBitmap(&pg, 1, iobj, bmp)) {
            double draw_w = pw * sc_pct;
            double draw_h = draw_w * (static_cast<double>(img_h) / static_cast<double>(img_w));
            if (draw_h > ph * 0.85) {
                double shrink = (ph * 0.85) / draw_h;
                draw_w *= shrink;
                draw_h *= shrink;
            }
            double cx = pw * 0.5;
            double cy = ph * 0.5;
            const double margin = 28.0;
            if (position_mode == 1) { cx = pw - margin - draw_w * 0.5; cy = margin + draw_h * 0.5; }
            else if (position_mode == 2) { cx = margin + draw_w * 0.5; cy = margin + draw_h * 0.5; }
            else if (position_mode == 3) { cx = pw - margin - draw_w * 0.5; cy = ph - margin - draw_h * 0.5; }
            else if (position_mode == 4) { cx = margin + draw_w * 0.5; cy = ph - margin - draw_h * 0.5; }

            double a = draw_w * cs;
            double b = draw_w * sn;
            double c = -draw_h * sn;
            double d = draw_h * cs;
            double e = cx - 0.5 * (a + c);
            double f = cy - 0.5 * (b + d);
            FPDFImageObj_SetMatrix(iobj, a, b, c, d, e, f);
            FPDFPage_InsertObject(pg, iobj);
            FPDFPage_GenerateContent(pg);
        }
        if (bmp) FPDFBitmap_Destroy(bmp);
        FPDF_ClosePage(pg);
    }

    bool ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 9c. Unlock / Remove Password (Native PDFium FPDF_REMOVE_SECURITY)
// =============================================================================
bool unlock_pdf_password(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& password,
    std::string& out_error) {

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()),
                                             password.empty() ? nullptr : password.c_str());
    if (!doc) {
        out_error = "Could not unlock PDF. Check that the password is correct.";
        return false;
    }
    bool ok = save_pdf_doc(doc, out_pdf, FPDF_REMOVE_SECURITY | FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 9d. Protect PDF with Password (Pure Native C++ PDF 1.4 RC4-128)
// =============================================================================
bool protect_pdf_password(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& user_password,
    const std::string& owner_password,
    std::string& out_error,
    uint32_t perm_flags) {

    if (user_password.empty() && owner_password.empty()) {
        out_error = "Enter a password to protect the PDF.";
        return false;
    }

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    // Normalize to clean classic PDF 1.4 xref first via PDFium
    PdfMemWriter normalized;
    {
        ensure_pdfium_ready();
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (!doc) {
            out_error = "PDFium could not open input PDF (if already locked, unlock it first).";
            return false;
        }
        FPDF_BOOL saved = FPDF_SaveWithVersion(doc, &normalized, FPDF_NO_INCREMENTAL | FPDF_REMOVE_SECURITY, 14);
        FPDF_CloseDocument(doc);
        if (!saved || normalized.data.empty()) {
            out_error = "Failed preparing PDF 1.4 stream for encryption.";
            return false;
        }
    }

    uint32_t bits = 0;
    if (perm_flags & PDF_PERM_PRINT)    bits |= (1u << 2) | (1u << 11);
    if (perm_flags & PDF_PERM_MODIFY)   bits |= (1u << 3) | (1u << 10);
    if (perm_flags & PDF_PERM_COPY)     bits |= (1u << 4) | (1u << 9);
    if (perm_flags & PDF_PERM_ANNOTATE) bits |= (1u << 5) | (1u << 8);
    int32_t P_val = static_cast<int32_t>(0xFFFFF0C0u | bits);

    std::vector<uint8_t> encrypted;
    if (!encrypt_pdf14_buffer_rc4_128(normalized.data, user_password, owner_password, encrypted, out_error, P_val)) {
        return false;
    }
    return write_file_atomic(out_pdf, encrypted.data(), encrypted.size(), out_error);
}

// =============================================================================
// 9e. Repair / Rebuild PDF (Native PDFium parser + clean rewrite)
// =============================================================================
bool repair_pdf(const std::wstring& in_pdf, const std::wstring& out_pdf, std::string& out_error) {
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDF is too severely damaged for PDFium to recover.";
        return false;
    }

    // Re-import into a brand new clean PDF structure
    FPDF_DOCUMENT clean = FPDF_CreateNewDocument();
    bool ok = false;
    if (clean && FPDF_ImportPages(clean, src, nullptr, 0)) {
        ok = save_pdf_doc(clean, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    } else {
        ok = save_pdf_doc(src, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    }
    if (clean) FPDF_CloseDocument(clean);
    FPDF_CloseDocument(src);
    return ok;
}

// =============================================================================
// Helper: Convert 1+ JPEG/PNG images (e.g. from Phone Scanner) into a PDF
// =============================================================================
bool images_to_pdf(
    const std::vector<std::vector<uint8_t>>& image_blobs,
    const std::wstring& out_pdf,
    std::string& out_error,
    bool enhance_phone_scan,
    int* out_cropped_pages) {

    if (out_cropped_pages) *out_cropped_pages = 0;
    if (image_blobs.empty()) {
        out_error = "No images provided.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());
    FPDF_DOCUMENT doc = FPDF_CreateNewDocument();
    if (!doc) {
        out_error = "Failed creating PDF document.";
        return false;
    }

    int pages_added = 0;
    for (const auto& blob : image_blobs) {
        RenderedPageBgr img;
        if (!decode_image_wic(blob, img)) continue;

        if (enhance_phone_scan) {
            ImageBgr src_b{ img.width, img.height, img.stride, img.pixels };
            ImageBgr enhanced;
            bool cropped = false;
            if (enhance_camera_photo_bgr(src_b, ScanLook::Colour, 72, true, cropped, enhanced)) {
                img.width = enhanced.width;
                img.height = enhanced.height;
                img.stride = enhanced.stride;
                img.pixels = std::move(enhanced.pixels);
                if (cropped && out_cropped_pages) ++(*out_cropped_pages);
            }
        }

        // Re-encode crisp JPEG (normalizes PNG/WebP/EXIF and keeps PDF lightweight)
        std::vector<uint8_t> jpeg;
        if (!encode_bgr_wic(img.pixels.data(), img.width, img.height, img.stride, false, 0.86f, false, jpeg)) {
            continue;
        }

        // Fit onto A4-proportioned PDF page (width 595 pt for portrait, or 842 pt for landscape)
        double aspect = static_cast<double>(img.height) / static_cast<double>((std::max)(img.width, 1));
        double pw = (img.width > img.height) ? 842.0 : 595.0;
        double ph = pw * aspect;
        if (append_jpeg_page_locked(doc, pages_added, jpeg, pw, ph)) {
            ++pages_added;
        }
    }

    if (pages_added == 0) {
        FPDF_CloseDocument(doc);
        out_error = "Could not decode any uploaded images.";
        return false;
    }

    bool ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 10. Enhance Scanned / Camera PDF (Shadow Clean + Deskew + Optional Auto-Crop)
// =============================================================================
bool enhance_scanned_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int look_mode,
    bool auto_crop_edges,
    int& out_pages_enhanced,
    std::string& out_error) {

    out_pages_enhanced = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ScanLook look = ScanLook::Colour;
    int level = 75;
    bool encode_png = false;
    if (look_mode == 1) { look = ScanLook::Greyscale; level = 75; }
    else if (look_mode == 2) { look = ScanLook::BlackWhite; level = 55; encode_png = true; }

    ensure_pdfium_ready();
    FPDF_DOCUMENT src_doc = nullptr;
    int page_count = 0;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        src_doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
        if (!src_doc) {
            out_error = "PDFium could not open input PDF.";
            return false;
        }
        page_count = FPDF_GetPageCount(src_doc);
    }

    FPDF_DOCUMENT out_doc = nullptr;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        out_doc = FPDF_CreateNewDocument();
    }
    if (!out_doc) {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_CloseDocument(src_doc);
        out_error = "Failed to create output PDF.";
        return false;
    }

    for (int i = 0; i < page_count; ++i) {
        RenderedPageBgr img;
        {
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            render_page_bgr_locked(src_doc, i, 200, 2600, img);
        }
        if (img.pixels.empty()) continue;

        ImageBgr src_b{ img.width, img.height, img.stride, std::move(img.pixels) };
        ImageBgr enhanced;
        bool cropped = false;
        if (!enhance_camera_photo_bgr(src_b, look, level, auto_crop_edges, cropped, enhanced)) {
            continue;
        }

        // Deskew gently if not perspective-cropped
        if (!cropped) {
            OcrPreprocessOptions popts;
            popts.deskew = true;
            popts.denoise = false;
            popts.binarize = false;
            ImageBgr deskewed;
            InverseTransform2D inv;
            bool changed = false;
            if (preprocess_ocr_bgr(enhanced, popts, deskewed, inv, changed) && changed) {
                enhanced = std::move(deskewed);
            }
        }

        std::vector<uint8_t> encoded;
        bool enc_ok = encode_bgr_wic(
            enhanced.pixels.data(), enhanced.width, enhanced.height, enhanced.stride,
            false, encode_png ? 0.92f : 0.86f, false, encoded);
        if (!enc_ok) continue;

        double pw = img.page_w_pt > 10.0 ? img.page_w_pt : 595.0;
        double ph = img.page_h_pt > 10.0 ? img.page_h_pt : 842.0;
        if (cropped && enhanced.width > 0 && enhanced.height > 0) {
            double aspect = static_cast<double>(enhanced.height) / static_cast<double>(enhanced.width);
            pw = (enhanced.width > enhanced.height) ? 842.0 : 595.0;
            ph = pw * aspect;
        }

        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        if (append_jpeg_page_locked(out_doc, out_pages_enhanced, encoded, pw, ph)) {
            ++out_pages_enhanced;
        }
    }

    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        if (out_pages_enhanced > 0) {
            ok = save_pdf_doc(out_doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
        } else {
            out_error = "No pages could be enhanced.";
        }
        FPDF_CloseDocument(out_doc);
        FPDF_CloseDocument(src_doc);
    }
    return ok;
}

// =============================================================================
// 11. Compare Two PDFs (Myers Word Diff + 11x11 Gaussian SSIM HTML Report)
// =============================================================================
namespace {

std::string html_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

void push_utf8_words(const std::string& text, int page_idx, std::vector<DiffWord>& out) {
    std::istringstream iss(text);
    std::string w;
    while (iss >> w) {
        out.push_back({ std::move(w), page_idx });
    }
}

bool extract_pdf_words(
    const std::wstring& pdf_path,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    std::vector<DiffWord>& out_words,
    int& out_page_count,
    std::string& out_error) {

    out_words.clear();
    out_page_count = 0;
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(pdf_path, bytes) || bytes.empty()) {
        out_error = "Could not read PDF: " + wide_to_utf8(pdf_path);
        return false;
    }

    ensure_pdfium_ready();
    int total_chars = 0;
    {
        std::lock_guard<std::mutex> lk(pdfium_global_mutex());
        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(bytes.data(), static_cast<int>(bytes.size()), nullptr);
        if (!doc) {
            out_error = "PDFium could not open PDF: " + wide_to_utf8(pdf_path);
            return false;
        }
        out_page_count = FPDF_GetPageCount(doc);
        for (int i = 0; i < out_page_count; ++i) {
            FPDF_PAGE pg = FPDF_LoadPage(doc, i);
            if (!pg) continue;
            FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
            if (tp) {
                int n = FPDFText_CountChars(tp);
                if (n > 0) {
                    std::wstring wt(static_cast<size_t>(n) + 1, L'\0');
                    int written = FPDFText_GetText(tp, 0, n, reinterpret_cast<unsigned short*>(wt.data()));
                    if (written > 1) {
                        wt.resize(static_cast<size_t>(written - 1));
                        total_chars += written - 1;
                        push_utf8_words(wide_to_utf8(wt), i, out_words);
                    }
                }
                FPDFText_ClosePage(tp);
            }
            FPDF_ClosePage(pg);
        }
        FPDF_CloseDocument(doc);
    }

    // Fallback to OCR if the PDF is a scanned image PDF
    if (total_chars < 15 && out_page_count > 0) {
        OcrResult ocr = ocr_pdf_file(pdf_path, settings, false, cancel_flag, nullptr);
        if (ocr.success) {
            out_words.clear();
            for (const auto& p : ocr.pages) {
                push_utf8_words(p.raw_text, (std::max)(0, p.page_num - 1), out_words);
            }
        }
    }
    return true;
}

} // namespace

bool compare_pdfs(
    const std::wstring& old_pdf,
    const std::wstring& new_pdf,
    const std::wstring& out_html_report,
    const AppSettings& settings,
    const std::atomic<bool>& cancel_flag,
    std::string& out_summary,
    std::string& out_error) {

    std::vector<DiffWord> old_words, new_words;
    int old_pages = 0, new_pages = 0;
    if (!extract_pdf_words(old_pdf, settings, cancel_flag, old_words, old_pages, out_error)) return false;
    if (!extract_pdf_words(new_pdf, settings, cancel_flag, new_words, new_pages, out_error)) return false;

    DiffComparison cmp = compare_word_streams(old_words, new_words);

    // Visual SSIM similarity + interactive Overlay/Flicker/Side-by-Side page snapshots (capped to first 20 pages)
    auto base64_encode = [](const std::vector<uint8_t>& in) -> std::string {
        static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((in.size() + 2) / 3) * 4);
        size_t i = 0;
        while (i + 3 <= in.size()) {
            uint32_t v = (static_cast<uint32_t>(in[i]) << 16) | (static_cast<uint32_t>(in[i + 1]) << 8) | in[i + 2];
            out.push_back(kTbl[(v >> 18) & 63]);
            out.push_back(kTbl[(v >> 12) & 63]);
            out.push_back(kTbl[(v >> 6) & 63]);
            out.push_back(kTbl[v & 63]);
            i += 3;
        }
        if (i < in.size()) {
            uint32_t v = static_cast<uint32_t>(in[i]) << 16;
            if (i + 1 < in.size()) v |= static_cast<uint32_t>(in[i + 1]) << 8;
            out.push_back(kTbl[(v >> 18) & 63]);
            out.push_back(kTbl[(v >> 12) & 63]);
            out.push_back(i + 1 < in.size() ? kTbl[(v >> 6) & 63] : '=');
            out.push_back('=');
        }
        return out;
    };

    struct VisualPagePair {
        int page_num = 1;
        double ssim = 1.0;
        std::string old_b64;
        std::string new_b64;
    };
    std::vector<VisualPagePair> visual_pairs;

    double ssim_sum = 0.0;
    int ssim_pages = 0;
    std::vector<std::pair<int, double>> page_ssims;
    {
        std::vector<uint8_t> b1, b2;
        if (read_file_bytes(old_pdf, b1) && read_file_bytes(new_pdf, b2)) {
            ensure_pdfium_ready();
            std::lock_guard<std::mutex> lk(pdfium_global_mutex());
            FPDF_DOCUMENT d1 = FPDF_LoadMemDocument(b1.data(), static_cast<int>(b1.size()), nullptr);
            FPDF_DOCUMENT d2 = FPDF_LoadMemDocument(b2.data(), static_cast<int>(b2.size()), nullptr);
            if (d1 && d2) {
                int common = (std::min)({ old_pages, new_pages, 20 });
                for (int i = 0; i < common; ++i) {
                    RenderedPageBgr r1, r2;
                    if (render_page_bgr_locked(d1, i, 100, 950, r1) &&
                        render_page_bgr_locked(d2, i, 100, 950, r2)) {
                        double s_val = -1.0;
                        if (r1.width == r2.width && r1.height == r2.height) {
                            ImageBgr ia{ r1.width, r1.height, r1.stride, r1.pixels };
                            ImageBgr ib{ r2.width, r2.height, r2.stride, r2.pixels };
                            if (auto s = compute_ssim_bgr(ia, ib)) {
                                s_val = *s;
                                ssim_sum += *s;
                                ++ssim_pages;
                                page_ssims.emplace_back(i + 1, *s);
                            }
                        }
                        if (visual_pairs.size() < 12 && (s_val < 0.9995 || i == 0)) {
                            std::vector<uint8_t> j1, j2;
                            if (encode_bgr_wic(r1.pixels.data(), r1.width, r1.height, r1.stride, false, 0.72f, false, j1) &&
                                encode_bgr_wic(r2.pixels.data(), r2.width, r2.height, r2.stride, false, 0.72f, false, j2)) {
                                VisualPagePair vp;
                                vp.page_num = i + 1;
                                vp.ssim = s_val;
                                vp.old_b64 = base64_encode(j1);
                                vp.new_b64 = base64_encode(j2);
                                visual_pairs.push_back(std::move(vp));
                            }
                        }
                    }
                }
            }
            if (d1) FPDF_CloseDocument(d1);
            if (d2) FPDF_CloseDocument(d2);
        }
    }

    double avg_ssim = ssim_pages > 0 ? (ssim_sum / static_cast<double>(ssim_pages)) : -1.0;
    std::string old_name = wide_to_utf8(fs::path(old_pdf).filename().wstring());
    std::string new_name = wide_to_utf8(fs::path(new_pdf).filename().wstring());

    std::ostringstream html;
    html << "<!DOCTYPE html><html><head><meta charset='utf-8'>"
         << "<title>PDF Compare: " << html_escape(old_name) << " vs " << html_escape(new_name) << "</title>"
         << "<style>"
         << "body{font-family:Segoe UI,Arial,sans-serif;background:#f8fafc;color:#0f172a;margin:0;padding:24px;line-height:1.5;}"
         << ".wrap{max-width:1060px;margin:0 auto;}"
         << ".card{background:#fff;border:1px solid #e2e8f0;border-radius:10px;padding:18px 20px;margin-bottom:16px;box-shadow:0 1px 3px rgba(0,0,0,.05);}"
         << "h1{margin:0 0 8px;font-size:22px;} h2{margin:0 0 10px;font-size:17px;} .meta{color:#475569;font-size:14px;}"
         << ".stats{display:flex;gap:12px;flex-wrap:wrap;margin-top:12px;}"
         << ".pill{padding:6px 12px;border-radius:999px;font-weight:600;font-size:13px;}"
         << ".rep{background:#fef3c7;color:#92400e;} .ins{background:#dcfce7;color:#166534;} .del{background:#fee2e2;color:#991b1b;} .sim{background:#e0f2fe;color:#075985;}"
         << ".ch{border-left:4px solid #94a3b8;padding:10px 14px;margin:10px 0;background:#f8fafc;border-radius:0 8px 8px 0;}"
         << ".ch.Replaced{border-color:#d97706;} .ch.Inserted{border-color:#16a34a;} .ch.Deleted{border-color:#dc2626;}"
         << ".hdr{font-size:12px;font-weight:700;color:#475569;margin-bottom:6px;}"
         << ".old{background:#fee2e2;color:#7f1d1d;padding:4px 8px;border-radius:5px;margin:4px 0;}"
         << ".new{background:#dcfce7;color:#14532d;padding:4px 8px;border-radius:5px;margin:4px 0;}"
         << ".vbar{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin-bottom:12px;}"
         << ".btn{border:1px solid #cbd5e1;background:#f1f5f9;color:#0f172a;padding:6px 12px;border-radius:6px;cursor:pointer;font-weight:600;font-size:13px;}"
         << ".btn.active{background:#2563eb;color:#fff;border-color:#2563eb;}"
         << ".stage-overlay{position:relative;display:inline-block;max-width:100%;border:1px solid #cbd5e1;background:#fff;}"
         << ".stage-overlay img{display:block;max-width:100%;height:auto;}"
         << ".stage-overlay img.top{position:absolute;left:0;top:0;width:100%;height:100%;}"
         << ".stage-side{display:grid;grid-template-columns:1fr 1fr;gap:12px;}"
         << ".stage-side img{width:100%;border:1px solid #cbd5e1;background:#fff;}"
         << "</style></head><body><div class='wrap'><div class='card'>"
         << "<h1>PDF Comparison Report</h1>"
         << "<div class='meta'><b>Old:</b> " << html_escape(old_name) << " (" << old_pages << " pages, " << cmp.old_words << " words)<br>"
         << "<b>New:</b> " << html_escape(new_name) << " (" << new_pages << " pages, " << cmp.new_words << " words)</div>"
         << "<div class='stats'>"
         << "<span class='pill rep'>" << cmp.count(DiffKind::Replaced) << " Replaced</span>"
         << "<span class='pill ins'>" << cmp.count(DiffKind::Inserted) << " Inserted</span>"
         << "<span class='pill del'>" << cmp.count(DiffKind::Deleted) << " Deleted</span>";
    if (avg_ssim >= 0.0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Visual Similarity (SSIM): %.1f%%", (std::clamp)(avg_ssim * 100.0, 0.0, 100.0));
        html << "<span class='pill sim'>" << buf << "</span>";
    }
    html << "</div></div>";

    if (!visual_pairs.empty()) {
        html << "<div class='card'><h2>Visual Page Inspector (Overlay / Flicker / Difference / Side-by-Side)</h2>"
             << "<div class='vbar'>"
             << "<button class='btn active' id='mOv' onclick='setMode(\"ov\")'>Overlay</button>"
             << "<button class='btn' id='mDiff' onclick='setMode(\"diff\")'>Highlight Diff</button>"
             << "<button class='btn' id='mSide' onclick='setMode(\"side\")'>Side-by-Side</button>"
             << "<button class='btn' onclick='flicker()'>Flicker Old/New</button>"
             << "<label style='font-size:13px;color:#334155'>Opacity: <input id='op' type='range' min='0' max='100' value='50' oninput='setOp(this.value)'></label>"
             << "<select id='pgSel' class='btn' onchange='showPg(this.value)'>";
        for (size_t i = 0; i < visual_pairs.size(); ++i) {
            char pb[64];
            if (visual_pairs[i].ssim >= 0.0)
                std::snprintf(pb, sizeof(pb), "Page %d (SSIM %.1f%%)", visual_pairs[i].page_num, (std::clamp)(visual_pairs[i].ssim * 100.0, 0.0, 100.0));
            else
                std::snprintf(pb, sizeof(pb), "Page %d", visual_pairs[i].page_num);
            html << "<option value='" << i << "'>" << pb << "</option>";
        }
        html << "</select></div>"
             << "<div id='ovBox' class='stage-overlay'><img id='imgOld'><img id='imgNew' class='top' style='opacity:0.5'></div>"
             << "<div id='sideBox' class='stage-side' style='display:none'>"
             << "<div><div class='hdr'>OLD</div><img id='sOld'></div>"
             << "<div><div class='hdr'>NEW</div><img id='sNew'></div></div>"
             << "<script>const V=[";
        for (size_t i = 0; i < visual_pairs.size(); ++i) {
            if (i > 0) html << ",";
            html << "{o:'data:image/jpeg;base64," << visual_pairs[i].old_b64
                 << "',n:'data:image/jpeg;base64," << visual_pairs[i].new_b64 << "'}";
        }
        html << "];let cur=0,mode='ov';"
             << "function showPg(i){cur=+i;imgOld.src=sOld.src=V[cur].o;imgNew.src=sNew.src=V[cur].n;}"
             << "function setOp(v){imgNew.style.opacity=v/100;}"
             << "function flicker(){if(mode==='side')setMode('ov');const nxt=parseFloat(imgNew.style.opacity)>0.5?0:1;imgNew.style.opacity=nxt;op.value=nxt*100;}"
             << "function setMode(m){mode=m;mOv.classList.toggle('active',m==='ov');mDiff.classList.toggle('active',m==='diff');mSide.classList.toggle('active',m==='side');"
             << "ovBox.style.display=(m==='side')?'none':'inline-block';sideBox.style.display=(m==='side')?'grid':'none';"
             << "imgNew.style.mixBlendMode=(m==='diff')?'difference':'normal';if(m==='diff'){imgNew.style.opacity=1;op.value=100;}else if(m==='ov'){imgNew.style.opacity=0.5;op.value=50;}}"
             << "showPg(0);</script></div>";
    }

    if (cmp.identical()) {
        html << "<div class='card'><b>No text differences found.</b> Both PDFs contain identical extracted text.</div>";
    } else {
        html << "<div class='card'>";
        for (size_t idx = 0; idx < cmp.changes.size(); ++idx) {
            const auto& ch = cmp.changes[idx];
            const char* label = ch.kind == DiffKind::Inserted ? "Inserted" : (ch.kind == DiffKind::Deleted ? "Deleted" : "Replaced");
            html << "<div class='ch " << label << "'>"
                 << "<div class='hdr'>#" << (idx + 1) << " " << label
                 << " — Old p." << (ch.old_page + 1) << " / New p." << (ch.new_page + 1) << "</div>";
            if (!ch.old_text.empty()) html << "<div class='old'><b>Old:</b> " << html_escape(ch.old_text) << "</div>";
            if (!ch.new_text.empty()) html << "<div class='new'><b>New:</b> " << html_escape(ch.new_text) << "</div>";
            html << "</div>";
        }
        html << "</div>";
    }

    if (!page_ssims.empty()) {
        html << "<div class='card'><b>Per-Page Visual Similarity (SSIM):</b><div class='meta' style='margin-top:6px'>";
        for (size_t i = 0; i < page_ssims.size(); ++i) {
            char buf[48];
            std::snprintf(buf, sizeof(buf), "p.%d: %.1f%%", page_ssims[i].first, (std::clamp)(page_ssims[i].second * 100.0, 0.0, 100.0));
            if (i > 0) html << " &nbsp;|&nbsp; ";
            html << buf;
        }
        html << "</div></div>";
    }
    html << "</div></body></html>";

    std::string html_str = html.str();
    if (!write_file_atomic(out_html_report, html_str.data(), html_str.size(), out_error)) {
        return false;
    }

    char sbuf[256];
    if (avg_ssim >= 0.0) {
        std::snprintf(sbuf, sizeof(sbuf),
                      "%zu change(s) (%zu replaced, %zu inserted, %zu deleted) | Visual SSIM: %.1f%%",
                      cmp.changes.size(), cmp.count(DiffKind::Replaced),
                      cmp.count(DiffKind::Inserted), cmp.count(DiffKind::Deleted),
                      (std::clamp)(avg_ssim * 100.0, 0.0, 100.0));
    } else {
        std::snprintf(sbuf, sizeof(sbuf),
                      "%zu change(s) (%zu replaced, %zu inserted, %zu deleted)",
                      cmp.changes.size(), cmp.count(DiffKind::Replaced),
                      cmp.count(DiffKind::Inserted), cmp.count(DiffKind::Deleted));
    }
    out_summary = sbuf;
    return true;
}

// =============================================================================
// 12. Duplex / Alternate Merge (Interleave Fronts & Backs)
// =============================================================================
bool alternate_merge_pdfs(
    const std::wstring& pdf_odd,
    const std::wstring& pdf_even,
    bool reverse_second,
    const std::wstring& out_pdf,
    std::string& out_error) {

    std::vector<uint8_t> b1, b2;
    if (!read_file_bytes(pdf_odd, b1) || b1.empty() || !read_file_bytes(pdf_even, b2) || b2.empty()) {
        out_error = "Could not read both input PDF files.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT d1 = FPDF_LoadMemDocument(b1.data(), static_cast<int>(b1.size()), nullptr);
    FPDF_DOCUMENT d2 = FPDF_LoadMemDocument(b2.data(), static_cast<int>(b2.size()), nullptr);
    if (!d1 || !d2) {
        if (d1) FPDF_CloseDocument(d1);
        if (d2) FPDF_CloseDocument(d2);
        out_error = "PDFium could not open one of the input PDFs.";
        return false;
    }

    int n1 = FPDF_GetPageCount(d1);
    int n2 = FPDF_GetPageCount(d2);
    int mx = (std::max)(n1, n2);

    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst) {
        FPDF_CloseDocument(d1);
        FPDF_CloseDocument(d2);
        out_error = "Failed creating output PDF.";
        return false;
    }

    int dst_idx = 0;
    for (int i = 0; i < mx; ++i) {
        if (i < n1) {
            int p = i;
            if (FPDF_ImportPagesByIndex(dst, d1, &p, 1, dst_idx)) ++dst_idx;
        }
        if (i < n2) {
            int p = reverse_second ? (n2 - 1 - i) : i;
            if (FPDF_ImportPagesByIndex(dst, d2, &p, 1, dst_idx)) ++dst_idx;
        }
    }

    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    FPDF_CloseDocument(d1);
    FPDF_CloseDocument(d2);
    return ok;
}

// =============================================================================
// 13. Split Spreads in Half (Lossless Vertical / Horizontal CropBox Split)
// =============================================================================
bool split_pdf_in_half(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    bool horizontal,
    int& out_pages_created,
    std::string& out_error) {

    out_pages_created = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int n = FPDF_GetPageCount(src);
    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst) {
        FPDF_CloseDocument(src);
        out_error = "Failed creating output PDF.";
        return false;
    }

    int dst_idx = 0;
    for (int i = 0; i < n; ++i) {
        int pair[2] = { i, i };
        if (!FPDF_ImportPagesByIndex(dst, src, pair, 2, dst_idx)) continue;

        FPDF_PAGE p1 = FPDF_LoadPage(dst, dst_idx);
        FPDF_PAGE p2 = FPDF_LoadPage(dst, dst_idx + 1);
        if (p1 && p2) {
            float l = 0, b = 0, r = 0, t = 0;
            if (!FPDFPage_GetCropBox(p1, &l, &b, &r, &t) && !FPDFPage_GetMediaBox(p1, &l, &b, &r, &t)) {
                l = 0; b = 0;
                r = static_cast<float>(FPDF_GetPageWidth(p1));
                t = static_cast<float>(FPDF_GetPageHeight(p1));
            }
            if (!horizontal) {
                float mid_x = 0.5f * (l + r);
                FPDFPage_SetCropBox(p1, l, b, mid_x, t);
                FPDFPage_SetMediaBox(p1, l, b, mid_x, t);
                FPDFPage_SetCropBox(p2, mid_x, b, r, t);
                FPDFPage_SetMediaBox(p2, mid_x, b, r, t);
            } else {
                float mid_y = 0.5f * (b + t);
                FPDFPage_SetCropBox(p1, l, mid_y, r, t);
                FPDFPage_SetMediaBox(p1, l, mid_y, r, t);
                FPDFPage_SetCropBox(p2, l, b, r, mid_y);
                FPDFPage_SetMediaBox(p2, l, b, r, mid_y);
            }
        }
        if (p1) FPDF_ClosePage(p1);
        if (p2) FPDF_ClosePage(p2);
        dst_idx += 2;
    }

    out_pages_created = dst_idx;
    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    FPDF_CloseDocument(src);
    return ok;
}

// =============================================================================
// 14. Organize / Reverse / Delete / Reorder / Insert Blank Pages
// =============================================================================
bool organize_pdf_pages(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& spec,
    int& out_final_pages,
    std::string& out_error) {

    out_final_pages = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int total = FPDF_GetPageCount(src);
    if (total <= 0) {
        FPDF_CloseDocument(src);
        out_error = "Input PDF has no pages.";
        return false;
    }

    std::string s = trim(spec);
    std::string low = s;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    auto parse_list = [&](const std::string& expr) {
        std::vector<int> idxs;
        std::istringstream ss(expr);
        std::string tok;
        while (std::getline(ss, tok, ',')) {
            tok = trim(tok);
            if (tok.empty()) continue;
            size_t dash = tok.find('-');
            try {
                if (dash != std::string::npos) {
                    int a = std::stoi(trim(tok.substr(0, dash)));
                    int b = std::stoi(trim(tok.substr(dash + 1)));
                    int step = (a <= b) ? 1 : -1;
                    for (int p = a; (step > 0 ? p <= b : p >= b); p += step) {
                        if (p >= 1 && p <= total) idxs.push_back(p - 1);
                    }
                } else {
                    int p = std::stoi(tok);
                    if (p >= 1 && p <= total) idxs.push_back(p - 1);
                }
            } catch (...) {}
        }
        return idxs;
    };

    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst) {
        FPDF_CloseDocument(src);
        out_error = "Failed creating output PDF.";
        return false;
    }

    if (low == "reverse" || low.empty()) {
        std::vector<int> rev;
        rev.reserve(static_cast<size_t>(total));
        for (int i = total - 1; i >= 0; --i) rev.push_back(i);
        FPDF_ImportPagesByIndex(dst, src, rev.data(), static_cast<unsigned long>(rev.size()), 0);
    } else if (low.rfind("delete:", 0) == 0) {
        auto del = parse_list(s.substr(7));
        std::vector<bool> skip(static_cast<size_t>(total), false);
        for (int idx : del) skip[static_cast<size_t>(idx)] = true;
        std::vector<int> keep;
        for (int i = 0; i < total; ++i) if (!skip[static_cast<size_t>(i)]) keep.push_back(i);
        if (keep.empty()) {
            FPDF_CloseDocument(dst);
            FPDF_CloseDocument(src);
            out_error = "Cannot delete all pages from the PDF.";
            return false;
        }
        FPDF_ImportPagesByIndex(dst, src, keep.data(), static_cast<unsigned long>(keep.size()), 0);
    } else if (low.rfind("insert_blank:", 0) == 0) {
        int after_p = 0;
        try { after_p = std::stoi(trim(s.substr(13))); } catch (...) { after_p = 0; }
        after_p = (std::clamp)(after_p, 0, total);
        std::vector<int> all_idx(static_cast<size_t>(total));
        for (int i = 0; i < total; ++i) all_idx[static_cast<size_t>(i)] = i;
        FPDF_ImportPagesByIndex(dst, src, all_idx.data(), static_cast<unsigned long>(all_idx.size()), 0);
        double w = 595.28, h = 841.89;
        if (FPDF_PAGE ref = FPDF_LoadPage(src, (std::min)(after_p, total - 1))) {
            w = FPDF_GetPageWidth(ref);
            h = FPDF_GetPageHeight(ref);
            FPDF_ClosePage(ref);
        }
        FPDF_PAGE blank = FPDFPage_New(dst, after_p, w, h);
        if (blank) {
            FPDFPage_GenerateContent(blank);
            FPDF_ClosePage(blank);
        }
    } else {
        auto order = parse_list(s);
        if (order.empty()) {
            FPDF_CloseDocument(dst);
            FPDF_CloseDocument(src);
            out_error = "Invalid page specification. Examples: reverse, delete:2,4-5, 3,1,1,2-4, insert_blank:2";
            return false;
        }
        FPDF_ImportPagesByIndex(dst, src, order.data(), static_cast<unsigned long>(order.size()), 0);
    }

    out_final_pages = FPDF_GetPageCount(dst);
    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    FPDF_CloseDocument(src);
    return ok;
}

// =============================================================================
// 15. Standardize Page Dimensions (Lossless Vector Scale & Center to A4 / Letter)
// =============================================================================
bool standardize_pdf_page_size(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int size_preset,
    bool fill_instead_of_fit,
    std::string& out_error) {

    double tw = 595.28, th = 841.89; // A4 Portrait
    if (size_preset == 1) { tw = 841.89; th = 595.28; }
    else if (size_preset == 2) { tw = 612.0; th = 792.0; }
    else if (size_preset == 3) { tw = 792.0; th = 612.0; }

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int n = FPDF_GetPageCount(src);
    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst) {
        FPDF_CloseDocument(src);
        out_error = "Failed creating output PDF.";
        return false;
    }

    for (int i = 0; i < n; ++i) {
        double sw = 595.28, sh = 841.89;
        if (FPDF_PAGE sp = FPDF_LoadPage(src, i)) {
            sw = FPDF_GetPageWidth(sp);
            sh = FPDF_GetPageHeight(sp);
            FPDF_ClosePage(sp);
        }
        if (sw <= 1.0) sw = tw;
        if (sh <= 1.0) sh = th;

        FPDF_XOBJECT xobj = FPDF_NewXObjectFromPage(dst, src, i);
        FPDF_PAGE dp = FPDFPage_New(dst, i, tw, th);
        if (xobj && dp) {
            FPDF_PAGEOBJECT form = FPDF_NewFormObjectFromXObject(xobj);
            if (form) {
                double sx = tw / sw;
                double sy = th / sh;
                double sc = fill_instead_of_fit ? (std::max)(sx, sy) : (std::min)(sx, sy);
                double tx = 0.5 * (tw - sw * sc);
                double ty = 0.5 * (th - sh * sc);
                FPDFPageObj_Transform(form, sc, 0.0, 0.0, sc, tx, ty);
                FPDFPage_InsertObject(dp, form);
            }
            FPDFPage_GenerateContent(dp);
        }
        if (dp) FPDF_ClosePage(dp);
        if (xobj) FPDF_CloseXObject(xobj);
    }

    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    FPDF_CloseDocument(src);
    return ok;
}

// =============================================================================
// 16. N-Up (2, 4, 6, or 9 Pages per A4 Sheet via FPDF_ImportNPagesToOne)
// =============================================================================
bool nup_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int pages_per_sheet,
    bool landscape,
    std::string& out_error) {

    size_t cols = 2, rows = 1;
    if (pages_per_sheet == 4) { cols = 2; rows = 2; }
    else if (pages_per_sheet == 6) { cols = landscape ? 3 : 2; rows = landscape ? 2 : 3; }
    else if (pages_per_sheet == 9) { cols = 3; rows = 3; }
    else { cols = landscape ? 2 : 1; rows = landscape ? 1 : 2; }

    float out_w = landscape ? 841.89f : 595.28f;
    float out_h = landscape ? 595.28f : 841.89f;

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }

    FPDF_DOCUMENT dst = FPDF_ImportNPagesToOne(src, out_w, out_h, cols, rows);
    if (!dst) {
        FPDF_CloseDocument(src);
        out_error = "PDFium N-Up layout failed.";
        return false;
    }

    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    FPDF_CloseDocument(src);
    return ok;
}

// =============================================================================
// 17. Crop Margins (Lossless CropBox/MediaBox Trim in Millimeters)
// =============================================================================
bool crop_pdf_margins(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    double left_mm,
    double top_mm,
    double right_mm,
    double bottom_mm,
    std::string& out_error) {

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    constexpr double kMmToPt = 72.0 / 25.4;
    float dl = static_cast<float>((std::max)(0.0, left_mm) * kMmToPt);
    float dt = static_cast<float>((std::max)(0.0, top_mm) * kMmToPt);
    float dr = static_cast<float>((std::max)(0.0, right_mm) * kMmToPt);
    float db = static_cast<float>((std::max)(0.0, bottom_mm) * kMmToPt);

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }

    int n = FPDF_GetPageCount(doc);
    for (int i = 0; i < n; ++i) {
        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
        if (!pg) continue;
        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPage_GetCropBox(pg, &l, &b, &r, &t) && !FPDFPage_GetMediaBox(pg, &l, &b, &r, &t)) {
            l = 0; b = 0;
            r = static_cast<float>(FPDF_GetPageWidth(pg));
            t = static_cast<float>(FPDF_GetPageHeight(pg));
        }
        float nl = l + dl, nb = b + db, nr = r - dr, nt = t - dt;
        if (nr - nl >= 36.0f && nt - nb >= 36.0f) {
            FPDFPage_SetCropBox(pg, nl, nb, nr, nt);
            FPDFPage_SetMediaBox(pg, nl, nb, nr, nt);
        }
        FPDF_ClosePage(pg);
    }

    bool ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 18. Add Page Numbers & Header/Footer (Full Greek + English Unicode CID Font)
// =============================================================================
bool add_page_numbers_header_footer_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    const std::string& header_text,
    const std::string& footer_text,
    bool add_page_numbers,
    bool format_x_of_y,
    int number_position,
    int font_size_pt,
    std::string& out_error) {

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }
    const auto& font_ttf = get_system_unicode_ttf();
    if (font_ttf.empty()) {
        out_error = "Could not load Windows TrueType font.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    FPDF_FONT font = FPDFText_LoadFont(doc, font_ttf.data(), static_cast<uint32_t>(font_ttf.size()),
                                       FPDF_FONT_TRUETYPE, TRUE);
    if (!font) {
        FPDF_CloseDocument(doc);
        out_error = "Failed loading Unicode CID font.";
        return false;
    }

    float fsize = static_cast<float>((std::clamp)(font_size_pt, 7, 32));
    int n = FPDF_GetPageCount(doc);
    std::wstring w_hdr = utf8_to_wide(trim(header_text));
    std::wstring w_ftr = utf8_to_wide(trim(footer_text));

    auto place_text = [&](FPDF_PAGE pg, const std::wstring& wt, int align, double y) {
        if (wt.empty()) return;
        FPDF_PAGEOBJECT tobj = FPDFPageObj_CreateTextObj(doc, font, fsize);
        if (!tobj) return;
        FPDFText_SetText(tobj, reinterpret_cast<FPDF_WIDESTRING>(wt.c_str()));
        FPDFPageObj_SetFillColor(tobj, 45, 45, 45, 235);
        float l = 0, b = 0, r = 0, t = 0;
        double tw = 40.0;
        if (FPDFPageObj_GetBounds(tobj, &l, &b, &r, &t)) tw = r - l;
        double pw = FPDF_GetPageWidth(pg);
        double x = 32.0;
        if (align == 1) x = 0.5 * (pw - tw);
        else if (align == 2) x = (std::max)(24.0, pw - tw - 32.0);
        FPDFPageObj_Transform(tobj, 1.0, 0.0, 0.0, 1.0, x, y);
        FPDFPage_InsertObject(pg, tobj);
    };

    for (int i = 0; i < n; ++i) {
        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
        if (!pg) continue;
        double ph = FPDF_GetPageHeight(pg);
        if (!w_hdr.empty()) place_text(pg, w_hdr, 1, ph - 28.0);
        if (!w_ftr.empty()) place_text(pg, w_ftr, (add_page_numbers && number_position == 0) ? 0 : 1, 18.0);
        if (add_page_numbers) {
            std::wstring num_w = format_x_of_y
                ? (L"Page " + std::to_wstring(i + 1) + L" / " + std::to_wstring(n))
                : std::to_wstring(i + 1);
            int align = 1;
            double y = 18.0;
            if (number_position == 1) { align = 2; y = 18.0; }
            else if (number_position == 2) { align = 0; y = 18.0; }
            else if (number_position == 3) { align = 2; y = ph - 28.0; }
            else if (number_position == 4) { align = 1; y = ph - 28.0; }
            place_text(pg, num_w, align, y);
        }
        FPDFPage_GenerateContent(pg);
        FPDF_ClosePage(pg);
    }

    bool ok = save_pdf_doc(doc, out_pdf, FPDF_SUBSET_NEW_FONTS | FPDF_NO_INCREMENTAL, 0, out_error);
    FPDFFont_Close(font);
    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 19. Flatten Forms, Strip Annotations, & Sanitize Metadata
// =============================================================================
bool flatten_and_strip_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    bool flatten_forms,
    bool strip_annotations,
    bool strip_metadata,
    int& out_annots_removed,
    std::string& out_error) {

    out_annots_removed = 0;
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }

    int n = FPDF_GetPageCount(doc);
    for (int i = 0; i < n; ++i) {
        FPDF_PAGE pg = FPDF_LoadPage(doc, i);
        if (!pg) continue;
        if (strip_annotations) {
            int ac = FPDFPage_GetAnnotCount(pg);
            for (int k = ac - 1; k >= 0; --k) {
                if (FPDFPage_RemoveAnnot(pg, k)) ++out_annots_removed;
            }
        }
        if (flatten_forms) {
            FPDFPage_Flatten(pg, FLAT_NORMALDISPLAY);
        }
        FPDFPage_GenerateContent(pg);
        FPDF_ClosePage(pg);
    }

    bool ok = false;
    if (strip_metadata) {
        FPDF_DOCUMENT clean = FPDF_CreateNewDocument();
        if (clean && FPDF_ImportPages(clean, doc, nullptr, 0)) {
            ok = save_pdf_doc(clean, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
        } else {
            out_error = "Failed stripping metadata into clean PDF.";
        }
        if (clean) FPDF_CloseDocument(clean);
    } else {
        ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    }

    FPDF_CloseDocument(doc);
    return ok;
}

// =============================================================================
// 20. Convert Multi-Page TIFF / JPG / PNG / BMP / WebP -> Clean PDF (Windows WIC)
// =============================================================================
bool convert_images_or_tiff_to_pdf(
    const std::vector<std::wstring>& input_files,
    const std::wstring& out_pdf,
    bool enhance_scan,
    int& out_pages_added,
    std::string& out_error) {

    out_pages_added = 0;
    if (input_files.empty()) {
        out_error = "No input image files provided.";
        return false;
    }

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(co_hr);
    IWICImagingFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        if (need_uninit) CoUninitialize();
        out_error = "Failed initializing Windows Imaging Component (WIC).";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());
    FPDF_DOCUMENT dst = FPDF_CreateNewDocument();
    if (!dst) {
        factory->Release();
        if (need_uninit) CoUninitialize();
        out_error = "Failed creating output PDF.";
        return false;
    }

    for (const auto& fpath : input_files) {
        IWICBitmapDecoder* decoder = nullptr;
        if (FAILED(factory->CreateDecoderFromFilename(fpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder))) {
            continue;
        }
        UINT frame_count = 0;
        if (FAILED(decoder->GetFrameCount(&frame_count))) frame_count = 1;

        for (UINT fi = 0; fi < frame_count; ++fi) {
            IWICBitmapFrameDecode* frame = nullptr;
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(decoder->GetFrame(fi, &frame)) &&
                SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                UINT w = 0, h = 0;
                double dpi_x = 150.0, dpi_y = 150.0;
                frame->GetResolution(&dpi_x, &dpi_y);
                if (dpi_x < 50.0 || dpi_x > 1200.0) dpi_x = 150.0;
                if (dpi_y < 50.0 || dpi_y > 1200.0) dpi_y = 150.0;
                if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0) {
                    UINT stride = w * 3;
                    ImageBgr bgr;
                    bgr.width = static_cast<int>(w);
                    bgr.height = static_cast<int>(h);
                    bgr.stride = static_cast<int>(stride);
                    bgr.pixels.resize(static_cast<size_t>(stride) * static_cast<size_t>(h));
                    if (SUCCEEDED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(bgr.pixels.size()), bgr.pixels.data()))) {
                        ImageBgr final_img = std::move(bgr);
                        if (enhance_scan) {
                            ImageBgr enh;
                            bool cropped = false;
                            if (enhance_camera_photo_bgr(final_img, ScanLook::Colour, 75, true, cropped, enh)) {
                                final_img = std::move(enh);
                            }
                        }
                        std::vector<uint8_t> jpeg;
                        if (encode_bgr_wic(final_img.pixels.data(), final_img.width, final_img.height,
                                           final_img.stride, false, 0.85f, false, jpeg) && !jpeg.empty()) {
                            double pw = (static_cast<double>(final_img.width) / dpi_x) * 72.0;
                            double ph = (static_cast<double>(final_img.height) / dpi_y) * 72.0;
                            if (pw > 900.0 || ph > 1200.0) {
                                double sc = (final_img.width > final_img.height) ? (841.89 / pw) : (595.28 / pw);
                                pw *= sc;
                                ph *= sc;
                            }
                            if (append_jpeg_page_locked(dst, out_pages_added, jpeg, pw, ph)) {
                                ++out_pages_added;
                            }
                        }
                    }
                }
            }
            if (conv) conv->Release();
            if (frame) frame->Release();
        }
        decoder->Release();
    }

    factory->Release();
    if (need_uninit) CoUninitialize();

    if (out_pages_added == 0) {
        FPDF_CloseDocument(dst);
        out_error = "No readable image frames found in the selected files.";
        return false;
    }

    bool ok = save_pdf_doc(dst, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(dst);
    return ok;
}

// =============================================================================
// 21. Export PDF Pages to PNG or JPEG Images
// =============================================================================
bool export_pdf_to_images(
    const std::wstring& in_pdf,
    const std::wstring& out_dir,
    bool as_png,
    int dpi,
    std::vector<std::wstring>& out_files,
    std::string& out_error) {

    out_files.clear();
    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    std::error_code ec;
    fs::create_directories(fs::path(out_dir), ec);
    std::wstring stem = fs::path(in_pdf).stem().wstring();
    std::wstring ext = as_png ? L".png" : L".jpg";
    int clamped_dpi = (std::clamp)(dpi, 72, 400);

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT src = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!src) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int n = FPDF_GetPageCount(src);
    for (int i = 0; i < n; ++i) {
        RenderedPageBgr img;
        if (!render_page_bgr_locked(src, i, clamped_dpi, 4000, img)) continue;
        std::vector<uint8_t> enc;
        if (!encode_bgr_wic(img.pixels.data(), img.width, img.height, img.stride, as_png, 0.88f, false, enc) || enc.empty()) {
            continue;
        }
        wchar_t num_buf[16];
        std::swprintf(num_buf, 16, L"_p%03d", i + 1);
        std::wstring out_p = (fs::path(out_dir) / (stem + num_buf + ext)).wstring();
        std::string werr;
        if (write_file_atomic(out_p, enc.data(), enc.size(), werr)) {
            out_files.push_back(out_p);
        }
    }
    FPDF_CloseDocument(src);

    if (out_files.empty()) {
        out_error = "No page images could be exported.";
        return false;
    }
    return true;
}

// =============================================================================
// 22. Fast Native PDFium Page Preview Renderer (32bpp BGRA for Win32 Preview Pane)
// =============================================================================
bool render_pdf_page_preview_bgra(
    const std::wstring& pdf_path,
    int page_idx_0based,
    int max_w,
    int max_h,
    std::vector<uint8_t>& out_bgra,
    int& out_w,
    int& out_h,
    int& out_page_count) {

    out_bgra.clear();
    out_w = 0;
    out_h = 0;
    out_page_count = 0;

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(pdf_path, pdf_bytes) || pdf_bytes.empty()) return false;

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) return false;

    out_page_count = FPDF_GetPageCount(doc);
    if (out_page_count <= 0) {
        FPDF_CloseDocument(doc);
        return false;
    }
    int idx = (std::clamp)(page_idx_0based, 0, out_page_count - 1);

    FPDF_PAGE pg = FPDF_LoadPage(doc, idx);
    if (!pg) {
        FPDF_CloseDocument(doc);
        return false;
    }

    double pw = FPDF_GetPageWidth(pg);
    double ph = FPDF_GetPageHeight(pg);
    if (pw <= 1.0) pw = 595.0;
    if (ph <= 1.0) ph = 842.0;

    int mw = (std::clamp)(max_w, 120, 1600);
    int mh = (std::clamp)(max_h, 120, 1600);
    double sc = (std::min)(static_cast<double>(mw) / pw, static_cast<double>(mh) / ph);
    int rw = (std::max)(1, static_cast<int>(std::lround(pw * sc)));
    int rh = (std::max)(1, static_cast<int>(std::lround(ph * sc)));

    FPDF_BITMAP bmp = FPDFBitmap_Create(rw, rh, 0);
    if (!bmp) {
        FPDF_ClosePage(pg);
        FPDF_CloseDocument(doc);
        return false;
    }

    FPDFBitmap_FillRect(bmp, 0, 0, rw, rh, 0xFFFFFFFF);
    FPDF_RenderPageBitmap(bmp, pg, 0, 0, rw, rh, 0, FPDF_ANNOT | FPDF_LCD_TEXT);

    int stride = FPDFBitmap_GetStride(bmp);
    const auto* buf = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp));
    if (buf && stride >= rw * 4) {
        out_w = rw;
        out_h = rh;
        out_bgra.resize(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4);
        for (int y = 0; y < rh; ++y) {
            std::memcpy(out_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(rw) * 4,
                        buf + static_cast<size_t>(y) * static_cast<size_t>(stride),
                        static_cast<size_t>(rw) * 4);
        }
    }

    FPDFBitmap_Destroy(bmp);
    FPDF_ClosePage(pg);
    FPDF_CloseDocument(doc);
    return !out_bgra.empty();
}

// =============================================================================
// 23. Quick Single-Page Lossless Rotate & Delete (for MainWindow Edit PDF button)
// =============================================================================
bool rotate_single_page_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int page_idx_0based,
    int delta_deg_cw,
    std::string& out_error) {

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int n = FPDF_GetPageCount(doc);
    if (page_idx_0based < 0 || page_idx_0based >= n) {
        FPDF_CloseDocument(doc);
        out_error = "Page index out of range.";
        return false;
    }

    FPDF_PAGE pg = FPDF_LoadPage(doc, page_idx_0based);
    if (pg) {
        int cur = FPDFPage_GetRotation(pg); // 0=0, 1=90, 2=180, 3=270
        int step = ((delta_deg_cw / 90) % 4 + 4) % 4;
        FPDFPage_SetRotation(pg, (cur + step) % 4);
        FPDF_ClosePage(pg);
    }

    bool ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(doc);
    return ok;
}

bool delete_single_page_pdf(
    const std::wstring& in_pdf,
    const std::wstring& out_pdf,
    int page_idx_0based,
    std::string& out_error) {

    std::vector<uint8_t> pdf_bytes;
    if (!read_file_bytes(in_pdf, pdf_bytes) || pdf_bytes.empty()) {
        out_error = "Could not read input PDF.";
        return false;
    }

    ensure_pdfium_ready();
    std::lock_guard<std::mutex> lk(pdfium_global_mutex());

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
    if (!doc) {
        out_error = "PDFium could not open input PDF.";
        return false;
    }
    int n = FPDF_GetPageCount(doc);
    if (n <= 1) {
        FPDF_CloseDocument(doc);
        out_error = "Cannot delete the only page of a 1-page PDF.";
        return false;
    }
    if (page_idx_0based < 0 || page_idx_0based >= n) {
        FPDF_CloseDocument(doc);
        out_error = "Page index out of range.";
        return false;
    }

    FPDFPage_Delete(doc, page_idx_0based);
    bool ok = save_pdf_doc(doc, out_pdf, FPDF_NO_INCREMENTAL, 0, out_error);
    FPDF_CloseDocument(doc);
    return ok;
}

} // namespace docvault

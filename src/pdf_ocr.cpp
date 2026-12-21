#include "pdf_ocr.h"
#include "pdf_enhance.h"
#include "text_utils.h"

#include <windows.h>
#include <winrt/Windows.Data.Pdf.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>

#include <fpdfview.h>
#include <fpdf_text.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

namespace docvault {

namespace fs = std::filesystem;

namespace {

std::once_flag g_pdfium_init_once;
std::mutex g_pdfium_mutex;

void ensure_pdfium_initialized() {
    std::call_once(g_pdfium_init_once, []() {
        FPDF_LIBRARY_CONFIG cfg{};
        cfg.version = 2;
        FPDF_InitLibraryWithConfig(&cfg);
    });
}

fs::path get_exe_directory() {
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    return fs::path(exe_path).parent_path();
}

bool file_exists_utf8(const std::string& path_utf8) {
    if (path_utf8.empty()) return false;
    std::wstring w = utf8_to_wide(path_utf8);
    DWORD attr = GetFileAttributesW(w.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool dir_exists_utf8(const std::string& path_utf8) {
    if (path_utf8.empty()) return false;
    std::wstring w = utf8_to_wide(path_utf8);
    DWORD attr = GetFileAttributesW(w.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool is_usable_embedded_text(const std::string& utf8) {
    if (utf8.empty()) return false;
    std::wstring w = utf8_to_wide(utf8);
    int good_chars = 0;
    int bad_chars = 0;
    for (wchar_t ch : w) {
        if (ch == 0xFFFD || (ch < 0x20 && ch != L'\r' && ch != L'\n' && ch != L'\t')) {
            ++bad_chars;
        } else if (iswalnum(ch) || (ch >= 0x0370 && ch <= 0x03FF)) {
            ++good_chars;
        }
    }
    if (good_chars < 25) return false;
    if (bad_chars > 0 && bad_chars * 4 > good_chars) return false;
    return true;
}

std::wstring make_temp_image_path(uint32_t page_index, const wchar_t* ext) {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    wchar_t file_name[128]{};
    static std::atomic<uint64_t> seq{ 0 };
    uint64_t id = seq.fetch_add(1) + 1;
    swprintf_s(file_name, L"docvault_%lu_%llu_%llu_p%u.%s",
               GetCurrentProcessId(), GetTickCount64(), id, page_index, ext);
    return std::wstring(temp_dir) + file_name;
}

bool write_bytes_to_file(const std::wstring& path, const void* data, size_t len) {
    HANDLE hOut = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) return false;
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = len;
    bool ok = true;
    while (remaining > 0) {
        DWORD chunk = static_cast<DWORD>((std::min<size_t>)(remaining, 4 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(hOut, ptr, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }
    CloseHandle(hOut);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

// Fast native PDFium rendering straight to a 24-bit bottom-up BMP file (~5-10x faster than WinRT PNG)
bool render_pdfium_page_to_bmp_file(
    FPDF_DOCUMENT fdoc,
    int page_index,
    int render_dpi,
    bool preprocess_scans,
    bool for_tesseract,
    const std::wstring& out_bmp_path) {

    ImageBgr img;
    {
        std::lock_guard<std::mutex> lock(g_pdfium_mutex);
        FPDF_PAGE page = FPDF_LoadPage(fdoc, page_index);
        if (!page) return false;

        double pt_w = FPDF_GetPageWidth(page);
        double pt_h = FPDF_GetPageHeight(page);
        if (pt_w <= 0.0 || pt_h <= 0.0) {
            FPDF_ClosePage(page);
            return false;
        }

        double scale = static_cast<double>((std::clamp)(render_dpi, 100, 400)) / 72.0;
        int dest_w = static_cast<int>(std::lround(pt_w * scale));
        int dest_h = static_cast<int>(std::lround(pt_h * scale));
        constexpr int kMaxDim = 3200;
        if (dest_w > kMaxDim || dest_h > kMaxDim) {
            double ratio = static_cast<double>(kMaxDim) / static_cast<double>((std::max)(dest_w, dest_h));
            dest_w = static_cast<int>(std::lround(dest_w * ratio));
            dest_h = static_cast<int>(std::lround(dest_h * ratio));
        }
        if (dest_w < 100) dest_w = 100;
        if (dest_h < 100) dest_h = 100;

        FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(dest_w, dest_h, FPDFBitmap_BGR, nullptr, 0);
        if (!bitmap) {
            FPDF_ClosePage(page);
            return false;
        }

        FPDFBitmap_FillRect(bitmap, 0, 0, dest_w, dest_h, 0xFFFFFFFF);
        FPDF_RenderPageBitmap(bitmap, page, 0, 0, dest_w, dest_h, 0, FPDF_ANNOT | FPDF_PRINTING);

        const uint8_t* src = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bitmap));
        int src_stride = FPDFBitmap_GetStride(bitmap);
        img.width = dest_w;
        img.height = dest_h;
        img.stride = dest_w * 3;
        img.pixels.resize(static_cast<size_t>(img.stride) * static_cast<size_t>(dest_h));
        for (int y = 0; y < dest_h; ++y) {
            std::memcpy(
                img.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(img.stride),
                src + static_cast<size_t>(y) * static_cast<size_t>(src_stride),
                static_cast<size_t>(img.stride));
        }

        FPDFBitmap_Destroy(bitmap);
        FPDF_ClosePage(page);
    }

    const ImageBgr* to_write = &img;
    ImageBgr processed;
    if (preprocess_scans) {
        OcrPreprocessOptions opts;
        opts.deskew = true;
        opts.denoise = for_tesseract;
        opts.binarize = for_tesseract;
        InverseTransform2D inv;
        bool changed = false;
        if (preprocess_ocr_bgr(img, opts, processed, inv, changed) && changed) {
            to_write = &processed;
        }
    }

    int row_bytes = to_write->width * 3;
    int bmp_stride = (row_bytes + 3) & ~3;
    uint32_t pixel_bytes = static_cast<uint32_t>(bmp_stride) * static_cast<uint32_t>(to_write->height);
    uint32_t total_size = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + pixel_bytes;

    std::vector<uint8_t> bmp_bytes(total_size, 0);

    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42; // 'BM'
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = total_size;

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = to_write->width;
    bih.biHeight = to_write->height; // Standard bottom-up DIB (universally supported by OpenCV & Tesseract)
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = pixel_bytes;

    std::memcpy(bmp_bytes.data(), &bfh, sizeof(bfh));
    std::memcpy(bmp_bytes.data() + sizeof(bfh), &bih, sizeof(bih));

    uint8_t* dst = bmp_bytes.data() + bfh.bfOffBits;
    for (int y = 0; y < to_write->height; ++y) {
        const uint8_t* srow = to_write->pixels.data() +
            static_cast<size_t>(to_write->height - 1 - y) * static_cast<size_t>(to_write->stride);
        uint8_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(bmp_stride);
        std::memcpy(drow, srow, static_cast<size_t>(row_bytes));
    }

    return write_bytes_to_file(out_bmp_path, bmp_bytes.data(), bmp_bytes.size());
}

// -----------------------------------------------------------------------------
// Minimal, lossless UTF-8 JSON helpers for PaddleOCR worker IPC
// -----------------------------------------------------------------------------
std::string json_escape_utf8(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

void append_codepoint_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool parse_hex4(const std::string& s, size_t pos, uint32_t& out) {
    if (pos + 4 > s.size()) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < 4; ++i) {
        char ch = s[pos + i];
        v <<= 4;
        if (ch >= '0' && ch <= '9') v |= static_cast<uint32_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') v |= static_cast<uint32_t>(10 + (ch - 'a'));
        else if (ch >= 'A' && ch <= 'F') v |= static_cast<uint32_t>(10 + (ch - 'A'));
        else return false;
    }
    out = v;
    return true;
}

bool find_json_key_value_pos(const std::string& json, const std::string& key, size_t& out_pos) {
    std::string needle = "\"" + key + "\"";
    size_t i = 0;
    bool in_str = false;
    int depth = 0;
    while (i < json.size()) {
        char c = json[i];
        if (!in_str) {
            if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (depth > 0) --depth;
            } else if (c == '"') {
                if (depth <= 1 && i + needle.size() <= json.size() && json.compare(i, needle.size(), needle) == 0) {
                    size_t j = i + needle.size();
                    while (j < json.size() && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
                    if (j < json.size() && json[j] == ':') {
                        ++j;
                        while (j < json.size() && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
                        out_pos = j;
                        return true;
                    }
                }
                in_str = true;
            }
        } else {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                in_str = false;
            }
        }
        ++i;
    }
    return false;
}

bool json_extract_string(const std::string& json, const std::string& key, std::string& out_val) {
    size_t pos = 0;
    if (!find_json_key_value_pos(json, key, pos)) return false;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;

    std::string res;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') {
            out_val = std::move(res);
            return true;
        }
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
                case '"':  res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                case '/':  res.push_back('/'); break;
                case 'b':  res.push_back('\b'); break;
                case 'f':  res.push_back('\f'); break;
                case 'n':  res.push_back('\n'); break;
                case 'r':  res.push_back('\r'); break;
                case 't':  res.push_back('\t'); break;
                case 'u': {
                    uint32_t u1 = 0;
                    if (parse_hex4(json, pos, u1)) {
                        pos += 4;
                        if (u1 >= 0xD800 && u1 <= 0xDBFF && pos + 6 <= json.size() &&
                            json[pos] == '\\' && json[pos + 1] == 'u') {
                            uint32_t u2 = 0;
                            if (parse_hex4(json, pos + 2, u2) && u2 >= 0xDC00 && u2 <= 0xDFFF) {
                                pos += 6;
                                uint32_t cp = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                                append_codepoint_utf8(res, cp);
                                break;
                            }
                        }
                        append_codepoint_utf8(res, u1);
                    }
                    break;
                }
                default:
                    res.push_back(esc);
                    break;
            }
        } else {
            res.push_back(c);
        }
    }
    return false;
}

bool json_extract_bool(const std::string& json, const std::string& key, bool default_val) {
    size_t pos = 0;
    if (!find_json_key_value_pos(json, key, pos)) return default_val;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return default_val;
}

double json_extract_number(const std::string& json, const std::string& key, double default_val) {
    size_t pos = 0;
    if (!find_json_key_value_pos(json, key, pos)) return default_val;
    try {
        size_t consumed = 0;
        double v = std::stod(json.substr(pos), &consumed);
        return consumed > 0 ? v : default_val;
    } catch (...) {
        return default_val;
    }
}

// Extracts top-level JSON objects from an array value: "results": [ {...}, {...} ]
bool json_extract_object_array(const std::string& json, const std::string& key, std::vector<std::string>& out_objs) {
    out_objs.clear();
    size_t pos = 0;
    if (!find_json_key_value_pos(json, key, pos)) return false;
    if (pos >= json.size() || json[pos] != '[') return false;
    ++pos;

    bool in_str = false;
    int obj_depth = 0;
    size_t obj_start = std::string::npos;

    while (pos < json.size()) {
        char c = json[pos];
        if (!in_str) {
            if (c == '"') {
                in_str = true;
            } else if (c == '{') {
                if (obj_depth == 0) obj_start = pos;
                ++obj_depth;
            } else if (c == '}') {
                if (obj_depth > 0) --obj_depth;
                if (obj_depth == 0 && obj_start != std::string::npos) {
                    out_objs.push_back(json.substr(obj_start, pos - obj_start + 1));
                    obj_start = std::string::npos;
                }
            } else if (c == ']' && obj_depth == 0) {
                return true;
            }
        } else {
            if (c == '\\') {
                ++pos;
            } else if (c == '"') {
                in_str = false;
            }
        }
        ++pos;
    }
    return !out_objs.empty();
}

// -----------------------------------------------------------------------------
// Persistent PaddleOCR Python worker bridge (supports single & batched GPU OCR)
// -----------------------------------------------------------------------------
class PaddleWorkerSession {
public:
    ~PaddleWorkerSession() {
        stop_locked();
    }

    bool ocr_batch(
        const AppSettings& settings,
        const std::vector<std::wstring>& image_paths,
        const std::atomic<bool>& cancel_flag,
        std::vector<std::string>& out_texts,
        std::string& out_device,
        std::string& out_error) {

        std::lock_guard<std::mutex> lk(mu_);
        out_texts.assign(image_paths.size(), {});
        if (image_paths.empty()) return true;

        if (!ensure_started_locked(settings, cancel_flag, out_error)) {
            return false;
        }

        std::string req;
        if (image_paths.size() == 1) {
            req = std::string("{\"cmd\":\"ocr\",\"image_path\":\"") +
                  json_escape_utf8(wide_to_utf8(image_paths[0])) + "\"}\n";
        } else {
            req = "{\"cmd\":\"ocr_batch\",\"image_paths\":[";
            for (size_t i = 0; i < image_paths.size(); ++i) {
                if (i > 0) req += ",";
                req += "\"" + json_escape_utf8(wide_to_utf8(image_paths[i])) + "\"";
            }
            req += "]}\n";
        }

        if (!write_stdin_locked(req)) {
            stop_locked();
            if (!ensure_started_locked(settings, cancel_flag, out_error)) {
                return false;
            }
            if (!write_stdin_locked(req)) {
                out_error = "Failed to send OCR request to PaddleOCR worker.";
                stop_locked();
                return false;
            }
        }

        std::string line;
        DWORD timeout_ms = static_cast<DWORD>(90000 + image_paths.size() * 45000);
        if (!read_stdout_line_locked(timeout_ms, cancel_flag, line, out_error)) {
            if (cancel_flag.load()) {
                stop_locked();
                out_error = "Cancelled";
            } else {
                append_stderr_tail_locked(out_error);
                stop_locked();
            }
            return false;
        }

        bool ok = json_extract_bool(line, "ok", false);
        if (!ok) {
            std::string err_msg;
            if (!json_extract_string(line, "error", err_msg) || err_msg.empty()) {
                err_msg = "PaddleOCR returned an error: " + line.substr(0, 240);
            }
            out_error = err_msg;
            return false;
        }

        if (image_paths.size() == 1) {
            json_extract_string(line, "text", out_texts[0]);
        } else {
            std::vector<std::string> objs;
            if (!json_extract_object_array(line, "results", objs) || objs.size() != image_paths.size()) {
                out_error = "Unexpected batch response format from PaddleOCR worker.";
                return false;
            }
            for (size_t i = 0; i < objs.size(); ++i) {
                std::string item_err;
                if (json_extract_string(objs[i], "error", item_err) && !item_err.empty()) {
                    out_error = item_err;
                    return false;
                }
                json_extract_string(objs[i], "text", out_texts[i]);
            }
        }

        out_device = active_device_;
        return true;
    }

    bool ocr_boxes(
        const AppSettings& settings,
        const std::wstring& image_path,
        bool detect_rotation,
        const std::atomic<bool>& cancel_flag,
        std::vector<OcrTextBox>& out_boxes,
        int& out_rotated_deg,
        std::string& out_error) {

        std::lock_guard<std::mutex> lk(mu_);
        out_boxes.clear();
        out_rotated_deg = 0;

        if (!ensure_started_locked(settings, cancel_flag, out_error)) {
            return false;
        }

        std::string req = std::string("{\"cmd\":\"ocr_boxes\",\"image_path\":\"") +
                          json_escape_utf8(wide_to_utf8(image_path)) +
                          "\",\"detect_rotation\":" + (detect_rotation ? "true" : "false") + "}\n";
        if (!write_stdin_locked(req)) {
            stop_locked();
            if (!ensure_started_locked(settings, cancel_flag, out_error)) return false;
            if (!write_stdin_locked(req)) {
                out_error = "Failed to send ocr_boxes request to PaddleOCR worker.";
                stop_locked();
                return false;
            }
        }

        std::string line;
        if (!read_stdout_line_locked(120000, cancel_flag, line, out_error)) {
            if (cancel_flag.load()) {
                stop_locked();
                out_error = "Cancelled";
            } else {
                append_stderr_tail_locked(out_error);
                stop_locked();
            }
            return false;
        }

        if (!json_extract_bool(line, "ok", false)) {
            if (!json_extract_string(line, "error", out_error) || out_error.empty()) {
                out_error = "PaddleOCR ocr_boxes error: " + line.substr(0, 240);
            }
            return false;
        }

        out_rotated_deg = static_cast<int>(json_extract_number(line, "rotated", 0.0));
        std::vector<std::string> objs;
        if (json_extract_object_array(line, "boxes", objs)) {
            out_boxes.reserve(objs.size());
            for (const auto& o : objs) {
                OcrTextBox b;
                json_extract_string(o, "text", b.text);
                b.x1 = json_extract_number(o, "x1", 0.0);
                b.y1 = json_extract_number(o, "y1", 0.0);
                b.x2 = json_extract_number(o, "x2", 0.0);
                b.y2 = json_extract_number(o, "y2", 0.0);
                b.score = json_extract_number(o, "score", 0.0);
                if (!b.text.empty()) out_boxes.push_back(std::move(b));
            }
        }
        return true;
    }

    bool warm_up(
        const AppSettings& settings,
        const std::atomic<bool>& cancel_flag,
        std::string& out_device,
        std::string& out_error) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!ensure_started_locked(settings, cancel_flag, out_error)) {
            return false;
        }
        out_device = active_device_;
        return true;
    }

    void shutdown() {
        std::lock_guard<std::mutex> lk(mu_);
        stop_locked();
    }

private:
    std::string build_config_key(const AppSettings& s, const std::string& py_exe, const std::string& p_dir, const std::string& script) const {
        return py_exe + "|" + p_dir + "|" + script + "|" + s.paddle_lang + "|" + s.paddle_device +
               "|" + (s.paddle_fast_mode ? "1" : "0") + "|" + (s.paddle_auto_rotate ? "1" : "0") +
               "|" + std::to_string(s.ocr_threads);
    }

    bool is_process_alive_locked() const {
        if (!hProcess_) return false;
        return WaitForSingleObject(hProcess_, 0) == WAIT_TIMEOUT;
    }

    void append_stderr_tail_locked(std::string& err) {
        std::lock_guard<std::mutex> slk(stderr_mu_);
        std::string tail = trim(stderr_tail_);
        if (!tail.empty()) {
            if (tail.size() > 360) {
                tail = tail.substr(tail.size() - 360);
            }
            err += " | " + tail;
        }
    }

    bool write_stdin_locked(const std::string& data) {
        if (!hStdinWrite_) return false;
        size_t sent = 0;
        while (sent < data.size()) {
            DWORD written = 0;
            if (!WriteFile(hStdinWrite_, data.data() + sent, static_cast<DWORD>(data.size() - sent), &written, nullptr) || written == 0) {
                return false;
            }
            sent += written;
        }
        return true;
    }

    bool read_stdout_line_locked(DWORD timeout_ms, const std::atomic<bool>& cancel_flag, std::string& out_line, std::string& out_error) {
        ULONGLONG start_tick = GetTickCount64();
        char buf[4096];

        while (true) {
            size_t nl = stdout_buf_.find('\n');
            if (nl != std::string::npos) {
                out_line = stdout_buf_.substr(0, nl);
                if (!out_line.empty() && out_line.back() == '\r') out_line.pop_back();
                stdout_buf_.erase(0, nl + 1);
                return true;
            }

            if (cancel_flag.load()) {
                out_error = "Cancelled";
                return false;
            }

            DWORD avail = 0;
            if (PeekNamedPipe(hStdoutRead_, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD to_read = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
                DWORD got = 0;
                if (ReadFile(hStdoutRead_, buf, to_read, &got, nullptr) && got > 0) {
                    stdout_buf_.append(buf, got);
                    continue;
                }
            }

            if (!is_process_alive_locked()) {
                while (PeekNamedPipe(hStdoutRead_, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                    DWORD to_read = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
                    DWORD got = 0;
                    if (!ReadFile(hStdoutRead_, buf, to_read, &got, nullptr) || got == 0) break;
                    stdout_buf_.append(buf, got);
                }
                nl = stdout_buf_.find('\n');
                if (nl != std::string::npos) {
                    out_line = stdout_buf_.substr(0, nl);
                    if (!out_line.empty() && out_line.back() == '\r') out_line.pop_back();
                    stdout_buf_.erase(0, nl + 1);
                    return true;
                }
                DWORD ec = 1;
                GetExitCodeProcess(hProcess_, &ec);
                out_error = "PaddleOCR worker exited unexpectedly (code " + std::to_string(ec) + ")";
                return false;
            }

            if (GetTickCount64() - start_tick > timeout_ms) {
                out_error = "PaddleOCR worker timed out waiting for response.";
                return false;
            }

            Sleep(12);
        }
    }

    bool ensure_started_locked(const AppSettings& settings, const std::atomic<bool>& cancel_flag, std::string& out_error) {
        std::string py_exe = settings.paddle_python_path.empty() ? detect_default_paddle_python() : settings.paddle_python_path;
        std::string p_dir = settings.paddle_ocr_dir.empty() ? detect_default_paddle_dir() : settings.paddle_ocr_dir;
        std::string script = find_paddle_worker_script();

        if (!file_exists_utf8(py_exe)) {
            out_error = "Python executable not found for PaddleOCR: " + (py_exe.empty() ? "(not configured)" : py_exe) +
                        ". Run scripts\\setup_paddleocr.ps1 or configure Python Exe in Settings.";
            return false;
        }
        if (!file_exists_utf8(script)) {
            out_error = "PaddleOCR worker script (paddle_ocr_worker.py) was not found.";
            return false;
        }

        std::string cfg_key = build_config_key(settings, py_exe, p_dir, script);
        if (is_process_alive_locked() && cfg_key == config_key_) {
            return true;
        }

        stop_locked();

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE hInRead = nullptr, hInWrite = nullptr;
        HANDLE hOutRead = nullptr, hOutWrite = nullptr;
        HANDLE hErrRead = nullptr, hErrWrite = nullptr;

        if (!CreatePipe(&hInRead, &hInWrite, &sa, 0) ||
            !CreatePipe(&hOutRead, &hOutWrite, &sa, 0) ||
            !CreatePipe(&hErrRead, &hErrWrite, &sa, 0)) {
            if (hInRead) CloseHandle(hInRead);
            if (hInWrite) CloseHandle(hInWrite);
            if (hOutRead) CloseHandle(hOutRead);
            if (hOutWrite) CloseHandle(hOutWrite);
            if (hErrRead) CloseHandle(hErrRead);
            if (hErrWrite) CloseHandle(hErrWrite);
            out_error = "Failed to create pipes for PaddleOCR worker.";
            return false;
        }

        SetHandleInformation(hInWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hOutRead, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hErrRead, HANDLE_FLAG_INHERIT, 0);

        std::wstring lang_w = utf8_to_wide(settings.paddle_lang.empty() ? "el" : settings.paddle_lang);
        std::wstring dev_w = utf8_to_wide(settings.paddle_device.empty() ? "auto" : settings.paddle_device);

        std::wstring cmd = L"\"" + utf8_to_wide(py_exe) + L"\" -u \"" + utf8_to_wide(script) + L"\""
            + L" --lang \"" + lang_w + L"\""
            + L" --fast " + (settings.paddle_fast_mode ? L"1" : L"0")
            + L" --device \"" + dev_w + L"\""
            + L" --cpu-threads " + std::to_wstring(settings.ocr_threads)
            + L" --auto-rotate " + (settings.paddle_auto_rotate ? L"1" : L"0");
        if (!p_dir.empty() && dir_exists_utf8(p_dir)) {
            cmd += L" --paddleocr-dir \"" + utf8_to_wide(p_dir) + L"\"";
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = hInRead;
        si.hStdOutput = hOutWrite;
        si.hStdError = hErrWrite;

        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
        cmd_buf.push_back(L'\0');

        BOOL created = CreateProcessW(
            nullptr,
            cmd_buf.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi);

        CloseHandle(hInRead);
        CloseHandle(hOutWrite);
        CloseHandle(hErrWrite);

        if (!created) {
            DWORD err = GetLastError();
            CloseHandle(hInWrite);
            CloseHandle(hOutRead);
            CloseHandle(hErrRead);
            out_error = "Failed to start Python PaddleOCR worker (error " + std::to_string(err) + ").";
            return false;
        }

        hProcess_ = pi.hProcess;
        hThread_ = pi.hThread;
        hStdinWrite_ = hInWrite;
        hStdoutRead_ = hOutRead;
        hStderrRead_ = hErrRead;
        stdout_buf_.clear();
        {
            std::lock_guard<std::mutex> slk(stderr_mu_);
            stderr_tail_.clear();
        }

        stderr_thread_ = std::thread([this, hErr = hStderrRead_]() {
            char buf[2048];
            DWORD got = 0;
            while (ReadFile(hErr, buf, sizeof(buf), &got, nullptr) && got > 0) {
                std::lock_guard<std::mutex> slk(stderr_mu_);
                stderr_tail_.append(buf, got);
                if (stderr_tail_.size() > 4096) {
                    stderr_tail_.erase(0, stderr_tail_.size() - 2048);
                }
            }
        });

        // Up to 4 minutes on first-ever startup so PP-OCRv5 models can download once
        std::string ready_line;
        if (!read_stdout_line_locked(240000, cancel_flag, ready_line, out_error)) {
            if (!cancel_flag.load()) {
                append_stderr_tail_locked(out_error);
            }
            stop_locked();
            return false;
        }

        std::string msg_type;
        json_extract_string(ready_line, "type", msg_type);
        if (msg_type != "ready") {
            std::string worker_err;
            if (json_extract_string(ready_line, "error", worker_err) && !worker_err.empty()) {
                out_error = worker_err;
            } else {
                out_error = "PaddleOCR worker failed to initialize: " + ready_line.substr(0, 260);
            }
            stop_locked();
            return false;
        }

        json_extract_string(ready_line, "device", active_device_);
        if (active_device_.empty()) active_device_ = settings.paddle_device;
        config_key_ = cfg_key;
        return true;
    }

    void stop_locked() {
        if (hStdinWrite_) {
            const char* quit_cmd = "{\"cmd\":\"quit\"}\n";
            DWORD w = 0;
            WriteFile(hStdinWrite_, quit_cmd, static_cast<DWORD>(strlen(quit_cmd)), &w, nullptr);
            CloseHandle(hStdinWrite_);
            hStdinWrite_ = nullptr;
        }
        if (hProcess_) {
            if (WaitForSingleObject(hProcess_, 600) == WAIT_TIMEOUT) {
                TerminateProcess(hProcess_, 0);
                WaitForSingleObject(hProcess_, 1000);
            }
            CloseHandle(hProcess_);
            hProcess_ = nullptr;
        }
        if (hThread_) {
            CloseHandle(hThread_);
            hThread_ = nullptr;
        }
        if (hStdoutRead_) {
            CloseHandle(hStdoutRead_);
            hStdoutRead_ = nullptr;
        }
        if (stderr_thread_.joinable()) {
            stderr_thread_.join();
        }
        if (hStderrRead_) {
            CloseHandle(hStderrRead_);
            hStderrRead_ = nullptr;
        }
        stdout_buf_.clear();
        config_key_.clear();
        active_device_.clear();
    }

    std::mutex mu_;
    HANDLE hProcess_ = nullptr;
    HANDLE hThread_ = nullptr;
    HANDLE hStdinWrite_ = nullptr;
    HANDLE hStdoutRead_ = nullptr;
    HANDLE hStderrRead_ = nullptr;
    std::thread stderr_thread_;
    std::mutex stderr_mu_;
    std::string stderr_tail_;
    std::string stdout_buf_;
    std::string config_key_;
    std::string active_device_;
};

PaddleWorkerSession& get_paddle_session() {
    static PaddleWorkerSession session;
    return session;
}

// -----------------------------------------------------------------------------
// Classic Tesseract OCR per-page runner
// -----------------------------------------------------------------------------
// =============================================================================
// Text Quality Scorer (Greek + English aware) & Word-Box Splitting Helpers
// =============================================================================
double score_ocr_text_quality(const std::string& utf8, double avg_conf = 0.85) {
    std::wstring ws = utf8_to_wide(utf8);
    if (ws.empty()) return 0.0;
    int good_chars = 0;
    int greek_accented = 0;
    int bad_chars = 0;
    for (wchar_t ch : ws) {
        if (ch == L' ' || ch == L'\n' || ch == L'\r' || ch == L'\t') continue;
        if ((ch >= 0x0370 && ch <= 0x03FF) || (ch >= 0x1F00 && ch <= 0x1FFF)) {
            ++good_chars;
            if (ch == 0x03AC || ch == 0x03AD || ch == 0x03AE || ch == 0x03AF ||
                ch == 0x03CC || ch == 0x03CD || ch == 0x03CE || ch == 0x0386 ||
                ch == 0x0388 || ch == 0x0389 || ch == 0x038A || ch == 0x038C ||
                ch == 0x038E || ch == 0x038F || ch == 0x03CA || ch == 0x03CB) {
                ++greek_accented;
            }
        } else if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                   (ch >= L'0' && ch <= L'9') || ch == 0x20AC) {
            ++good_chars;
        } else if (ch == L'.' || ch == L',' || ch == L'-' || ch == L'/' || ch == L':' ||
                   ch == L'(' || ch == L')' || ch == L'%' || ch == L'+' || ch == L';' || ch == L'"') {
            // Normal punctuation
        } else if (ch == 0xFFFD || ch < 0x20 || ch == L'~' || ch == L'|' || ch == L'^' || ch == L'`') {
            ++bad_chars;
        }
    }
    if (good_chars == 0) return 0.0;
    double conf_factor = (std::clamp)(avg_conf, 0.25, 1.0);
    double score = (static_cast<double>(good_chars) + 0.35 * static_cast<double>(greek_accented)
                    - 2.2 * static_cast<double>(bad_chars)) * conf_factor;
    return (std::max)(0.0, score);
}

std::string boxes_to_plain_text(const std::vector<OcrTextBox>& boxes) {
    if (boxes.empty()) return {};
    std::ostringstream oss;
    double prev_y = -1.0;
    double prev_h = 0.02;
    for (size_t i = 0; i < boxes.size(); ++i) {
        const auto& b = boxes[i];
        double cy = 0.5 * (b.y1 + b.y2);
        double h = (std::max)(0.005, b.y2 - b.y1);
        if (i > 0) {
            if (std::fabs(cy - prev_y) > (std::max)(h, prev_h) * 0.65) {
                oss << '\n';
            } else {
                oss << ' ';
            }
        }
        oss << b.text;
        prev_y = cy;
        prev_h = h;
    }
    return oss.str();
}

// Splits multi-word line boxes proportionally into word boxes so mouse text selection aligns tightly
void split_line_boxes_to_words(std::vector<OcrTextBox>& boxes) {
    std::vector<OcrTextBox> out;
    out.reserve(boxes.size() * 3);
    for (const auto& b : boxes) {
        std::wstring ws = utf8_to_wide(b.text);
        if (ws.find(L' ') == std::wstring::npos && ws.find(L'\t') == std::wstring::npos) {
            out.push_back(b);
            continue;
        }
        size_t total_chars = ws.size();
        if (total_chars == 0) continue;
        double span_x = (std::max)(0.001, b.x2 - b.x1);
        size_t i = 0;
        while (i < total_chars) {
            while (i < total_chars && (ws[i] == L' ' || ws[i] == L'\t')) ++i;
            if (i >= total_chars) break;
            size_t start = i;
            while (i < total_chars && ws[i] != L' ' && ws[i] != L'\t') ++i;
            std::wstring word = ws.substr(start, i - start);
            OcrTextBox wb;
            wb.text = wide_to_utf8(word);
            wb.x1 = b.x1 + span_x * (static_cast<double>(start) / static_cast<double>(total_chars));
            wb.x2 = b.x1 + span_x * (static_cast<double>(i) / static_cast<double>(total_chars));
            wb.y1 = b.y1;
            wb.y2 = b.y2;
            wb.score = b.score;
            if (!wb.text.empty()) out.push_back(std::move(wb));
        }
    }
    boxes = std::move(out);
}

// =============================================================================
// Windows Built-in OCR (WinRT Windows.Media.Ocr — Native OS, Word-Level Boxes)
// =============================================================================
winrt::Windows::Media::Ocr::OcrEngine create_winrt_ocr_engine(const std::string& preferred_lang, std::string& out_lang_tag) {
    using winrt::Windows::Media::Ocr::OcrEngine;
    auto avail = OcrEngine::AvailableRecognizerLanguages();
    if (avail.Size() == 0) return nullptr;

    std::string pref = preferred_lang;
    for (char& c : pref) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    bool want_greek = (pref.empty() || pref.find("el") != std::string::npos || pref.find("gre") != std::string::npos);

    winrt::Windows::Globalization::Language chosen{ nullptr };
    if (want_greek) {
        for (const auto& lang : avail) {
            std::string tag = wide_to_utf8(std::wstring(lang.LanguageTag().c_str()));
            if (tag.rfind("el", 0) == 0 || tag.rfind("EL", 0) == 0) {
                chosen = lang;
                out_lang_tag = tag;
                break;
            }
        }
    }
    if (!chosen && !pref.empty() && !want_greek) {
        for (const auto& lang : avail) {
            std::string tag = wide_to_utf8(std::wstring(lang.LanguageTag().c_str()));
            std::string low = tag;
            for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (low.rfind(pref.substr(0, (std::min<size_t>)(2, pref.size())), 0) == 0) {
                chosen = lang;
                out_lang_tag = tag;
                break;
            }
        }
    }
    if (chosen) {
        auto eng = OcrEngine::TryCreateFromLanguage(chosen);
        if (eng) return eng;
    }
    auto prof = OcrEngine::TryCreateFromUserProfileLanguages();
    if (prof) {
        out_lang_tag = wide_to_utf8(std::wstring(prof.RecognizerLanguage().LanguageTag().c_str()));
        return prof;
    }
    auto first = avail.GetAt(0);
    out_lang_tag = wide_to_utf8(std::wstring(first.LanguageTag().c_str()));
    return OcrEngine::TryCreateFromLanguage(first);
}

bool run_winrt_ocr_boxes_internal(
    const std::wstring& image_path,
    const std::string& preferred_lang,
    std::vector<OcrTextBox>& out_boxes,
    std::string& out_plain_text,
    std::string& out_lang_tag,
    std::string& out_error) {

    out_boxes.clear();
    out_plain_text.clear();
    try {
        try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
        auto engine = create_winrt_ocr_engine(preferred_lang, out_lang_tag);
        if (!engine) {
            out_error = "No Windows OCR language packs are installed. Install Greek/English language pack in Windows Settings > Time & Language.";
            return false;
        }
        fs::path abs_p = fs::absolute(image_path);
        auto file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(abs_p.wstring()).get();
        auto stream = file.OpenAsync(winrt::Windows::Storage::FileAccessMode::Read).get();
        auto decoder = winrt::Windows::Graphics::Imaging::BitmapDecoder::CreateAsync(stream).get();
        auto soft_bmp = decoder.GetSoftwareBitmapAsync().get();
        int img_w = soft_bmp.PixelWidth();
        int img_h = soft_bmp.PixelHeight();
        if (img_w <= 0 || img_h <= 0) {
            out_error = "Windows OCR could not decode page image.";
            return false;
        }
        auto result = engine.RecognizeAsync(soft_bmp).get();
        std::ostringstream text_ss;
        bool first_line = true;
        for (const auto& line : result.Lines()) {
            if (!first_line) text_ss << '\n';
            first_line = false;
            text_ss << wide_to_utf8(std::wstring(line.Text().c_str()));
            for (const auto& word : line.Words()) {
                std::string wt = trim(wide_to_utf8(std::wstring(word.Text().c_str())));
                if (wt.empty()) continue;
                auto r = word.BoundingRect();
                OcrTextBox b;
                b.text = std::move(wt);
                b.x1 = (std::clamp)(static_cast<double>(r.X) / static_cast<double>(img_w), 0.0, 1.0);
                b.y1 = (std::clamp)(static_cast<double>(r.Y) / static_cast<double>(img_h), 0.0, 1.0);
                b.x2 = (std::clamp)(static_cast<double>(r.X + r.Width) / static_cast<double>(img_w), 0.0, 1.0);
                b.y2 = (std::clamp)(static_cast<double>(r.Y + r.Height) / static_cast<double>(img_h), 0.0, 1.0);
                b.score = 0.90;
                out_boxes.push_back(std::move(b));
            }
        }
        out_plain_text = text_ss.str();
        return true;
    } catch (const winrt::hresult_error& ex) {
        out_error = "Windows OCR error: " + wide_to_utf8(std::wstring(ex.message().c_str()));
        return false;
    } catch (const std::exception& ex) {
        out_error = std::string("Windows OCR exception: ") + ex.what();
        return false;
    }
}

// =============================================================================
// Tesseract Word-Level TSV Runner
// =============================================================================
bool run_tesseract_tsv_on_image(
    const std::wstring& tesseract_exe,
    const std::wstring& image_path,
    const std::string& langs,
    int img_w,
    int img_h,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    std::string& out_error) {

    out_boxes.clear();
    if (img_w <= 0 || img_h <= 0) {
        out_error = "Invalid image dimensions for Tesseract TSV.";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hOutRead = nullptr, hOutWrite = nullptr;
    HANDLE hErrRead = nullptr, hErrWrite = nullptr;
    if (!CreatePipe(&hOutRead, &hOutWrite, &sa, 0)) {
        out_error = "Failed to create stdout pipe for Tesseract TSV";
        return false;
    }
    if (!CreatePipe(&hErrRead, &hErrWrite, &sa, 0)) {
        CloseHandle(hOutRead);
        CloseHandle(hOutWrite);
        out_error = "Failed to create stderr pipe for Tesseract TSV";
        return false;
    }
    SetHandleInformation(hOutRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(hErrRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring wlangs = utf8_to_wide(langs.empty() ? "ell+eng" : langs);
    std::wstring cmd = L"\"" + tesseract_exe + L"\" \"" + image_path + L"\" stdout -l " + wlangs + L" --oem 1 --psm 3 tsv";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hOutWrite;
    si.hStdError = hErrWrite;

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    BOOL created = CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                  nullptr, nullptr, &si, &pi);
    CloseHandle(hOutWrite);
    CloseHandle(hErrWrite);

    if (!created) {
        DWORD err = GetLastError();
        CloseHandle(hOutRead);
        CloseHandle(hErrRead);
        out_error = "Failed to start Tesseract TSV (error " + std::to_string(err) + "). Check Tesseract path in Settings.";
        return false;
    }

    std::string stdout_data, stderr_data;
    char buf[4096];
    while (true) {
        if (cancel_flag.load()) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
        bool did_io = false;
        DWORD avail = 0;
        if (PeekNamedPipe(hOutRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD got = 0;
            if (ReadFile(hOutRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) && got > 0) {
                stdout_data.append(buf, got);
                did_io = true;
            }
        }
        avail = 0;
        if (PeekNamedPipe(hErrRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD got = 0;
            if (ReadFile(hErrRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) && got > 0) {
                stderr_data.append(buf, got);
                did_io = true;
            }
        }
        DWORD wait_res = WaitForSingleObject(pi.hProcess, did_io ? 0 : 15);
        if (wait_res == WAIT_OBJECT_0) {
            DWORD got = 0;
            while (PeekNamedPipe(hOutRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (!ReadFile(hOutRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) || got == 0) break;
                stdout_data.append(buf, got);
            }
            while (PeekNamedPipe(hErrRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (!ReadFile(hErrRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) || got == 0) break;
                stderr_data.append(buf, got);
            }
            break;
        }
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hOutRead);
    CloseHandle(hErrRead);

    if (cancel_flag.load()) {
        out_error = "Cancelled";
        return false;
    }
    if (exit_code != 0) {
        out_error = "Tesseract TSV exited with code " + std::to_string(exit_code);
        if (!stderr_data.empty()) out_error += ": " + trim(stderr_data);
        return false;
    }

    // Parse TSV: level\tpage_num\tblock_num\tpar_num\tline_num\tword_num\tleft\ttop\twidth\theight\tconf\ttext
    std::istringstream iss(stdout_data);
    std::string line;
    bool first = true;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) { first = false; continue; }
        std::vector<std::string> cols;
        size_t start = 0;
        for (int c = 0; c < 11; ++c) {
            size_t tab = line.find('\t', start);
            if (tab == std::string::npos) break;
            cols.push_back(line.substr(start, tab - start));
            start = tab + 1;
        }
        if (cols.size() < 11) continue;
        std::string txt = trim(line.substr(start));
        if (txt.empty()) continue;
        try {
            int level = std::stoi(cols[0]);
            if (level != 5) continue;
            double left = std::stod(cols[6]);
            double top = std::stod(cols[7]);
            double w = std::stod(cols[8]);
            double h = std::stod(cols[9]);
            double conf = std::stod(cols[10]);
            if (w <= 0.0 || h <= 0.0 || conf < 0.0) continue;
            OcrTextBox b;
            b.text = std::move(txt);
            b.x1 = (std::clamp)(left / static_cast<double>(img_w), 0.0, 1.0);
            b.y1 = (std::clamp)(top / static_cast<double>(img_h), 0.0, 1.0);
            b.x2 = (std::clamp)((left + w) / static_cast<double>(img_w), 0.0, 1.0);
            b.y2 = (std::clamp)((top + h) / static_cast<double>(img_h), 0.0, 1.0);
            b.score = (std::clamp)(conf / 100.0, 0.0, 1.0);
            out_boxes.push_back(std::move(b));
        } catch (...) {
            continue;
        }
    }
    return true;
}

bool run_tesseract_on_image(
    const std::wstring& tesseract_exe,
    const std::wstring& image_path,
    const std::string& langs,
    const std::atomic<bool>& cancel_flag,
    std::string& out_text,
    std::string& out_error) {

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hOutRead = nullptr, hOutWrite = nullptr;
    HANDLE hErrRead = nullptr, hErrWrite = nullptr;
    if (!CreatePipe(&hOutRead, &hOutWrite, &sa, 0)) {
        out_error = "Failed to create stdout pipe for Tesseract";
        return false;
    }
    if (!CreatePipe(&hErrRead, &hErrWrite, &sa, 0)) {
        CloseHandle(hOutRead);
        CloseHandle(hOutWrite);
        out_error = "Failed to create stderr pipe for Tesseract";
        return false;
    }

    SetHandleInformation(hOutRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(hErrRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring wlangs = utf8_to_wide(langs.empty() ? "ell+eng" : langs);
    std::wstring cmd = L"\"" + tesseract_exe + L"\" \"" + image_path + L"\" stdout -l " + wlangs + L" --oem 1 --psm 3";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hOutWrite;
    si.hStdError = hErrWrite;
    si.hStdInput = nullptr;

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    BOOL created = CreateProcessW(
        nullptr,
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    CloseHandle(hOutWrite);
    CloseHandle(hErrWrite);

    if (!created) {
        DWORD err = GetLastError();
        CloseHandle(hOutRead);
        CloseHandle(hErrRead);
        out_error = "Failed to start Tesseract (error " + std::to_string(err) + "). Check Tesseract path in Settings.";
        return false;
    }

    std::string stdout_data;
    std::string stderr_data;
    char buf[4096];

    while (true) {
        if (cancel_flag.load()) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }

        bool did_io = false;
        DWORD avail = 0;
        if (PeekNamedPipe(hOutRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD to_read = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
            DWORD got = 0;
            if (ReadFile(hOutRead, buf, to_read, &got, nullptr) && got > 0) {
                stdout_data.append(buf, got);
                did_io = true;
            }
        }
        if (PeekNamedPipe(hErrRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD to_read = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
            DWORD got = 0;
            if (ReadFile(hErrRead, buf, to_read, &got, nullptr) && got > 0) {
                stderr_data.append(buf, got);
                did_io = true;
            }
        }

        DWORD wait_rc = WaitForSingleObject(pi.hProcess, did_io ? 0 : 20);
        if (wait_rc == WAIT_OBJECT_0) {
            DWORD got = 0;
            while (PeekNamedPipe(hOutRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (!ReadFile(hOutRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) || got == 0) break;
                stdout_data.append(buf, got);
            }
            while (PeekNamedPipe(hErrRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (!ReadFile(hErrRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) || got == 0) break;
                stderr_data.append(buf, got);
            }
            break;
        }
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hOutRead);
    CloseHandle(hErrRead);

    if (cancel_flag.load()) {
        out_error = "Cancelled";
        return false;
    }

    if (exit_code != 0) {
        out_error = "Tesseract exited with code " + std::to_string(exit_code);
        if (!stderr_data.empty()) {
            out_error += ": " + trim(stderr_data.substr(0, 240));
        }
        return false;
    }

    if (stdout_data.size() >= 3 &&
        static_cast<unsigned char>(stdout_data[0]) == 0xEF &&
        static_cast<unsigned char>(stdout_data[1]) == 0xBB &&
        static_cast<unsigned char>(stdout_data[2]) == 0xBF) {
        stdout_data.erase(0, 3);
    }

    out_text = std::move(stdout_data);
    return true;
}

bool render_winrt_page_to_png_bytes(
    const winrt::Windows::Data::Pdf::PdfDocument& pdf_doc,
    uint32_t page_index,
    int render_dpi,
    std::vector<uint8_t>& out_png) {

    auto page = pdf_doc.GetPage(page_index);
    auto size = page.Size();

    double scale = static_cast<double>((std::clamp)(render_dpi, 100, 400)) / 96.0;
    uint32_t dest_w = static_cast<uint32_t>(std::lround(size.Width * scale));
    uint32_t dest_h = static_cast<uint32_t>(std::lround(size.Height * scale));
    constexpr uint32_t kMaxDim = 3200;
    if (dest_w > kMaxDim || dest_h > kMaxDim) {
        double ratio = static_cast<double>(kMaxDim) / static_cast<double>((std::max)(dest_w, dest_h));
        dest_w = static_cast<uint32_t>(std::lround(dest_w * ratio));
        dest_h = static_cast<uint32_t>(std::lround(dest_h * ratio));
    }
    if (dest_w < 100) dest_w = 100;
    if (dest_h < 100) dest_h = 100;

    winrt::Windows::Data::Pdf::PdfPageRenderOptions opts;
    opts.DestinationWidth(dest_w);
    opts.DestinationHeight(dest_h);

    winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream;
    page.RenderToStreamAsync(stream, opts).get();

    uint64_t byte_len = stream.Size();
    stream.Seek(0);
    winrt::Windows::Storage::Streams::DataReader reader(stream.GetInputStreamAt(0));
    reader.LoadAsync(static_cast<uint32_t>(byte_len)).get();

    out_png.resize(static_cast<size_t>(byte_len));
    if (byte_len > 0) {
        reader.ReadBytes(out_png);
    }
    reader.Close();
    stream.Close();
    page.Close();
    return true;
}

int choose_worker_count(int requested_threads, size_t pages_to_ocr) {
    if (pages_to_ocr <= 1) return 1;
    int workers = requested_threads;
    if (workers <= 0) {
        unsigned int hw = std::thread::hardware_concurrency();
        workers = hw > 0 ? static_cast<int>(hw / 2) : 2;
        workers = (std::clamp)(workers, 2, 6);
    }
    workers = (std::clamp)(workers, 1, 12);
    return (std::min)(workers, static_cast<int>(pages_to_ocr));
}

} // namespace

bool verify_tesseract_path(const std::string& tesseract_path) {
    return file_exists_utf8(tesseract_path);
}

std::string detect_default_paddle_python() {
    fs::path exe_dir = get_exe_directory();
    std::vector<fs::path> candidates = {
        exe_dir / L".." / L".." / L".venv-paddle" / L"Scripts" / L"python.exe",
        exe_dir / L".venv-paddle" / L"Scripts" / L"python.exe",
        fs::current_path() / L".venv-paddle" / L"Scripts" / L"python.exe",
        fs::path(L"C:\\ProgramData\\Python312\\python.exe"),
        fs::path(L"C:\\Python312\\python.exe"),
        fs::path(L"C:\\Program Files\\Python312\\python.exe"),
        fs::path(L"C:\\ProgramData\\Python313\\python.exe"),
        fs::path(L"C:\\Python313\\python.exe"),
        fs::path(L"C:\\Program Files\\Python313\\python.exe"),
        fs::path(L"C:\\Python314\\python.exe"),
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        fs::path norm = fs::weakly_canonical(c, ec);
        if (!ec && fs::is_regular_file(norm, ec)) {
            return wide_to_utf8(norm.wstring());
        }
        if (fs::is_regular_file(c, ec)) {
            return wide_to_utf8(c.lexically_normal().wstring());
        }
    }
    return {};
}

std::string detect_default_paddle_dir() {
    fs::path exe_dir = get_exe_directory();
    std::vector<fs::path> candidates = {
        exe_dir / L"PaddleOCR-main",
        exe_dir / L".." / L".." / L"PaddleOCR-main",
        fs::current_path() / L"PaddleOCR-main",
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::is_directory(c / L"paddleocr", ec)) {
            fs::path norm = fs::weakly_canonical(c, ec);
            return wide_to_utf8((!ec ? norm : c.lexically_normal()).wstring());
        }
    }
    return {};
}

std::string find_paddle_worker_script() {
    fs::path exe_dir = get_exe_directory();
    std::vector<fs::path> candidates = {
        exe_dir / L"paddle_ocr_worker.py",
        exe_dir / L"scripts" / L"paddle_ocr_worker.py",
        exe_dir / L".." / L".." / L"scripts" / L"paddle_ocr_worker.py",
        fs::current_path() / L"scripts" / L"paddle_ocr_worker.py",
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(c, ec)) {
            fs::path norm = fs::weakly_canonical(c, ec);
            return wide_to_utf8((!ec ? norm : c.lexically_normal()).wstring());
        }
    }
    return {};
}

bool verify_paddle_setup(const AppSettings& settings, std::string& out_error) {
    std::string py = settings.paddle_python_path.empty() ? detect_default_paddle_python() : settings.paddle_python_path;
    if (!file_exists_utf8(py)) {
        out_error = "Python executable for PaddleOCR not found (" + (py.empty() ? "not set" : py) +
                    ").\nRun scripts\\setup_paddleocr.ps1 or configure Python Exe in Settings.";
        return false;
    }
    std::string script = find_paddle_worker_script();
    if (!file_exists_utf8(script)) {
        out_error = "paddle_ocr_worker.py was not found next to DocVault.exe or in scripts\\.";
        return false;
    }
    return true;
}

std::string list_windows_ocr_languages() {
    try {
        try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
        auto avail = winrt::Windows::Media::Ocr::OcrEngine::AvailableRecognizerLanguages();
        std::ostringstream oss;
        bool first = true;
        for (const auto& lang : avail) {
            if (!first) oss << ", ";
            first = false;
            oss << wide_to_utf8(std::wstring(lang.LanguageTag().c_str()));
        }
        return oss.str();
    } catch (...) {
        return {};
    }
}

bool verify_windows_ocr(const std::string& preferred_lang, std::string& out_error) {
    try {
        try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
        std::string tag;
        auto eng = create_winrt_ocr_engine(preferred_lang, tag);
        if (!eng) {
            out_error = "No Windows OCR language packs found. Install a language pack (e.g. Greek / English) in Windows Settings.";
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        out_error = std::string("Windows OCR unavailable: ") + ex.what();
        return false;
    }
}

void shutdown_paddle_worker() {
    get_paddle_session().shutdown();
}

void ensure_pdfium_ready() {
    ensure_pdfium_initialized();
}

std::mutex& pdfium_global_mutex() {
    return g_pdfium_mutex;
}

bool paddle_ocr_image_boxes(
    const AppSettings& settings,
    const std::wstring& image_path,
    bool detect_rotation,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    int& out_rotated_deg,
    std::string& out_error) {
    return get_paddle_session().ocr_boxes(settings, image_path, detect_rotation, cancel_flag,
                                          out_boxes, out_rotated_deg, out_error);
}

bool tesseract_ocr_image_boxes(
    const AppSettings& settings,
    const std::wstring& image_path,
    int img_w,
    int img_h,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    std::string& out_error) {
    if (!verify_tesseract_path(settings.tesseract_path)) {
        out_error = "Tesseract executable not found at: " + settings.tesseract_path;
        return false;
    }
    return run_tesseract_tsv_on_image(utf8_to_wide(settings.tesseract_path), image_path,
                                      settings.tesseract_langs, img_w, img_h, cancel_flag,
                                      out_boxes, out_error);
}

bool windows_ocr_image_boxes(
    const AppSettings& settings,
    const std::wstring& image_path,
    const std::atomic<bool>& cancel_flag,
    std::vector<OcrTextBox>& out_boxes,
    std::string& out_error) {
    if (cancel_flag.load()) {
        out_error = "Cancelled";
        return false;
    }
    std::string plain, tag;
    std::string pref = !settings.paddle_lang.empty() ? settings.paddle_lang : settings.tesseract_langs;
    return run_winrt_ocr_boxes_internal(image_path, pref, out_boxes, plain, tag, out_error);
}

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
    std::string& out_error) {

    out_boxes.clear();
    out_rotated_deg = 0;

    if (engine == OcrEngine::Tesseract) {
        out_engine_label = "Tesseract TSV (" + settings.tesseract_langs + ")";
        return tesseract_ocr_image_boxes(settings, image_path, img_w, img_h, cancel_flag, out_boxes, out_error);
    }
    if (engine == OcrEngine::WindowsOcr) {
        out_engine_label = "Windows Built-in OCR";
        return windows_ocr_image_boxes(settings, image_path, cancel_flag, out_boxes, out_error);
    }
    if (engine == OcrEngine::PaddleOCR) {
        out_engine_label = "PaddleOCR PP-OCRv5";
        bool ok = paddle_ocr_image_boxes(settings, image_path, detect_rotation, cancel_flag, out_boxes, out_rotated_deg, out_error);
        if (ok) split_line_boxes_to_words(out_boxes);
        return ok;
    }

    // OcrEngine::HybridBest: run available engines and pick the highest Greek/English quality score
    std::vector<OcrTextBox> tess_boxes, paddle_boxes, win_boxes;
    std::string tess_err, paddle_err, win_err;
    bool tess_ok = false, paddle_ok = false, win_ok = false;

    if (verify_tesseract_path(settings.tesseract_path)) {
        tess_ok = tesseract_ocr_image_boxes(settings, image_path, img_w, img_h, cancel_flag, tess_boxes, tess_err);
    }
    std::string p_check;
    if (!cancel_flag.load() && verify_paddle_setup(settings, p_check)) {
        paddle_ok = paddle_ocr_image_boxes(settings, image_path, detect_rotation, cancel_flag, paddle_boxes, out_rotated_deg, paddle_err);
        if (paddle_ok) split_line_boxes_to_words(paddle_boxes);
    }
    if (!tess_ok && !paddle_ok && !cancel_flag.load()) {
        win_ok = windows_ocr_image_boxes(settings, image_path, cancel_flag, win_boxes, win_err);
    }

    auto avg_conf = [](const std::vector<OcrTextBox>& bs) {
        if (bs.empty()) return 0.0;
        double sum = 0.0;
        for (const auto& b : bs) sum += b.score;
        return sum / static_cast<double>(bs.size());
    };

    double best_score = -1.0;
    if (tess_ok) {
        double sc = score_ocr_text_quality(boxes_to_plain_text(tess_boxes), avg_conf(tess_boxes)) * 1.08;
        if (sc > best_score) {
            best_score = sc;
            out_boxes = std::move(tess_boxes);
            out_engine_label = "Hybrid -> Tesseract TSV";
        }
    }
    if (paddle_ok) {
        double sc = score_ocr_text_quality(boxes_to_plain_text(paddle_boxes), avg_conf(paddle_boxes));
        if (sc > best_score) {
            best_score = sc;
            out_boxes = std::move(paddle_boxes);
            out_engine_label = "Hybrid -> PaddleOCR";
        }
    }
    if (win_ok) {
        double sc = score_ocr_text_quality(boxes_to_plain_text(win_boxes), avg_conf(win_boxes));
        if (sc > best_score) {
            best_score = sc;
            out_boxes = std::move(win_boxes);
            out_engine_label = "Hybrid -> Windows OCR";
        }
    }

    if (best_score >= 0.0) return true;
    out_error = !paddle_err.empty() ? paddle_err : (!tess_err.empty() ? tess_err : win_err);
    if (out_error.empty()) out_error = "No OCR engine succeeded in Hybrid mode.";
    return false;
}

OcrResult ocr_pdf_file(
    const std::wstring& pdf_path,
    const AppSettings& settings,
    bool keep_first_page_png,
    const std::atomic<bool>& cancel_flag,
    const PageProgressCallback& on_page_progress) {

    OcrResult res;
    OcrEngine active_engine = settings.ocr_engine;
    bool use_paddle = (active_engine == OcrEngine::PaddleOCR);
    bool use_winocr = (active_engine == OcrEngine::WindowsOcr);
    bool use_hybrid = (active_engine == OcrEngine::HybridBest);
    bool hybrid_has_paddle = false;
    bool hybrid_has_tess = false;
    std::string active_paddle_device = settings.paddle_device;
    std::string active_winocr_lang;

    // -------------------------------------------------------------------------
    // Phase 1: Load PDF into Google PDFium & extract embedded selectable text
    // -------------------------------------------------------------------------
    std::vector<uint8_t> pdf_bytes;
    FPDF_DOCUMENT fdoc = nullptr;
    std::vector<uint32_t> ocr_needed_pages;
    int pages_to_process = 0;

    auto close_fdoc = [&]() {
        if (fdoc) {
            std::lock_guard<std::mutex> lock(g_pdfium_mutex);
            FPDF_CloseDocument(fdoc);
            fdoc = nullptr;
        }
    };

    {
        std::wstring lp = to_win32_long_path(pdf_path);
        HANDLE hFile = CreateFileW(lp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 256LL * 1024 * 1024) {
                pdf_bytes.resize(static_cast<size_t>(sz.QuadPart));
                DWORD total_read = 0;
                while (total_read < pdf_bytes.size()) {
                    DWORD chunk = 0;
                    DWORD to_read = static_cast<DWORD>((std::min<size_t>)(pdf_bytes.size() - total_read, 4 * 1024 * 1024));
                    if (!ReadFile(hFile, pdf_bytes.data() + total_read, to_read, &chunk, nullptr) || chunk == 0) break;
                    total_read += chunk;
                }
                if (total_read != pdf_bytes.size()) pdf_bytes.clear();
            }
            CloseHandle(hFile);
        }

        if (!pdf_bytes.empty()) {
            ensure_pdfium_initialized();
            std::lock_guard<std::mutex> lock(g_pdfium_mutex);

            fdoc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
            if (fdoc) {
                int total_pages = FPDF_GetPageCount(fdoc);
                res.page_count = total_pages;

                if (settings.max_pages_per_pdf > 0 && total_pages > settings.max_pages_per_pdf) {
                    if (settings.skip_over_max_pages) {
                        FPDF_CloseDocument(fdoc);
                        fdoc = nullptr;
                        res.skipped_too_large = true;
                        res.error = "Skipped (" + std::to_string(total_pages) + " pages > limit " + std::to_string(settings.max_pages_per_pdf) + ")";
                        return res;
                    }
                    pages_to_process = settings.max_pages_per_pdf;
                } else {
                    pages_to_process = total_pages;
                }

                res.pages.resize(static_cast<size_t>(pages_to_process));
                for (int i = 0; i < pages_to_process; ++i) {
                    if (cancel_flag.load()) {
                        FPDF_CloseDocument(fdoc);
                        fdoc = nullptr;
                        res.error = "Cancelled";
                        return res;
                    }

                    res.pages[static_cast<size_t>(i)].page_num = i + 1;

                    if (settings.prefer_embedded_text) {
                        FPDF_PAGE fpage = FPDF_LoadPage(fdoc, i);
                        std::string page_utf8;
                        if (fpage) {
                            FPDF_TEXTPAGE tpage = FPDFText_LoadPage(fpage);
                            if (tpage) {
                                int nchars = FPDFText_CountChars(tpage);
                                if (nchars > 0) {
                                    std::wstring wbuf(static_cast<size_t>(nchars) + 2, L'\0');
                                    int written = FPDFText_GetText(tpage, 0, nchars,
                                                                   reinterpret_cast<unsigned short*>(wbuf.data()));
                                    if (written > 1) {
                                        wbuf.resize(static_cast<size_t>(written - 1));
                                        page_utf8 = trim(wide_to_utf8(wbuf));
                                    }
                                }
                                FPDFText_ClosePage(tpage);
                            }
                            FPDF_ClosePage(fpage);
                        }

                        if (is_usable_embedded_text(page_utf8)) {
                            res.pages[static_cast<size_t>(i)].raw_text = std::move(page_utf8);
                            res.embedded_text_pages++;
                        } else {
                            ocr_needed_pages.push_back(static_cast<uint32_t>(i));
                        }
                    } else {
                        ocr_needed_pages.push_back(static_cast<uint32_t>(i));
                    }

                    if (on_page_progress && (i == 0 || ((i + 1) % 25 == 0) || i + 1 == pages_to_process)) {
                        on_page_progress(i + 1, pages_to_process, "Reading text");
                    }
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // Phase 2: Fast native PDFium bitmap render -> Batched PaddleOCR / Parallel Tesseract
    //          (WinRT Windows.Data.Pdf used only as fallback or for Page 1 PNG AI upload)
    // -------------------------------------------------------------------------
    bool need_ocr = (!fdoc) || !ocr_needed_pages.empty();
    bool need_winrt_doc = (!fdoc) || (keep_first_page_png && pages_to_process > 0);

    if (need_ocr) {
        if (use_paddle) {
            std::string p_err;
            if (!verify_paddle_setup(settings, p_err)) {
                close_fdoc();
                res.error = p_err;
                return res;
            }
        } else if (use_winocr) {
            std::string w_err;
            std::string pref = !settings.paddle_lang.empty() ? settings.paddle_lang : settings.tesseract_langs;
            if (!verify_windows_ocr(pref, w_err)) {
                close_fdoc();
                res.error = w_err;
                return res;
            }
        } else if (use_hybrid) {
            std::string p_err, w_err;
            hybrid_has_paddle = verify_paddle_setup(settings, p_err);
            hybrid_has_tess = verify_tesseract_path(settings.tesseract_path);
            if (!hybrid_has_paddle && !hybrid_has_tess) {
                std::string pref = !settings.paddle_lang.empty() ? settings.paddle_lang : settings.tesseract_langs;
                if (!verify_windows_ocr(pref, w_err)) {
                    close_fdoc();
                    res.error = "Hybrid OCR requires PaddleOCR, Tesseract, or Windows OCR. " + p_err;
                    return res;
                }
            }
        } else {
            if (!verify_tesseract_path(settings.tesseract_path)) {
                close_fdoc();
                res.error = "Tesseract executable not found at: " + settings.tesseract_path;
                return res;
            }
        }
    }

    winrt::Windows::Data::Pdf::PdfDocument winrt_pdf_doc{ nullptr };
    if (need_winrt_doc) {
        try {
            fs::path abs_path = fs::absolute(pdf_path);
            auto storage_file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(abs_path.wstring()).get();
            winrt_pdf_doc = winrt::Windows::Data::Pdf::PdfDocument::LoadFromFileAsync(storage_file).get();

            if (!fdoc) {
                int total_pages = static_cast<int>(winrt_pdf_doc.PageCount());
                res.page_count = total_pages;
                if (settings.max_pages_per_pdf > 0 && total_pages > settings.max_pages_per_pdf) {
                    if (settings.skip_over_max_pages) {
                        res.skipped_too_large = true;
                        res.error = "Skipped (" + std::to_string(total_pages) + " pages > limit " + std::to_string(settings.max_pages_per_pdf) + ")";
                        return res;
                    }
                    pages_to_process = settings.max_pages_per_pdf;
                } else {
                    pages_to_process = total_pages;
                }
                res.pages.resize(static_cast<size_t>(pages_to_process));
                for (int i = 0; i < pages_to_process; ++i) {
                    res.pages[static_cast<size_t>(i)].page_num = i + 1;
                    ocr_needed_pages.push_back(static_cast<uint32_t>(i));
                }
            }

            if (keep_first_page_png && pages_to_process > 0) {
                render_winrt_page_to_png_bytes(winrt_pdf_doc, 0, settings.render_dpi, res.first_page_png);
            }
        } catch (const winrt::hresult_error& ex) {
            if (!fdoc) {
                res.error = "Windows PDF error: " + wide_to_utf8(std::wstring(ex.message().c_str()));
                return res;
            }
            // If PDFium already loaded the doc, continue without Page 1 PNG
        } catch (const std::exception& ex) {
            if (!fdoc) {
                res.error = std::string("PDF OCR exception: ") + ex.what();
                return res;
            }
        }
    }

    if (!ocr_needed_pages.empty()) {
        int total_ocr = static_cast<int>(ocr_needed_pages.size());

        if (use_paddle || (use_hybrid && hybrid_has_paddle)) {
            if (on_page_progress) {
                on_page_progress(0, total_ocr, use_hybrid ? "Starting Hybrid OCR (PaddleOCR + Tesseract)" : "Starting PaddleOCR");
            }
            std::string warm_err;
            if (!get_paddle_session().warm_up(settings, cancel_flag, active_paddle_device, warm_err)) {
                if (use_paddle) {
                    close_fdoc();
                    res.error = warm_err;
                    return res;
                }
                hybrid_has_paddle = false;
            }
        }

        int num_workers = (use_paddle || use_hybrid) ? 1 : choose_worker_count(settings.ocr_threads, ocr_needed_pages.size());
        std::wstring tesseract_exe = utf8_to_wide(settings.tesseract_path);
        const size_t paddle_batch_size = (active_paddle_device.rfind("gpu", 0) == 0) ? 4 : 2;

        struct OcrJob {
            uint32_t page_index = 0;
            std::wstring img_path;
        };

        std::mutex q_mu;
        std::condition_variable q_not_empty;
        std::condition_variable q_not_full;
        std::deque<OcrJob> queue;
        const size_t max_queue = static_cast<size_t>((std::max<int>)(num_workers * 2, 8));
        bool producer_done = false;

        std::mutex res_mu;
        std::string first_error;
        std::atomic<int> completed_ocr{ 0 };

        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(num_workers));

        if (use_paddle) {
            // Single persistent GPU/CPU PaddleOCR consumer processing batches of pages
            workers.emplace_back([&]() {
                while (true) {
                    std::vector<OcrJob> batch;
                    {
                        std::unique_lock<std::mutex> lk(q_mu);
                        q_not_empty.wait(lk, [&]() {
                            return !queue.empty() || producer_done || cancel_flag.load();
                        });
                        if (queue.empty()) break;

                        // Wait briefly (up to 15ms) if more pages are still rendering to form a fuller GPU batch
                        if (!producer_done && queue.size() < paddle_batch_size && !cancel_flag.load()) {
                            q_not_empty.wait_for(lk, std::chrono::milliseconds(15), [&]() {
                                return queue.size() >= paddle_batch_size || producer_done || cancel_flag.load();
                            });
                        }

                        while (!queue.empty() && batch.size() < paddle_batch_size) {
                            batch.push_back(std::move(queue.front()));
                            queue.pop_front();
                        }
                        q_not_full.notify_all();
                    }

                    if (cancel_flag.load()) {
                        for (const auto& j : batch) DeleteFileW(j.img_path.c_str());
                        continue;
                    }

                    std::vector<std::wstring> paths;
                    paths.reserve(batch.size());
                    for (const auto& j : batch) paths.push_back(j.img_path);

                    std::vector<std::string> texts;
                    std::string dev_used;
                    std::string ocr_err;
                    bool ok = get_paddle_session().ocr_batch(settings, paths, cancel_flag, texts, dev_used, ocr_err);

                    for (const auto& j : batch) DeleteFileW(j.img_path.c_str());

                    if (ok) {
                        std::lock_guard<std::mutex> rlk(res_mu);
                        if (!dev_used.empty()) active_paddle_device = dev_used;
                        for (size_t k = 0; k < batch.size() && k < texts.size(); ++k) {
                            res.pages[batch[k].page_index].raw_text = trim(texts[k]);
                            res.ocr_pages++;
                        }
                    } else if (!cancel_flag.load()) {
                        std::lock_guard<std::mutex> rlk(res_mu);
                        if (first_error.empty()) first_error = ocr_err;
                    }

                    int done_now = completed_ocr.fetch_add(static_cast<int>(batch.size())) + static_cast<int>(batch.size());
                    if (on_page_progress && !cancel_flag.load()) {
                        std::string stage = "PaddleOCR [" + active_paddle_device + "]";
                        on_page_progress(done_now, total_ocr, stage);
                    }
                }
            });
        } else if (use_winocr) {
            // Parallel native Windows.Media.Ocr workers
            std::string pref = !settings.paddle_lang.empty() ? settings.paddle_lang : settings.tesseract_langs;
            for (int w = 0; w < num_workers; ++w) {
                workers.emplace_back([&, pref]() {
                    while (true) {
                        OcrJob job;
                        {
                            std::unique_lock<std::mutex> lk(q_mu);
                            q_not_empty.wait(lk, [&]() {
                                return !queue.empty() || producer_done || cancel_flag.load();
                            });
                            if (queue.empty()) break;
                            job = std::move(queue.front());
                            queue.pop_front();
                            q_not_full.notify_one();
                        }

                        if (cancel_flag.load()) {
                            DeleteFileW(job.img_path.c_str());
                            continue;
                        }

                        std::vector<OcrTextBox> wboxes;
                        std::string page_text, lang_tag, ocr_err;
                        bool ok = run_winrt_ocr_boxes_internal(job.img_path, pref, wboxes, page_text, lang_tag, ocr_err);
                        DeleteFileW(job.img_path.c_str());

                        if (ok) {
                            std::lock_guard<std::mutex> rlk(res_mu);
                            if (!lang_tag.empty()) active_winocr_lang = lang_tag;
                            res.pages[job.page_index].raw_text = trim(page_text);
                            res.ocr_pages++;
                        } else if (!cancel_flag.load()) {
                            std::lock_guard<std::mutex> rlk(res_mu);
                            if (first_error.empty()) first_error = ocr_err;
                        }

                        int done_now = completed_ocr.fetch_add(1) + 1;
                        if (on_page_progress && !cancel_flag.load()) {
                            on_page_progress(done_now, total_ocr, "Windows OCR (" + std::to_string(num_workers) + "x)");
                        }
                    }
                });
            }
        } else if (use_hybrid) {
            // Hybrid Best-of-Both: compares PaddleOCR & Tesseract per page and picks highest Greek/English quality
            workers.emplace_back([&]() {
                while (true) {
                    OcrJob job;
                    {
                        std::unique_lock<std::mutex> lk(q_mu);
                        q_not_empty.wait(lk, [&]() {
                            return !queue.empty() || producer_done || cancel_flag.load();
                        });
                        if (queue.empty()) break;
                        job = std::move(queue.front());
                        queue.pop_front();
                        q_not_full.notify_one();
                    }

                    if (cancel_flag.load()) {
                        DeleteFileW(job.img_path.c_str());
                        continue;
                    }

                    std::string best_text;
                    double best_sc = -1.0;
                    std::string last_err;

                    if (hybrid_has_paddle) {
                        std::vector<std::string> texts;
                        std::string dev_used, perr;
                        if (get_paddle_session().ocr_batch(settings, { job.img_path }, cancel_flag, texts, dev_used, perr) && !texts.empty()) {
                            if (!dev_used.empty()) active_paddle_device = dev_used;
                            double sc = score_ocr_text_quality(texts[0], 0.90);
                            if (sc > best_sc) { best_sc = sc; best_text = texts[0]; }
                        } else if (!perr.empty()) {
                            last_err = perr;
                        }
                    }

                    if (!cancel_flag.load() && hybrid_has_tess) {
                        std::string ttext, terr;
                        if (run_tesseract_on_image(tesseract_exe, job.img_path, settings.tesseract_langs, cancel_flag, ttext, terr)) {
                            double sc = score_ocr_text_quality(ttext, 0.90);
                            if (sc > best_sc) { best_sc = sc; best_text = ttext; }
                        } else if (!terr.empty() && last_err.empty()) {
                            last_err = terr;
                        }
                    }

                    if (!cancel_flag.load() && best_sc < 0.0) {
                        std::vector<OcrTextBox> wb;
                        std::string wtext, wtag, werr;
                        std::string pref = !settings.paddle_lang.empty() ? settings.paddle_lang : settings.tesseract_langs;
                        if (run_winrt_ocr_boxes_internal(job.img_path, pref, wb, wtext, wtag, werr)) {
                            best_sc = 0.0;
                            best_text = wtext;
                        } else if (!werr.empty() && last_err.empty()) {
                            last_err = werr;
                        }
                    }

                    DeleteFileW(job.img_path.c_str());

                    if (best_sc >= 0.0) {
                        std::lock_guard<std::mutex> rlk(res_mu);
                        res.pages[job.page_index].raw_text = trim(best_text);
                        res.ocr_pages++;
                    } else if (!cancel_flag.load()) {
                        std::lock_guard<std::mutex> rlk(res_mu);
                        if (first_error.empty()) first_error = last_err.empty() ? "Hybrid OCR failed on page." : last_err;
                    }

                    int done_now = completed_ocr.fetch_add(1) + 1;
                    if (on_page_progress && !cancel_flag.load()) {
                        on_page_progress(done_now, total_ocr, "Hybrid OCR (Best-of-Both)");
                    }
                }
            });
        } else {
            // Multi-core parallel Tesseract workers
            for (int w = 0; w < num_workers; ++w) {
                workers.emplace_back([&]() {
                    while (true) {
                        OcrJob job;
                        {
                            std::unique_lock<std::mutex> lk(q_mu);
                            q_not_empty.wait(lk, [&]() {
                                return !queue.empty() || producer_done || cancel_flag.load();
                            });
                            if (queue.empty()) break;
                            job = std::move(queue.front());
                            queue.pop_front();
                            q_not_full.notify_one();
                        }

                        if (cancel_flag.load()) {
                            DeleteFileW(job.img_path.c_str());
                            continue;
                        }

                        std::string page_text;
                        std::string ocr_err;
                        bool ok = run_tesseract_on_image(tesseract_exe, job.img_path, settings.tesseract_langs,
                                                         cancel_flag, page_text, ocr_err);
                        DeleteFileW(job.img_path.c_str());

                        if (ok) {
                            std::lock_guard<std::mutex> rlk(res_mu);
                            res.pages[job.page_index].raw_text = trim(page_text);
                            res.ocr_pages++;
                        } else if (!cancel_flag.load()) {
                            std::lock_guard<std::mutex> rlk(res_mu);
                            if (first_error.empty()) first_error = ocr_err;
                        }

                        int done_now = completed_ocr.fetch_add(1) + 1;
                        if (on_page_progress && !cancel_flag.load()) {
                            std::string stage = "Tesseract (" + std::to_string(num_workers) + "x)";
                            on_page_progress(done_now, total_ocr, stage);
                        }
                    }
                });
            }
        }

        // Producer: fast native PDFium BMP rendering (falls back to WinRT PNG only if PDFium failed)
        for (uint32_t page_idx : ocr_needed_pages) {
            if (cancel_flag.load()) break;
            {
                std::lock_guard<std::mutex> rlk(res_mu);
                if (!first_error.empty()) break;
            }

            std::wstring tmp_path;
            bool rendered = false;

            if (fdoc) {
                tmp_path = make_temp_image_path(page_idx + 1, L"bmp");
                rendered = render_pdfium_page_to_bmp_file(
                    fdoc, static_cast<int>(page_idx), settings.render_dpi,
                    settings.ocr_preprocess_scans,
                    active_engine == OcrEngine::Tesseract,
                    tmp_path);
            } else if (winrt_pdf_doc) {
                try {
                    std::vector<uint8_t> png_bytes;
                    render_winrt_page_to_png_bytes(winrt_pdf_doc, page_idx, settings.render_dpi, png_bytes);
                    tmp_path = make_temp_image_path(page_idx + 1, L"png");
                    rendered = write_bytes_to_file(tmp_path, png_bytes.data(), png_bytes.size());
                } catch (...) {
                    rendered = false;
                }
            }

            if (!rendered) {
                std::lock_guard<std::mutex> rlk(res_mu);
                if (first_error.empty()) first_error = "Failed to render PDF page " + std::to_string(page_idx + 1);
                break;
            }

            {
                std::unique_lock<std::mutex> lk(q_mu);
                q_not_full.wait(lk, [&]() {
                    return queue.size() < max_queue || cancel_flag.load();
                });
                if (cancel_flag.load()) {
                    DeleteFileW(tmp_path.c_str());
                    break;
                }
                queue.push_back(OcrJob{ page_idx, std::move(tmp_path) });
                q_not_empty.notify_one();
            }
        }

        {
            std::lock_guard<std::mutex> lk(q_mu);
            producer_done = true;
        }
        q_not_empty.notify_all();

        for (auto& t : workers) {
            if (t.joinable()) t.join();
        }
        for (const auto& leftover : queue) {
            DeleteFileW(leftover.img_path.c_str());
        }

        close_fdoc();

        if (cancel_flag.load()) {
            res.error = "Cancelled";
            return res;
        }
        if (!first_error.empty()) {
            res.error = first_error;
            return res;
        }
    } else {
        close_fdoc();
    }

    // -------------------------------------------------------------------------
    // Phase 3: Assemble combined text & engine summary
    // -------------------------------------------------------------------------
    res.indexed_pages = static_cast<int>(res.pages.size());
    std::ostringstream combined;
    for (size_t i = 0; i < res.pages.size(); ++i) {
        if (i > 0) combined << "\n\n--- Page " << (i + 1) << " ---\n";
        combined << res.pages[i].raw_text;
    }
    res.combined_text = combined.str();

    std::string ocr_tag;
    if (use_paddle) {
        ocr_tag = "paddleocr:" + (settings.paddle_lang.empty() ? "el" : settings.paddle_lang) + "[" + active_paddle_device + "]";
    } else if (use_winocr) {
        ocr_tag = "winocr:" + (active_winocr_lang.empty() ? "os" : active_winocr_lang);
    } else if (use_hybrid) {
        ocr_tag = "hybrid:" + (settings.paddle_lang.empty() ? "el" : settings.paddle_lang);
    } else {
        ocr_tag = "tesseract:" + settings.tesseract_langs;
    }

    if (res.embedded_text_pages > 0 && res.ocr_pages > 0) {
        res.engine_used = "pdfium+" + ocr_tag;
    } else if (res.embedded_text_pages > 0) {
        res.engine_used = "pdfium:text";
    } else {
        res.engine_used = ocr_tag;
    }

    res.success = true;
    return res;
}

} // namespace docvault

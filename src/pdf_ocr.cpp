#include "pdf_ocr.h"
#include "text_utils.h"

#include <windows.h>
#include <winrt/Windows.Data.Pdf.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>

#include <fpdfview.h>
#include <fpdf_text.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

namespace docvault {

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

// Heuristic: decides whether PDFium-extracted page text is genuine readable text
// (digital PDF) vs empty/watermarked/corrupted font encoding (needs OCR).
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

std::wstring make_temp_png_path(uint32_t page_index) {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    wchar_t file_name[128]{};
    swprintf_s(file_name, L"docvault_%lu_%llu_p%u.png",
               GetCurrentProcessId(), GetTickCount64(), page_index);
    return std::wstring(temp_dir) + file_name;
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
    std::wstring cmd = L"\"" + tesseract_exe + L"\" \"" + image_path + L"\" stdout -l " + wlangs + L" --psm 3";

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

bool render_page_to_png_bytes(
    const winrt::Windows::Data::Pdf::PdfDocument& pdf_doc,
    uint32_t page_index,
    int render_dpi,
    std::vector<uint8_t>& out_png) {

    auto page = pdf_doc.GetPage(page_index);
    auto size = page.Size();

    double scale = static_cast<double>((std::clamp)(render_dpi, 100, 400)) / 96.0;
    uint32_t dest_w = static_cast<uint32_t>(std::lround(size.Width * scale));
    uint32_t dest_h = static_cast<uint32_t>(std::lround(size.Height * scale));
    constexpr uint32_t kMaxDim = 3500;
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
    if (tesseract_path.empty()) return false;
    std::wstring w = utf8_to_wide(tesseract_path);
    DWORD attr = GetFileAttributesW(w.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

OcrResult ocr_pdf_file(
    const std::wstring& pdf_path,
    const AppSettings& settings,
    bool keep_first_page_png,
    const std::atomic<bool>& cancel_flag,
    const PageProgressCallback& on_page_progress) {

    OcrResult res;

    // -------------------------------------------------------------------------
    // Phase 1: Instant embedded text extraction via Google PDFium
    // -------------------------------------------------------------------------
    std::vector<uint32_t> ocr_needed_pages;
    int pages_to_process = 0;
    bool pdfium_loaded = false;

    {
        std::vector<uint8_t> pdf_bytes;
        // Read up to 256 MB PDFs into memory for PDFium (supports Unicode paths cleanly)
        HANDLE hFile = CreateFileW(pdf_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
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

            FPDF_DOCUMENT fdoc = FPDF_LoadMemDocument(pdf_bytes.data(), static_cast<int>(pdf_bytes.size()), nullptr);
            if (fdoc) {
                pdfium_loaded = true;
                int total_pages = FPDF_GetPageCount(fdoc);
                res.page_count = total_pages;

                if (settings.max_pages_per_pdf > 0 && total_pages > settings.max_pages_per_pdf) {
                    if (settings.skip_over_max_pages) {
                        FPDF_CloseDocument(fdoc);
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

                    // Report fast progress every 25 pages on huge books
                    if (on_page_progress && (i == 0 || ((i + 1) % 25 == 0) || i + 1 == pages_to_process)) {
                        on_page_progress(i + 1, pages_to_process, "Reading text");
                    }
                }

                FPDF_CloseDocument(fdoc);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Phase 2: Render & Multi-Core Parallel Tesseract OCR for scanned pages
    //          (or full fallback if PDFium could not open the file)
    // -------------------------------------------------------------------------
    bool need_winrt_pdf = (!pdfium_loaded) || !ocr_needed_pages.empty() || (keep_first_page_png && pages_to_process > 0);

    if (need_winrt_pdf) {
        if (!ocr_needed_pages.empty() || !pdfium_loaded) {
            if (!verify_tesseract_path(settings.tesseract_path)) {
                res.error = "Tesseract executable not found at: " + settings.tesseract_path;
                return res;
            }
        }

        try {
            std::filesystem::path abs_path = std::filesystem::absolute(pdf_path);
            auto storage_file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(abs_path.wstring()).get();
            auto pdf_doc = winrt::Windows::Data::Pdf::PdfDocument::LoadFromFileAsync(storage_file).get();

            if (!pdfium_loaded) {
                int total_pages = static_cast<int>(pdf_doc.PageCount());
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

            // Capture Page 1 PNG for optional AI Vision even if Page 1 already had embedded text
            if (keep_first_page_png && pages_to_process > 0 &&
                std::find(ocr_needed_pages.begin(), ocr_needed_pages.end(), 0u) == ocr_needed_pages.end()) {
                render_page_to_png_bytes(pdf_doc, 0, settings.render_dpi, res.first_page_png);
            }

            if (!ocr_needed_pages.empty()) {
                std::wstring tesseract_exe = utf8_to_wide(settings.tesseract_path);
                int num_workers = choose_worker_count(settings.ocr_threads, ocr_needed_pages.size());

                struct OcrJob {
                    uint32_t page_index = 0;
                    std::wstring png_path;
                };

                std::mutex q_mu;
                std::condition_variable q_not_empty;
                std::condition_variable q_not_full;
                std::deque<OcrJob> queue;
                const size_t max_queue = static_cast<size_t>(num_workers) * 2;
                bool producer_done = false;

                std::mutex res_mu;
                std::string first_error;
                std::atomic<int> completed_ocr{ 0 };
                int total_ocr = static_cast<int>(ocr_needed_pages.size());

                // Spawn parallel Tesseract worker threads
                std::vector<std::thread> workers;
                workers.reserve(static_cast<size_t>(num_workers));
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
                                DeleteFileW(job.png_path.c_str());
                                continue;
                            }

                            std::string page_text;
                            std::string ocr_err;
                            bool ok = run_tesseract_on_image(tesseract_exe, job.png_path, settings.tesseract_langs,
                                                             cancel_flag, page_text, ocr_err);
                            DeleteFileW(job.png_path.c_str());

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
                                std::string stage = "OCR (" + std::to_string(num_workers) + "x)";
                                on_page_progress(done_now, total_ocr, stage);
                            }
                        }
                    });
                }

                // Producer: render each scanned page to temp PNG into bounded queue
                for (uint32_t page_idx : ocr_needed_pages) {
                    if (cancel_flag.load()) break;

                    std::vector<uint8_t> png_bytes;
                    render_page_to_png_bytes(pdf_doc, page_idx, settings.render_dpi, png_bytes);
                    if (page_idx == 0 && keep_first_page_png) {
                        res.first_page_png = png_bytes;
                    }

                    std::wstring tmp_path = make_temp_png_path(page_idx + 1);
                    HANDLE hOut = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
                    if (hOut == INVALID_HANDLE_VALUE) {
                        std::lock_guard<std::mutex> rlk(res_mu);
                        if (first_error.empty()) first_error = "Failed to write temp PNG for OCR";
                        break;
                    }
                    DWORD written = 0;
                    BOOL wrote_ok = png_bytes.empty() || WriteFile(hOut, png_bytes.data(), static_cast<DWORD>(png_bytes.size()), &written, nullptr);
                    CloseHandle(hOut);
                    if (!wrote_ok) {
                        DeleteFileW(tmp_path.c_str());
                        std::lock_guard<std::mutex> rlk(res_mu);
                        if (first_error.empty()) first_error = "Failed writing temp PNG bytes";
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

                // Clean up any leftover queued temp files on cancellation
                for (const auto& leftover : queue) {
                    DeleteFileW(leftover.png_path.c_str());
                }

                if (cancel_flag.load()) {
                    res.error = "Cancelled";
                    return res;
                }
                if (!first_error.empty()) {
                    res.error = first_error;
                    return res;
                }
            }
        } catch (const winrt::hresult_error& ex) {
            res.error = "Windows PDF error: " + wide_to_utf8(std::wstring(ex.message().c_str()));
            return res;
        } catch (const std::exception& ex) {
            res.error = std::string("PDF OCR exception: ") + ex.what();
            return res;
        }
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

    if (res.embedded_text_pages > 0 && res.ocr_pages > 0) {
        res.engine_used = "pdfium+tesseract:" + settings.tesseract_langs;
    } else if (res.embedded_text_pages > 0) {
        res.engine_used = "pdfium:text";
    } else {
        res.engine_used = "tesseract:" + settings.tesseract_langs;
    }

    res.success = true;
    return res;
}

} // namespace docvault

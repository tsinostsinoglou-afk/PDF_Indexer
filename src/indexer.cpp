#include "indexer.h"
#include "ai_extractor.h"
#include "doc_parser.h"
#include "pdf_ocr.h"
#include "text_utils.h"

#include <windows.h>
#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <filesystem>
#include <unordered_set>
#include <vector>

namespace docvault {

namespace fs = std::filesystem;

namespace {

bool is_pdf_name_wide(const wchar_t* name) {
    if (!name) return false;
    size_t len = wcslen(name);
    if (len < 5) return false;
    return _wcsicmp(name + len - 4, L".pdf") == 0;
}

bool win32_dir_exists(const std::wstring& dir) {
    std::wstring lp = to_win32_long_path(dir);
    DWORD attr = GetFileAttributesW(lp.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

bool win32_file_exists(const std::wstring& path) {
    std::wstring lp = to_win32_long_path(path);
    DWORD attr = GetFileAttributesW(lp.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::wstring join_win32_path(const std::wstring& base, const wchar_t* child) {
    if (base.empty()) return child ? std::wstring(child) : std::wstring();
    std::wstring out = base;
    if (out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
    if (child) out.append(child);
    return out;
}

bool engine_needs_upgrade(const std::string& existing_engine, OcrEngine target_engine) {
    // Pure digital text extracted cleanly via PDFium doesn't need OCR upgrade
    if (existing_engine == "pdfium:text") return false;
    if (target_engine == OcrEngine::PaddleOCR) {
        return existing_engine.find("paddleocr") == std::string::npos;
    }
    if (target_engine == OcrEngine::WindowsOcr) {
        return existing_engine.find("winocr") == std::string::npos;
    }
    if (target_engine == OcrEngine::HybridBest) {
        return existing_engine.find("hybrid") == std::string::npos;
    }
    return existing_engine.find("tesseract") == std::string::npos;
}

void update_speed_and_eta(
    std::chrono::steady_clock::time_point scan_start,
    int ocr_files_done,
    IndexProgress& prog) {
    auto now = std::chrono::steady_clock::now();
    double elapsed_sec = std::chrono::duration<double>(now - scan_start).count();
    if (elapsed_sec >= 0.4 && prog.pages_done_total > 0) {
        prog.pages_per_sec = static_cast<double>(prog.pages_done_total) / elapsed_sec;
    } else {
        prog.pages_per_sec = 0.0;
    }

    int files_done = prog.newly_indexed + prog.upgraded + prog.skipped + prog.errors;
    if (elapsed_sec >= 1.5 && files_done > 0 && prog.total_files > files_done) {
        // Estimate ETA based on files handled so far
        double rate_files = static_cast<double>(ocr_files_done > 0 ? files_done : 1) / elapsed_sec;
        if (rate_files > 0.001) {
            prog.eta_seconds = static_cast<int>((prog.total_files - files_done) / rate_files);
        } else {
            prog.eta_seconds = -1;
        }
    } else {
        prog.eta_seconds = -1;
    }
}

} // namespace

FolderIndexer::~FolderIndexer() {
    cancel();
    wait();
}

void FolderIndexer::cancel() {
    cancel_.store(true);
}

void FolderIndexer::wait() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

void FolderIndexer::process_one_pdf(
    Database* db,
    const AppSettings& settings,
    const std::wstring& pdf_path,
    ScanMode mode,
    bool force_ai,
    std::chrono::steady_clock::time_point scan_start,
    int& ocr_files_done,
    IndexProgress& prog,
    const ProgressCallback& on_progress) {

    fs::path p(pdf_path);
    std::string utf8_path = wide_to_utf8(p.wstring());
    std::string utf8_name = wide_to_utf8(p.filename().wstring());
    prog.current_file_name = utf8_name;
    prog.doc_completed = false;

    std::string hash_hex;
    int64_t fsize = 0, mtime = 0;
    if (!compute_file_sha256(pdf_path, hash_hex, fsize, mtime)) {
        prog.errors++;
        prog.status_message = "Could not read: " + utf8_name;
        if (on_progress) on_progress(prog);
        return;
    }

    std::optional<DocumentRecord> existing = db->find_by_path(utf8_path);
    bool is_upgrade = false;

    if (mode == ScanMode::NewOnly) {
        if (existing && existing->file_hash == hash_hex) {
            prog.skipped++;
            prog.status_message = "Skipped (already indexed): " + utf8_name;
            update_speed_and_eta(scan_start, ocr_files_done, prog);
            if (on_progress) on_progress(prog);
            return;
        }
        if (auto by_hash = db->find_by_hash(hash_hex)) {
            if (!win32_file_exists(utf8_to_wide(by_hash->file_path))) {
                db->update_file_path(by_hash->id, utf8_path, utf8_name, mtime);
                prog.skipped++;
                prog.status_message = "Updated moved file path: " + utf8_name;
                update_speed_and_eta(scan_start, ocr_files_done, prog);
                if (on_progress) on_progress(prog);
                return;
            }
        }
    } else if (mode == ScanMode::UpgradeOcr) {
        if (existing && existing->file_hash == hash_hex) {
            if (!engine_needs_upgrade(existing->ocr_engine, settings.ocr_engine)) {
                prog.skipped++;
                prog.status_message = "Already upgraded: " + utf8_name;
                update_speed_and_eta(scan_start, ocr_files_done, prog);
                if (on_progress) on_progress(prog);
                return;
            }
            is_upgrade = true;
        }
    } else if (mode == ScanMode::ForceAll) {
        if (existing) is_upgrade = true;
    }

    prog.current_page = 0;
    prog.total_pages = 0;
    prog.status_message = (is_upgrade ? "Upgrading: " : "Scanning: ") + utf8_name;
    update_speed_and_eta(scan_start, ocr_files_done, prog);
    if (on_progress) on_progress(prog);

    bool use_ai = (force_ai || settings.ai_provider != AiProvider::None) &&
                  settings.ai_provider != AiProvider::None &&
                  !trim(settings.ai_api_key).empty();
    bool keep_png = use_ai && settings.ai_send_first_page_image;

    int pages_before_file = prog.pages_done_total;

    OcrResult ocr = ocr_pdf_file(
        pdf_path,
        settings,
        keep_png,
        cancel_,
        [&](int cur_p, int tot_p, const std::string& stage) {
            prog.current_page = cur_p;
            prog.total_pages = tot_p;
            prog.pages_done_total = pages_before_file + cur_p;
            prog.doc_completed = false;
            prog.status_message = stage + ": " + utf8_name +
                                  " (p." + std::to_string(cur_p) + "/" + std::to_string(tot_p) + ")";
            update_speed_and_eta(scan_start, ocr_files_done, prog);
            if (on_progress) on_progress(prog);
        });

    if (cancel_.load()) {
        prog.cancelled = true;
        return;
    }

    if (ocr.skipped_too_large) {
        prog.skipped++;
        prog.status_message = ocr.error + " — " + utf8_name;
        if (on_progress) on_progress(prog);
        return;
    }

    if (!ocr.success) {
        prog.errors++;
        prog.status_message = "Error on " + utf8_name + ": " + ocr.error;
        if (on_progress) on_progress(prog);
        return;
    }

    prog.pages_done_total = pages_before_file + (std::max)(ocr.indexed_pages, 1);
    ++ocr_files_done;

    DocumentRecord doc;
    doc.file_path = utf8_path;
    doc.file_name = utf8_name;
    doc.file_hash = hash_hex;
    doc.file_size = fsize;
    doc.modified_time = mtime;
    doc.page_count = ocr.page_count;
    doc.full_text = ocr.combined_text;
    doc.ocr_engine = ocr.engine_used;
    doc.indexed_at = current_timestamp_local();

    // Always run offline parser first as baseline
    parse_document_offline(doc);

    // Optional AI refinement (Gemini / OpenAI)
    if (use_ai && !cancel_.load()) {
        prog.status_message = "AI analyzing: " + utf8_name;
        if (on_progress) on_progress(prog);
        std::string ai_err;
        if (enhance_document_with_ai(settings, ocr.first_page_png, doc, ai_err)) {
            doc.ocr_engine += std::string("+") + ai_provider_to_string(settings.ai_provider);
        } else if (!ai_err.empty()) {
            prog.status_message = "AI fallback to offline (" + utf8_name + "): " + ai_err;
            if (on_progress) on_progress(prog);
        }
    }

    // Preserve manual metadata edits when upgrading/re-scanning unless user explicitly forced AI
    if (existing && existing->user_edited && !force_ai) {
        doc.doc_type = existing->doc_type;
        doc.issue_date = existing->issue_date;
        doc.vendor = existing->vendor;
        doc.doc_number = existing->doc_number;
        doc.items = existing->items;
        doc.notes = existing->notes;
        doc.user_edited = true;
    }

    std::string db_err;
    if (db->upsert_document(doc, ocr.pages, db_err)) {
        if (is_upgrade) {
            prog.upgraded++;
            prog.status_message = "Upgraded (" + ocr.engine_used + "): " + utf8_name;
        } else {
            prog.newly_indexed++;
            prog.status_message = "Indexed (" + ocr.engine_used + "): " + utf8_name;
        }
        prog.doc_completed = true;
    } else {
        prog.errors++;
        prog.status_message = "DB error on " + utf8_name + ": " + db_err;
    }
    update_speed_and_eta(scan_start, ocr_files_done, prog);
    if (on_progress) on_progress(prog);
}

bool FolderIndexer::start_folder_scan(
    Database* db,
    const AppSettings& settings,
    const std::vector<std::string>& folders,
    ScanMode mode,
    ProgressCallback on_progress) {

    if (running_.load()) return false;
    wait();

    cancel_.store(false);
    running_.store(true);

    worker_ = std::thread([this, db, settings, folders, mode, on_progress]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto scan_start = std::chrono::steady_clock::now();
        int ocr_files_done = 0;

        IndexProgress prog;
        prog.status_message = "Scanning stored folders for PDFs...";
        if (on_progress) on_progress(prog);

        std::vector<std::wstring> pdf_files;
        std::unordered_set<std::wstring> seen_lower;
        int valid_folders = 0;

        auto add_pdf_if_unique = [&](const std::wstring& full_path) {
            std::wstring key = full_path;
            std::transform(key.begin(), key.end(), key.begin(), ::towlower);
            if (seen_lower.insert(key).second) {
                pdf_files.push_back(full_path);
            }
        };

        // Native Win32 FindFirstFileExW recursive walker:
        // - Full UNC / SMB network path support (\\server\share\...) + long paths (>260 chars via \\?\UNC\)
        // - Skips Windows reparse points / broken junctions (e.g. My Music / My Pictures / My Videos in My Documents)
        // - Never aborts the scan if a single subfolder is inaccessible or disappears
        auto walk_folder_win32 = [&](const std::wstring& root_dir, bool recursive) {
            std::deque<std::wstring> dir_queue;
            std::wstring clean_root = root_dir;
            for (wchar_t& c : clean_root) if (c == L'/') c = L'\\';
            while (clean_root.size() > 3 && clean_root.back() == L'\\') clean_root.pop_back();
            dir_queue.push_back(clean_root);

            while (!dir_queue.empty() && !cancel_.load()) {
                std::wstring cur_dir = std::move(dir_queue.front());
                dir_queue.pop_front();

                std::wstring search_pat = to_win32_long_path(cur_dir);
                if (!search_pat.empty() && search_pat.back() != L'\\') search_pat.push_back(L'\\');
                search_pat.push_back(L'*');

                WIN32_FIND_DATAW fd{};
                HANDLE hFind = FindFirstFileExW(
                    search_pat.c_str(),
                    FindExInfoBasic,
                    &fd,
                    FindExSearchNameMatch,
                    nullptr,
                    FIND_FIRST_EX_LARGE_FETCH);
                if (hFind == INVALID_HANDLE_VALUE) {
                    // Fallback without LARGE_FETCH for older SMB/NAS devices that don't support it
                    hFind = FindFirstFileW(search_pat.c_str(), &fd);
                    if (hFind == INVALID_HANDLE_VALUE) continue;
                }

                do {
                    if (cancel_.load()) break;
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;

                    bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    bool is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

                    if (is_dir) {
                        // Skip junctions / symlinks / broken reparse points (prevents loops & UNC errors)
                        if (recursive && !is_reparse) {
                            dir_queue.push_back(join_win32_path(cur_dir, fd.cFileName));
                        }
                    } else if (is_pdf_name_wide(fd.cFileName)) {
                        add_pdf_if_unique(join_win32_path(cur_dir, fd.cFileName));
                    }
                } while (FindNextFileW(hFind, &fd));

                FindClose(hFind);
            }
        };

        for (const auto& folder_utf8 : folders) {
            if (cancel_.load()) break;
            std::string trimmed = trim(folder_utf8);
            if (trimmed.empty()) continue;

            std::wstring wroot = utf8_to_wide(trimmed);
            if (!win32_dir_exists(wroot)) {
                prog.errors++;
                continue;
            }
            ++valid_folders;
            walk_folder_win32(wroot, settings.include_subfolders);
        }

        if (valid_folders == 0) {
            prog.errors = (std::max)(prog.errors, 1);
            prog.status_message = "No valid stored folder paths found.";
            prog.finished = true;
            running_.store(false);
            if (on_progress) on_progress(prog);
            winrt::uninit_apartment();
            return;
        }

        std::sort(pdf_files.begin(), pdf_files.end());
        prog.total_files = static_cast<int>(pdf_files.size());

        if (pdf_files.empty()) {
            prog.status_message = "No PDF files found in stored folders.";
            prog.finished = true;
            running_.store(false);
            if (on_progress) on_progress(prog);
            winrt::uninit_apartment();
            return;
        }

        for (size_t i = 0; i < pdf_files.size(); ++i) {
            if (cancel_.load()) {
                prog.cancelled = true;
                break;
            }
            prog.current_file = static_cast<int>(i + 1);
            process_one_pdf(db, settings, pdf_files[i], mode, false, scan_start, ocr_files_done, prog, on_progress);
        }

        prog.finished = true;
        prog.doc_completed = false;
        prog.eta_seconds = 0;
        double elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - scan_start).count();
        char time_buf[32]{};
        std::snprintf(time_buf, sizeof(time_buf), "%.1fs", elapsed_sec);

        if (prog.cancelled) {
            prog.status_message = "Cancelled (" + std::string(time_buf) + "). New: " + std::to_string(prog.newly_indexed) +
                                  ", Upgraded: " + std::to_string(prog.upgraded) +
                                  ", Skipped: " + std::to_string(prog.skipped);
        } else {
            prog.status_message = "Done in " + std::string(time_buf) + "! New: " + std::to_string(prog.newly_indexed) +
                                  ", Upgraded: " + std::to_string(prog.upgraded) +
                                  ", Skipped: " + std::to_string(prog.skipped) +
                                  ", Errors: " + std::to_string(prog.errors);
        }
        running_.store(false);
        if (on_progress) on_progress(prog);
        winrt::uninit_apartment();
    });

    return true;
}

bool FolderIndexer::start_single_file(
    Database* db,
    const AppSettings& settings,
    const std::string& file_path,
    bool force_ai,
    ProgressCallback on_progress) {

    if (running_.load()) return false;
    wait();

    cancel_.store(false);
    running_.store(true);

    worker_ = std::thread([this, db, settings, file_path, force_ai, on_progress]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto scan_start = std::chrono::steady_clock::now();
        int ocr_files_done = 0;

        IndexProgress prog;
        prog.total_files = 1;
        prog.current_file = 1;
        process_one_pdf(db, settings, utf8_to_wide(file_path), ScanMode::ForceAll, force_ai, scan_start, ocr_files_done, prog, on_progress);

        prog.finished = true;
        running_.store(false);
        if (on_progress) on_progress(prog);
        winrt::uninit_apartment();
    });

    return true;
}

} // namespace docvault

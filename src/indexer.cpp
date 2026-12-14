#include "indexer.h"
#include "ai_extractor.h"
#include "doc_parser.h"
#include "pdf_ocr.h"
#include "text_utils.h"

#include <winrt/base.h>

#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <vector>

namespace docvault {

namespace fs = std::filesystem;

namespace {

bool is_pdf_extension(const fs::path& p) {
    std::wstring ext = p.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    return ext == L".pdf";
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
    bool force_reocr,
    bool force_ai,
    IndexProgress& prog,
    const ProgressCallback& on_progress) {

    fs::path p(pdf_path);
    std::string utf8_path = wide_to_utf8(p.wstring());
    std::string utf8_name = wide_to_utf8(p.filename().wstring());
    prog.current_file_name = utf8_name;

    std::string hash_hex;
    int64_t fsize = 0, mtime = 0;
    if (!compute_file_sha256(pdf_path, hash_hex, fsize, mtime)) {
        prog.errors++;
        prog.status_message = "Could not read: " + utf8_name;
        if (on_progress) on_progress(prog);
        return;
    }

    // "OCR once per file" check
    if (!force_reocr) {
        if (auto existing = db->find_by_path(utf8_path)) {
            if (existing->file_hash == hash_hex) {
                prog.skipped++;
                prog.status_message = "Skipped (already indexed): " + utf8_name;
                if (on_progress) on_progress(prog);
                return;
            }
        }
        // Check if an identical file was moved/renamed
        if (auto by_hash = db->find_by_hash(hash_hex)) {
            if (!fs::exists(fs::path(utf8_to_wide(by_hash->file_path)))) {
                db->update_file_path(by_hash->id, utf8_path, utf8_name, mtime);
                prog.skipped++;
                prog.status_message = "Updated moved file path: " + utf8_name;
                if (on_progress) on_progress(prog);
                return;
            }
        }
    }

    prog.current_page = 0;
    prog.total_pages = 0;
    prog.status_message = "OCR: " + utf8_name;
    if (on_progress) on_progress(prog);

    bool use_ai = (force_ai || settings.ai_provider != AiProvider::None) &&
                  settings.ai_provider != AiProvider::None &&
                  !trim(settings.ai_api_key).empty();
    bool keep_png = use_ai && settings.ai_send_first_page_image;

    OcrResult ocr = ocr_pdf_file(
        pdf_path,
        settings,
        keep_png,
        cancel_,
        [&](int cur_p, int tot_p, const std::string& stage) {
            prog.current_page = cur_p;
            prog.total_pages = tot_p;
            prog.status_message = stage + ": " + utf8_name + " (page " + std::to_string(cur_p) + "/" + std::to_string(tot_p) + ")";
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

    std::string db_err;
    if (db->upsert_document(doc, ocr.pages, db_err)) {
        prog.newly_indexed++;
        prog.status_message = "Indexed: " + utf8_name;
    } else {
        prog.errors++;
        prog.status_message = "DB error on " + utf8_name + ": " + db_err;
    }
    if (on_progress) on_progress(prog);
}

bool FolderIndexer::start_folder_scan(
    Database* db,
    const AppSettings& settings,
    const std::vector<std::string>& folders,
    ProgressCallback on_progress) {

    if (running_.load()) return false;
    wait();

    cancel_.store(false);
    running_.store(true);

    worker_ = std::thread([this, db, settings, folders, on_progress]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);

        IndexProgress prog;
        prog.status_message = "Scanning stored folders for PDFs...";
        if (on_progress) on_progress(prog);

        std::vector<std::wstring> pdf_files;
        std::unordered_set<std::wstring> seen_lower;
        int valid_folders = 0;

        auto add_pdf_if_unique = [&](const fs::path& file_p) {
            std::wstring w = file_p.lexically_normal().wstring();
            std::wstring key = w;
            std::transform(key.begin(), key.end(), key.begin(), ::towlower);
            if (seen_lower.insert(key).second) {
                pdf_files.push_back(std::move(w));
            }
        };

        try {
            auto opts = fs::directory_options::skip_permission_denied;
            for (const auto& folder_utf8 : folders) {
                if (cancel_.load()) break;
                if (trim(folder_utf8).empty()) continue;

                fs::path root(utf8_to_wide(folder_utf8));
                if (!fs::exists(root) || !fs::is_directory(root)) {
                    prog.errors++;
                    continue;
                }
                ++valid_folders;

                if (settings.include_subfolders) {
                    for (const auto& entry : fs::recursive_directory_iterator(root, opts)) {
                        if (cancel_.load()) break;
                        if (entry.is_regular_file() && is_pdf_extension(entry.path())) {
                            add_pdf_if_unique(entry.path());
                        }
                    }
                } else {
                    for (const auto& entry : fs::directory_iterator(root, opts)) {
                        if (cancel_.load()) break;
                        if (entry.is_regular_file() && is_pdf_extension(entry.path())) {
                            add_pdf_if_unique(entry.path());
                        }
                    }
                }
            }
        } catch (const std::exception& ex) {
            prog.errors++;
            prog.status_message = std::string("Scan error: ") + ex.what();
            prog.finished = true;
            running_.store(false);
            if (on_progress) on_progress(prog);
            winrt::uninit_apartment();
            return;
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
            process_one_pdf(db, settings, pdf_files[i], false, false, prog, on_progress);
        }

        prog.finished = true;
        if (prog.cancelled) {
            prog.status_message = "Cancelled. Indexed: " + std::to_string(prog.newly_indexed) +
                                  ", Skipped: " + std::to_string(prog.skipped);
        } else {
            prog.status_message = "Done! Newly indexed: " + std::to_string(prog.newly_indexed) +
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

        IndexProgress prog;
        prog.total_files = 1;
        prog.current_file = 1;
        process_one_pdf(db, settings, utf8_to_wide(file_path), true, force_ai, prog, on_progress);

        prog.finished = true;
        running_.store(false);
        if (on_progress) on_progress(prog);
        winrt::uninit_apartment();
    });

    return true;
}

} // namespace docvault

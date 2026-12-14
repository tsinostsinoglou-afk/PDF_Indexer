#pragma once

#include "database.h"
#include "types.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace docvault {

using ProgressCallback = std::function<void(const IndexProgress&)>;

class FolderIndexer {
public:
    FolderIndexer() = default;
    ~FolderIndexer();

    FolderIndexer(const FolderIndexer&) = delete;
    FolderIndexer& operator=(const FolderIndexer&) = delete;

    bool is_running() const { return running_.load(); }
    void cancel();
    void wait();

    // Scans one or more folders for PDFs, skips unchanged already-indexed files (by SHA-256), OCRs new ones
    bool start_folder_scan(
        Database* db,
        const AppSettings& settings,
        const std::vector<std::string>& folders,
        ProgressCallback on_progress);

    // Forces fresh OCR + optional AI extraction on a single PDF file
    bool start_single_file(
        Database* db,
        const AppSettings& settings,
        const std::string& file_path,
        bool force_ai,
        ProgressCallback on_progress);

private:
    void process_one_pdf(
        Database* db,
        const AppSettings& settings,
        const std::wstring& pdf_path,
        bool force_reocr,
        bool force_ai,
        IndexProgress& prog,
        const ProgressCallback& on_progress);

    std::atomic<bool> running_{ false };
    std::atomic<bool> cancel_{ false };
    std::thread worker_;
};

} // namespace docvault

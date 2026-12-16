# DocVault — Local PDF OCR & Document Search (Win32 C++)

A lightweight, native Windows desktop application (C++20 + Classic Win32 API) for indexing folders of scanned PDFs (**Invoices**, **Goods Received Notes / GRNs**, and **Technician Visit Receipts**) using one-time OCR and searching them instantly by **Issue Date**, **Item Name**, **Vendor**, **Document Number**, or any text.

## Features
- **Persistent Multi-Folder Storage:** Every folder added via **Add Path...** (or typed into the **PDF Paths** dropdown) is stored in SQLite (`saved_paths`) and automatically restored whenever you reopen the app—until you click **Clear Paths Storage**.
- **OCR Once Per File:** Computes a SHA-256 hash (`BCrypt`) for every PDF across all stored folders. Unchanged files are skipped on future scans; moved/renamed files update their path without re-running OCR.
- **Hybrid PDFium + Dual-Engine OCR (PaddleOCR PP-OCRv5 & Tesseract):**
  - Extracts selectable text instantaneously via **Google PDFium** (~1–2 seconds for 1,000-page digital books) and automatically runs OCR only on scanned image pages.
  - **PaddleOCR (PP-OCRv5):** Persistent local worker (`scripts/paddle_ocr_worker.py`) backed by `PaddleOCR-main` that keeps neural models warm across pages/PDFs on **NVIDIA GPU (`gpu:0`)** or **CPU (MKL-DNN)**, with Fast (`PP-OCRv5_mobile_det`) and Accurate (`PP-OCRv5_server_det`) modes plus Greek+English (`lang=el`, covering Greek, English, digits, and `€`). Run `.\scripts\setup_paddleocr.ps1` once to install the Python 3.12 environment (`.venv-paddle`).
  - **Tesseract OCR:** Multi-core parallel fallback (`ell+eng` Greek + English by default).
  - Configurable **Parallel OCR Threads** and **Max Pages / PDF** (cap or skip huge PDFs) in **Settings...**.
- **In-App File Rename:** Rename any indexed PDF directly from the right-hand **File Name** typing box (`Rename` button or `Enter`) or via **Right-Click -> Rename File...** (`F2`). Safely renames the file on disk and updates SQLite + FTS5 immediately without re-running OCR.
- **Page-Level Matching & Safe Preview:** Multi-page PDFs and books display exact matched page numbers (e.g., `1024 (p.42,318+)`) in the results list and jump directly to matching pages in the right-hand preview pane without UI lag.
- **Embedded SQLite + FTS5 Search:** Stores all metadata, issue dates, extracted items, and page text in a portable local `docvault.db` file (next to `DocVault.exe`).
  - Combine any criteria in the search bar with spaces—no operators or prefixes required (e.g., `2026 plaisio toner`, `μελανι 2026-03`), or mix with optional shortcuts (`date:`, `vendor:`, `item:`, `type:`, `doc:`, `file:`).
  - Greek accent-insensitive & case-insensitive matching (`μελανι` matches `μελάνι` / `ΜΕΛΑΝΙ`).
  - Smart partial-match fallback: exact multi-keyword matches rank first; if one keyword is not found, any matched keyword(s) still win and return ranked results.
- **Built-In Instructions:** Click the **Instructions** button in the top bar anytime for a quick usage guide and search examples.
- **Offline Bilingual Parser + Optional AI Extraction:**
  - Works 100% offline with Greek & English rules for Issue Date (`YYYY-MM-DD`), Document Type, Vendor, Doc #, and Line Items.
  - Optional **Google Gemini** or **OpenAI** API support in **Settings...** (with Page 1 image upload to read handwritten technician notes).
- **Classic Win32 UI:**
  - Live search bar, Document Type dropdown, and Issue Date range picker.
  - Sortable `ListView` results — double-click any row to open the PDF, or right-click for **Show in Explorer**, **Re-OCR**, **Re-analyze with AI**, **Copy Path**, or **Remove from Index**.
  - Editable detail panel to manually tweak Issue Date, Type, Vendor, Items, or Notes and save back to the database.

## Build
Requires Visual Studio 2022 (MSVC C++20), Windows 10/11 SDK, CMake, and Tesseract-OCR (`C:\Program Files\Tesseract-OCR\tesseract.exe`).

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
```

The compiled executable is placed at `build\Release\DocVault.exe`.

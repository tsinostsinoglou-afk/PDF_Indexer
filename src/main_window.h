#pragma once

#include "database.h"
#include "indexer.h"
#include "types.h"

#include <windows.h>
#include <string>
#include <vector>

namespace docvault {

class MainWindow {
public:
    MainWindow() = default;
    ~MainWindow();

    bool create(HINSTANCE hInstance, int nCmdShow);

private:
    static LRESULT CALLBACK static_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT wnd_proc(UINT msg, WPARAM wParam, LPARAM lParam);

    void init_controls();
    void layout_controls(int client_w, int client_h);
    void apply_font(HWND ctrl);

    void on_browse_folder();
    void on_clear_paths_storage();
    void on_start_scan(ScanMode mode = ScanMode::NewOnly);
    void on_upgrade_scan();
    void on_stop_scan();
    void on_open_settings();
    void on_open_pdf_tools();
    void on_edit_pdf_menu(HWND anchor_btn);
    void on_edit_pdf_text();
    void on_quick_rotate_page(int delta_deg_cw);
    void on_quick_delete_page();
    void on_open_instructions();
    void on_run_search();
    void on_clear_filters();
    void on_clear_document_list();
    void on_undo();
    void on_selection_changed();
    void on_save_metadata();
    void on_rename_inline();
    void on_auto_name_suggest();
    void on_rename_dialog();
    bool perform_rename_document(const std::string& requested_name);
    void on_open_selected_pdf();
    void on_show_selected_in_explorer();
    void on_reocr_selected(bool force_ai);
    void on_delete_selected();
    void on_copy_selected_path();
    void on_column_click(int col_idx);
    void on_listview_context_menu(POINT screen_pt);
    void on_index_progress(const IndexProgress& prog);

    void on_toggle_preview_mode();
    void on_preview_step_page(int delta);
    void render_current_pdf_preview();
    void clear_pdf_preview();
    static LRESULT CALLBACK preview_canvas_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void populate_saved_paths_ui();
    void populate_listview();
    void populate_detail_pane(const DocumentRecord* doc);
    void update_status_bar(const std::string& extra_msg = "");
    const DocumentRecord* selected_document() const;

    std::string get_control_text(HWND ctrl) const;
    void set_control_text(HWND ctrl, const std::string& utf8);

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    HFONT ui_font_ = nullptr;
    HFONT bold_font_ = nullptr;
    HFONT mono_font_ = nullptr;

    // Top folder bar
    HWND lbl_folder_ = nullptr;
    HWND cmb_folders_ = nullptr;
    HWND btn_browse_ = nullptr;
    HWND btn_clear_paths_ = nullptr;
    HWND btn_scan_ = nullptr;
    HWND btn_upgrade_scan_ = nullptr;
    HWND btn_stop_ = nullptr;
    HWND btn_pdf_tools_ = nullptr;
    HWND btn_settings_ = nullptr;
    HWND btn_help_ = nullptr;

    // Search & filter bar
    HWND lbl_search_ = nullptr;
    HWND edt_search_ = nullptr;
    HWND lbl_type_ = nullptr;
    HWND cmb_type_ = nullptr;
    HWND chk_date_ = nullptr;
    HWND dtp_from_ = nullptr;
    HWND lbl_to_ = nullptr;
    HWND dtp_to_ = nullptr;
    HWND btn_clear_ = nullptr;
    HWND btn_clear_list_ = nullptr;

    // Main split: ListView (left) + Detail Panel (right)
    HWND lv_results_ = nullptr;

    HWND grp_detail_ = nullptr;
    HWND lbl_det_file_ = nullptr;
    HWND lbl_det_filename_ = nullptr;
    HWND edt_det_filename_ = nullptr;
    HWND btn_rename_file_ = nullptr;
    HWND btn_autoname_file_ = nullptr;
    HWND lbl_det_date_ = nullptr;
    HWND edt_det_date_ = nullptr;
    HWND lbl_det_type_ = nullptr;
    HWND cmb_det_type_ = nullptr;
    HWND lbl_det_vendor_ = nullptr;
    HWND edt_det_vendor_ = nullptr;
    HWND lbl_det_docnum_ = nullptr;
    HWND edt_det_docnum_ = nullptr;
    HWND lbl_det_items_ = nullptr;
    HWND edt_det_items_ = nullptr;
    HWND lbl_det_notes_ = nullptr;
    HWND edt_det_notes_ = nullptr;
    HWND btn_save_meta_ = nullptr;
    HWND btn_open_pdf_ = nullptr;
    HWND btn_edit_pdf_ = nullptr;
    HWND btn_show_folder_ = nullptr;
    HWND btn_reocr_ = nullptr;

    // Visual PDF Preview + OCR Text Toggle Bar & Pane
    HWND btn_toggle_view_ = nullptr;
    HWND btn_prev_page_ = nullptr;
    HWND lbl_preview_page_ = nullptr;
    HWND btn_next_page_ = nullptr;
    HWND preview_canvas_ = nullptr;
    HWND lbl_det_ocr_ = nullptr;
    HWND edt_det_ocr_ = nullptr;

    // Live PDF Preview state
    bool show_pdf_preview_ = true;
    int preview_page_idx_ = 0;
    int preview_page_count_ = 0;
    std::wstring preview_loaded_path_;
    HBITMAP preview_hbmp_ = nullptr;
    int preview_bmp_w_ = 0;
    int preview_bmp_h_ = 0;
    double preview_zoom_ = 1.0;
    double preview_pan_x_ = 0.0;
    double preview_pan_y_ = 0.0;
    bool preview_panning_ = false;
    POINT preview_pan_start_{};
    double preview_pan_orig_x_ = 0.0;
    double preview_pan_orig_y_ = 0.0;

    // Bottom progress + status bar
    HWND progress_bar_ = nullptr;
    HWND status_bar_ = nullptr;

    // Unified Ctrl+Z Undo stack for MainWindow actions (file edits, rename, metadata, delete, clear list/paths)
    enum class UndoKind {
        FileBytes = 0,
        RenameFile,
        MetadataEdit,
        DeleteDocument,
        ClearPaths,
        ClearList
    };
    struct UndoEntry {
        UndoKind kind = UndoKind::MetadataEdit;
        std::string description;
        std::wstring file_path;
        std::vector<uint8_t> old_file_bytes;
        int64_t doc_id = 0;
        std::string old_path;
        std::string old_name;
        std::string new_path;
        std::string new_name;
        DocumentRecord old_doc;
        std::vector<PageText> old_pages;
        std::vector<std::string> old_saved_paths;
        std::vector<std::pair<DocumentRecord, std::vector<PageText>>> old_all_docs;
    };
    void push_undo(UndoEntry entry);
    std::vector<UndoEntry> undo_stack_;

    Database db_;
    FolderIndexer indexer_;
    AppSettings settings_;
    std::vector<std::string> saved_paths_;
    std::vector<DocumentRecord> results_;
    int selected_index_ = -1;
    int sort_col_ = 0;
    bool sort_asc_ = false;
    bool updating_detail_ = false;
    ULONGLONG last_live_refresh_tick_ = 0;
};

} // namespace docvault

#include "text_utils.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

namespace docvault {

std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string wide_to_utf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string collapse_whitespace(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = false;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!in_ws && !out.empty()) {
                out.push_back(' ');
                in_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            in_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

static wchar_t fold_char(wchar_t ch) {
    // ASCII uppercase -> lowercase
    if (ch >= L'A' && ch <= L'Z') return static_cast<wchar_t>(ch + (L'a' - L'A'));

    // Greek uppercase & accented -> lowercase unaccented
    switch (ch) {
        case 0x0386: // Ά
        case 0x0391: // Α
        case 0x03AC: // ά
            return 0x03B1; // α
        case 0x0392: return 0x03B2; // Β -> β
        case 0x0393: return 0x03B3; // Γ -> γ
        case 0x0394: return 0x03B4; // Δ -> δ
        case 0x0388: // Έ
        case 0x0395: // Ε
        case 0x03AD: // έ
            return 0x03B5; // ε
        case 0x0396: return 0x03B6; // Ζ -> ζ
        case 0x0389: // Ή
        case 0x0397: // Η
        case 0x03AE: // ή
            return 0x03B7; // η
        case 0x0398: return 0x03B8; // Θ -> θ
        case 0x038A: // Ί
        case 0x0399: // Ι
        case 0x03AA: // Ϊ
        case 0x03AF: // ί
        case 0x03CA: // ϊ
        case 0x0390: // ΐ
            return 0x03B9; // ι
        case 0x039A: return 0x03BA; // Κ -> κ
        case 0x039B: return 0x03BB; // Λ -> λ
        case 0x039C: return 0x03BC; // Μ -> μ
        case 0x039D: return 0x03BD; // Ν -> ν
        case 0x039E: return 0x03BE; // Ξ -> ξ
        case 0x038C: // Ό
        case 0x039F: // Ο
        case 0x03CC: // ό
            return 0x03BF; // ο
        case 0x03A0: return 0x03C0; // Π -> π
        case 0x03A1: return 0x03C1; // Ρ -> ρ
        case 0x03A3: // Σ
        case 0x03C2: // ς (final sigma)
            return 0x03C3; // σ
        case 0x03A4: return 0x03C4; // Τ -> τ
        case 0x038E: // Ύ
        case 0x03A5: // Υ
        case 0x03AB: // Ϋ
        case 0x03CD: // ύ
        case 0x03CB: // ϋ
        case 0x03B0: // ΰ
            return 0x03C5; // υ
        case 0x03A6: return 0x03C6; // Φ -> φ
        case 0x03A7: return 0x03C7; // Χ -> χ
        case 0x03A8: return 0x03C8; // Ψ -> ψ
        case 0x038F: // Ώ
        case 0x03A9: // Ω
        case 0x03CE: // ώ
            return 0x03C9; // ω
        default:
            break;
    }

    return ch;
}

std::string normalize_for_search(const std::string& utf8) {
    if (utf8.empty()) return {};
    std::wstring w = utf8_to_wide(utf8);
    if (w.empty()) return {};

    // First decompose combining marks via FoldStringW (handles Latin accents and polytonic Greek)
    int folded_len = FoldStringW(MAP_COMPOSITE, w.data(), static_cast<int>(w.size()), nullptr, 0);
    std::wstring decomposed;
    if (folded_len > 0) {
        decomposed.resize(static_cast<size_t>(folded_len));
        FoldStringW(MAP_COMPOSITE, w.data(), static_cast<int>(w.size()), decomposed.data(), folded_len);
    } else {
        decomposed = w;
    }

    std::wstring out;
    out.reserve(decomposed.size());
    for (wchar_t ch : decomposed) {
        // Skip Unicode combining diacritical marks (U+0300..U+036F)
        if (ch >= 0x0300 && ch <= 0x036F) continue;
        wchar_t f = fold_char(ch);
        // Also lowercase any remaining Latin-extended letters via Windows API
        if (f >= 0x00C0 && f <= 0x024F) {
            wchar_t tmp[2] = { f, 0 };
            CharLowerBuffW(tmp, 1);
            f = tmp[0];
        }
        out.push_back(f);
    }
    return wide_to_utf8(out);
}

static bool is_token_char(wchar_t ch) {
    if (iswalnum(ch)) return true;
    if (ch >= 0x0370 && ch <= 0x03FF) return true; // Greek
    if (ch == L'_' || ch == L'.' || ch == L'-' || ch == L'/') return true;
    return false;
}

static std::wstring fts_quote_prefix(const std::wstring& tok) {
    // Strip leading/trailing punctuation so FTS5 phrase/prefix matching stays clean
    size_t start = 0;
    while (start < tok.size() && (tok[start] == L'-' || tok[start] == L'/' || tok[start] == L'.')) ++start;
    size_t end = tok.size();
    while (end > start && (tok[end - 1] == L'-' || tok[end - 1] == L'/' || tok[end - 1] == L'.')) --end;
    if (start >= end) return {};

    std::wstring clean = tok.substr(start, end - start);
    std::wstring out = L"\"";
    for (wchar_t c : clean) {
        if (c == L'"') out += L"\"\"";
        else out.push_back(c);
    }
    out += L"\"*";
    return out;
}

static std::string normalize_date_filter_term(const std::string& raw) {
    // Converts DD/MM/YYYY or DD.MM.YYYY -> YYYY-MM-DD, MM/YYYY -> YYYY-MM; leaves YYYY or YYYY-MM as-is
    std::string s = trim(raw);
    std::vector<std::string> parts;
    std::string cur;
    for (char c : s) {
        if (c == '/' || c == '.' || c == '-') {
            if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(cur);

    auto pad2 = [](const std::string& p) { return p.size() == 1 ? ("0" + p) : p; };
    if (parts.size() == 3) {
        if (parts[0].size() == 4) return parts[0] + "-" + pad2(parts[1]) + "-" + pad2(parts[2]);
        if (parts[2].size() == 4) return parts[2] + "-" + pad2(parts[1]) + "-" + pad2(parts[0]);
    } else if (parts.size() == 2) {
        if (parts[0].size() == 4) return parts[0] + "-" + pad2(parts[1]);
        if (parts[1].size() == 4) return parts[1] + "-" + pad2(parts[0]);
    } else if (parts.size() == 1) {
        return parts[0];
    }
    return s;
}

std::string build_searchable_date_text(const std::string& iso_date) {
    std::string d = trim(iso_date);
    if (d.size() == 10 && d[4] == '-' && d[7] == '-') {
        std::string yyyy = d.substr(0, 4);
        std::string mm   = d.substr(5, 2);
        std::string dd   = d.substr(8, 2);
        // Include ISO + European DD/MM/YYYY + MM/YYYY so plain searches like "2006", "2006-05", or "14/05/2006" all hit
        return d + " " + dd + "/" + mm + "/" + yyyy + " " + mm + "/" + yyyy;
    }
    return d;
}

ParsedSearchQuery parse_search_query(const std::string& user_query) {
    ParsedSearchQuery res;
    std::string norm = normalize_for_search(user_query);
    std::wstring w = utf8_to_wide(norm);

    // Split by whitespace while honoring optional "quoted values" (including field:"quoted value")
    std::vector<std::wstring> raw_tokens;
    std::wstring cur;
    bool in_quotes = false;
    for (size_t i = 0; i < w.size(); ++i) {
        wchar_t ch = w[i];
        if (ch == L'"') {
            in_quotes = !in_quotes;
        } else if (iswspace(ch) && !in_quotes) {
            if (!cur.empty()) {
                raw_tokens.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) raw_tokens.push_back(cur);

    std::vector<std::wstring> fts_clauses;
    std::vector<std::wstring> fts_or_clauses;

    for (const auto& raw_tok : raw_tokens) {
        // Check for optional prefix:value syntax (not required; plain words work too)
        size_t colon = raw_tok.find(L':');
        if (colon != std::wstring::npos && colon > 0 && colon + 1 < raw_tok.size()) {
            std::wstring key = raw_tok.substr(0, colon);
            std::wstring val = raw_tok.substr(colon + 1);
            std::string val_utf8 = wide_to_utf8(val);

            if (key == L"date" || key == L"year" || key == L"ημερ" || key == L"ημερομηνια" || key == L"ετοσ") {
                std::string dt = normalize_date_filter_term(val_utf8);
                if (!dt.empty()) {
                    res.date_terms.push_back(dt);
                    res.highlight_terms.push_back(dt);
                    std::wstring qdt = fts_quote_prefix(utf8_to_wide(dt));
                    if (!qdt.empty()) fts_or_clauses.push_back(L"{issue_date_norm full_text_norm} : " + qdt);
                }
                continue;
            }

            std::wstring qv = fts_quote_prefix(val);
            if (!qv.empty()) {
                if (key == L"vendor" || key == L"supplier" || key == L"προμηθευτησ" || key == L"εταιρεια") {
                    std::wstring cl = L"{vendor_norm full_text_norm} : " + qv;
                    fts_clauses.push_back(cl);
                    fts_or_clauses.push_back(cl);
                    res.highlight_terms.push_back(val_utf8);
                    continue;
                }
                if (key == L"item" || key == L"items" || key == L"ειδοσ" || key == L"προιον") {
                    std::wstring cl = L"{items_norm full_text_norm} : " + qv;
                    fts_clauses.push_back(cl);
                    fts_or_clauses.push_back(cl);
                    res.highlight_terms.push_back(val_utf8);
                    continue;
                }
                if (key == L"type" || key == L"τυποσ") {
                    std::wstring cl = L"doc_type_norm : " + qv;
                    fts_clauses.push_back(cl);
                    fts_or_clauses.push_back(cl);
                    res.highlight_terms.push_back(val_utf8);
                    continue;
                }
                if (key == L"doc" || key == L"num" || key == L"no" || key == L"αρ") {
                    std::wstring cl = L"{doc_number_norm full_text_norm} : " + qv;
                    fts_clauses.push_back(cl);
                    fts_or_clauses.push_back(cl);
                    res.highlight_terms.push_back(val_utf8);
                    continue;
                }
                if (key == L"file" || key == L"name" || key == L"αρχειο") {
                    std::wstring cl = L"file_name_norm : " + qv;
                    fts_clauses.push_back(cl);
                    fts_or_clauses.push_back(cl);
                    res.highlight_terms.push_back(val_utf8);
                    continue;
                }
                if (key == L"note" || key == L"notes" || key == L"σημειωσεισ") {
                    std::wstring cl = L"notes_norm : " + qv;
                    fts_clauses.push_back(cl);
                    fts_or_clauses.push_back(cl);
                    res.highlight_terms.push_back(val_utf8);
                    continue;
                }
            }
        }

        // Plain term (no prefix required) — matches across ALL indexed columns including issue_date_norm!
        std::wstring clean;
        for (wchar_t ch : raw_tok) {
            if (is_token_char(ch) || ch == L' ') clean.push_back(ch);
            else clean.push_back(L' ');
        }
        std::wstring qv = fts_quote_prefix(clean);
        if (!qv.empty()) {
            fts_clauses.push_back(qv);
            fts_or_clauses.push_back(qv);
            res.highlight_terms.push_back(wide_to_utf8(clean));
        }
    }

    std::wstring combined_and;
    for (size_t i = 0; i < fts_clauses.size(); ++i) {
        if (i > 0) combined_and += L" AND ";
        combined_and += fts_clauses[i];
    }
    res.fts_match = wide_to_utf8(combined_and);

    std::wstring combined_or;
    for (size_t i = 0; i < fts_or_clauses.size(); ++i) {
        if (i > 0) combined_or += L" OR ";
        combined_or += fts_or_clauses[i];
    }
    res.fts_match_or = wide_to_utf8(combined_or);
    return res;
}

std::string build_match_snippet(const std::string& raw_text, const std::string& user_query, size_t max_chars) {
    if (raw_text.empty()) return {};
    std::string clean_raw = collapse_whitespace(raw_text);
    if (user_query.empty()) {
        std::wstring w = utf8_to_wide(clean_raw);
        if (w.size() <= max_chars) return clean_raw;
        return wide_to_utf8(w.substr(0, max_chars)) + "...";
    }

    ParsedSearchQuery parsed = parse_search_query(user_query);
    std::vector<std::wstring> terms;
    for (const auto& t : parsed.highlight_terms) {
        std::wstring wt = utf8_to_wide(normalize_for_search(t));
        if (!wt.empty()) terms.push_back(std::move(wt));
    }

    // Search line-by-line in original raw_text so we pick the most relevant line
    std::istringstream iss(raw_text);
    std::string line;
    std::string best_line;
    int best_score = 0;

    while (std::getline(iss, line)) {
        std::string trimmed = collapse_whitespace(line);
        if (trimmed.empty()) continue;
        std::wstring wnorm = utf8_to_wide(normalize_for_search(trimmed));
        int score = 0;
        for (const auto& t : terms) {
            if (wnorm.find(t) != std::wstring::npos) {
                score += 1;
            }
        }
        if (score > best_score) {
            best_score = score;
            best_line = trimmed;
            if (score == static_cast<int>(terms.size())) break;
        }
    }

    if (best_line.empty()) {
        std::wstring w = utf8_to_wide(clean_raw);
        if (w.size() <= max_chars) return clean_raw;
        return wide_to_utf8(w.substr(0, max_chars)) + "...";
    }

    std::wstring wbest = utf8_to_wide(best_line);
    if (wbest.size() <= max_chars) return best_line;
    return wide_to_utf8(wbest.substr(0, max_chars)) + "...";
}

bool compute_file_sha256(const std::wstring& file_path, std::string& out_hex, int64_t& out_size, int64_t& out_mtime) {
    std::wstring lp = to_win32_long_path(file_path);
    HANDLE hFile = CreateFileW(lp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER liSize{};
    if (!GetFileSizeEx(hFile, &liSize)) {
        CloseHandle(hFile);
        return false;
    }
    out_size = liSize.QuadPart;

    FILETIME ftWrite{};
    if (GetFileTime(hFile, nullptr, nullptr, &ftWrite)) {
        ULARGE_INTEGER ull{};
        ull.LowPart = ftWrite.dwLowDateTime;
        ull.HighPart = ftWrite.dwHighDateTime;
        // Convert Windows FILETIME (100ns since 1601) to Unix seconds
        constexpr uint64_t kEpochDiff = 116444736000000000ULL;
        out_mtime = (ull.QuadPart > kEpochDiff) ? static_cast<int64_t>((ull.QuadPart - kEpochDiff) / 10000000ULL) : 0;
    } else {
        out_mtime = 0;
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD hash_obj_size = 0, data_len = 0, hash_len = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hash_obj_size), sizeof(DWORD), &data_len, 0) == 0 &&
            BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(DWORD), &data_len, 0) == 0) {
            std::vector<UCHAR> hash_obj(hash_obj_size);
            std::vector<UCHAR> hash_val(hash_len);

            if (BCryptCreateHash(hAlg, &hHash, hash_obj.data(), hash_obj_size, nullptr, 0, 0) == 0) {
                std::vector<BYTE> buf(65536);
                DWORD bytes_read = 0;
                bool read_ok = true;
                while (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) && bytes_read > 0) {
                    if (BCryptHashData(hHash, buf.data(), bytes_read, 0) != 0) {
                        read_ok = false;
                        break;
                    }
                }
                if (read_ok && BCryptFinishHash(hHash, hash_val.data(), hash_len, 0) == 0) {
                    static const char kHex[] = "0123456789abcdef";
                    out_hex.clear();
                    out_hex.reserve(hash_len * 2);
                    for (UCHAR b : hash_val) {
                        out_hex.push_back(kHex[(b >> 4) & 0xF]);
                        out_hex.push_back(kHex[b & 0xF]);
                    }
                    ok = true;
                }
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }

    CloseHandle(hFile);
    return ok;
}

std::string base64_encode(const std::vector<uint8_t>& data) {
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= data.size()) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back(kTable[v & 0x3F]);
        i += 3;
    }
    if (i < data.size()) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < data.size()) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(i + 1 < data.size() ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

std::string current_timestamp_local() {
    std::time_t now = std::time(nullptr);
    std::tm tm_local{};
    localtime_s(&tm_local, &now);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
                  tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec);
    return buf;
}

std::wstring to_win32_long_path(const std::wstring& path) {
    if (path.empty()) return {};
    std::wstring p = path;
    for (wchar_t& c : p) {
        if (c == L'/') c = L'\\';
    }
    // Strip trailing backslashes except root (e.g. C:\ or \\server\share\)
    while (p.size() > 3 && p.back() == L'\\') {
        p.pop_back();
    }
    if (p.rfind(L"\\\\?\\", 0) == 0) {
        return p;
    }
    if (p.rfind(L"\\\\", 0) == 0) {
        // UNC network path: \\server\share\... -> \\?\UNC\server\share\...
        return L"\\\\?\\UNC\\" + p.substr(2);
    }
    if (p.size() >= 240 && p.size() >= 3 && p[1] == L':' && p[2] == L'\\') {
        return L"\\\\?\\" + p;
    }
    return p;
}

bool read_file_bytes(const std::wstring& path, std::vector<uint8_t>& out) {
    out.clear();
    std::wstring lp = to_win32_long_path(path);
    HANDLE hFile = CreateFileW(lp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart < 0 || sz.QuadPart > 256LL * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t total_read = 0;
    while (total_read < out.size()) {
        DWORD to_read = static_cast<DWORD>((std::min<size_t>)(out.size() - total_read, 4 * 1024 * 1024));
        DWORD chunk = 0;
        if (!ReadFile(hFile, out.data() + total_read, to_read, &chunk, nullptr) || chunk == 0) {
            out.clear();
            CloseHandle(hFile);
            return false;
        }
        total_read += chunk;
    }
    CloseHandle(hFile);
    return true;
}

} // namespace docvault

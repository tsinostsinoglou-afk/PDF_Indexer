#include "doc_parser.h"
#include "text_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <regex>
#include <sstream>
#include <vector>

namespace docvault {

namespace {

bool is_valid_date(int y, int m, int d) {
    if (y < 1995 || y > 2099) return false;
    if (m < 1 || m > 12) return false;
    if (d < 1 || d > 31) return false;
    static const int kDays[] = { 0,31,29,31,30,31,30,31,31,30,31,30,31 };
    return d <= kDays[m];
}

std::string format_iso_date(int y, int m, int d) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", y, m, d);
    return buf;
}

int parse_month_name(const std::string& norm_word) {
    // English & Greek (accent-stripped lowercase)
    if (norm_word.rfind("jan", 0) == 0 || norm_word.rfind("ιαν", 0) == 0) return 1;
    if (norm_word.rfind("feb", 0) == 0 || norm_word.rfind("φεβ", 0) == 0) return 2;
    if (norm_word.rfind("mar", 0) == 0 || norm_word.rfind("μαρ", 0) == 0) return 3;
    if (norm_word.rfind("apr", 0) == 0 || norm_word.rfind("απρ", 0) == 0) return 4;
    if (norm_word == "may" || norm_word.rfind("μαι", 0) == 0) return 5;
    if (norm_word.rfind("jun", 0) == 0 || norm_word.rfind("ιουν", 0) == 0) return 6;
    if (norm_word.rfind("jul", 0) == 0 || norm_word.rfind("ιουλ", 0) == 0) return 7;
    if (norm_word.rfind("aug", 0) == 0 || norm_word.rfind("αυγ", 0) == 0) return 8;
    if (norm_word.rfind("sep", 0) == 0 || norm_word.rfind("σεπ", 0) == 0) return 9;
    if (norm_word.rfind("oct", 0) == 0 || norm_word.rfind("οκτ", 0) == 0) return 10;
    if (norm_word.rfind("nov", 0) == 0 || norm_word.rfind("νοε", 0) == 0) return 11;
    if (norm_word.rfind("dec", 0) == 0 || norm_word.rfind("δεκ", 0) == 0) return 12;
    return 0;
}

bool contains_any(const std::string& haystack, const std::vector<std::string>& needles) {
    for (const auto& n : needles) {
        if (haystack.find(n) != std::string::npos) return true;
    }
    return false;
}

std::string detect_doc_type(const std::string& norm_text, const std::string& norm_filename) {
    // Check strong GRN keywords first (some GRNs mention invoice reference)
    const std::vector<std::string> grn_kw = {
        "goods received", "goods receipt", "grn", "delivery note", "packing slip",
        "δελτιο παραλαβησ", "δελτιο αποστολησ", "παραλαβη εμπορευματων", "αποδειξη παραλαβησ"
    };
    const std::vector<std::string> tech_kw = {
        "technician", "service report", "service receipt", "visit report", "field service",
        "maintenance report", "work order", "repair report",
        "τεχνικη επισκεψη", "δελτιο τεχνικησ", "δελτιο επισκεψησ", "δελτιο σερβισ",
        "εργασιεσ τεχνικου", "τεχνικοσ", "επισκεψη τεχνικου", "δελτιο παροχησ τεχν"
    };
    const std::vector<std::string> inv_kw = {
        "invoice", "tax invoice", "credit note", "proforma", "receipt",
        "τιμολογιο", "αποδειξη λιανικησ", "αποδειξη παροχησ", "τιμ-δα", "τ.π.υ.", "τπυ", "τδα"
    };

    // Prioritize top 1200 bytes (header area) + filename
    std::string header = norm_filename + " " + norm_text.substr(0, (std::min<size_t>)(norm_text.size(), 1400));

    int score_inv = 0, score_grn = 0, score_tech = 0;
    for (const auto& k : grn_kw) {
        if (header.find(k) != std::string::npos) score_grn += 3;
        else if (norm_text.find(k) != std::string::npos) score_grn += 1;
    }
    for (const auto& k : tech_kw) {
        if (header.find(k) != std::string::npos) score_tech += 3;
        else if (norm_text.find(k) != std::string::npos) score_tech += 1;
    }
    for (const auto& k : inv_kw) {
        if (header.find(k) != std::string::npos) score_inv += 3;
        else if (norm_text.find(k) != std::string::npos) score_inv += 1;
    }

    // Combined "Τιμολόγιο - Δελτίο Αποστολής" is primarily an Invoice
    if (header.find("τιμολογιο") != std::string::npos && header.find("δελτιο αποστολησ") != std::string::npos) {
        score_inv += 4;
    }

    if (score_tech > score_inv && score_tech > score_grn && score_tech >= 2) return "Tech Visit";
    if (score_grn > score_inv && score_grn >= 2) return "GRN";
    if (score_inv >= 2) return "Invoice";
    if (score_grn > 0) return "GRN";
    if (score_tech > 0) return "Tech Visit";
    if (score_inv > 0) return "Invoice";
    return "Other";
}

std::string extract_issue_date(const std::vector<std::string>& lines, const std::string& filename) {
    const std::regex re_dmy(R"((\d{1,2})[./-](\d{1,2})[./-](\d{2,4}))");
    const std::regex re_ymd(R"((\d{4})[./-](\d{1,2})[./-](\d{1,2}))");

    const std::vector<std::string> date_labels = {
        "ημερομηνια", "ημ/νια", "ημνια", "εκδοση", "date", "issued", "issue date",
        "invoice date", "visit date", "dated", "ημερ."
    };
    const std::vector<std::string> bad_labels = {
        "due date", "ληξη", "expiry", "valid until", "warranty", "εγγυηση"
    };

    struct Candidate {
        std::string iso;
        int score;
    };
    std::vector<Candidate> cands;

    for (size_t idx = 0; idx < lines.size(); ++idx) {
        std::string norm_line = normalize_for_search(lines[idx]);
        int line_bonus = (idx < 25) ? 4 : 0;
        if (contains_any(norm_line, date_labels)) line_bonus += 10;
        // Also give label bonus if the previous line was a standalone date header box
        if (idx > 0 && contains_any(normalize_for_search(lines[idx - 1]), date_labels)) line_bonus += 8;
        if (contains_any(norm_line, bad_labels)) line_bonus -= 8;

        // Check YYYY-MM-DD
        for (std::sregex_iterator it(lines[idx].begin(), lines[idx].end(), re_ymd), end; it != end; ++it) {
            int y = std::stoi((*it)[1].str());
            int m = std::stoi((*it)[2].str());
            int d = std::stoi((*it)[3].str());
            if (is_valid_date(y, m, d)) {
                cands.push_back({ format_iso_date(y, m, d), 12 + line_bonus });
            }
        }

        // Check DD/MM/YYYY or DD.MM.YY
        for (std::sregex_iterator it(lines[idx].begin(), lines[idx].end(), re_dmy), end; it != end; ++it) {
            int d = std::stoi((*it)[1].str());
            int m = std::stoi((*it)[2].str());
            int y = std::stoi((*it)[3].str());
            if (y < 100) y += (y >= 70 ? 1900 : 2000);
            if (is_valid_date(y, m, d)) {
                cands.push_back({ format_iso_date(y, m, d), 10 + line_bonus });
            } else if (is_valid_date(y, d, m)) {
                // US MM/DD/YYYY fallback
                cands.push_back({ format_iso_date(y, d, m), 6 + line_bonus });
            }
        }

        // Check "DD Month YYYY" (English or Greek month words)
        std::istringstream wss(norm_line);
        std::vector<std::string> toks;
        std::string tok;
        while (wss >> tok) toks.push_back(tok);
        for (size_t t = 0; t + 2 < toks.size(); ++t) {
            int m = parse_month_name(toks[t + 1]);
            if (m > 0) {
                try {
                    int d = std::stoi(toks[t]);
                    int y = std::stoi(toks[t + 2]);
                    if (y < 100) y += 2000;
                    if (is_valid_date(y, m, d)) {
                        cands.push_back({ format_iso_date(y, m, d), 11 + line_bonus });
                    }
                } catch (...) {}
            }
        }
    }

    // Fallback: date embedded in filename (e.g. 2026-03-14_invoice.pdf or 14-03-2026.pdf)
    if (cands.empty()) {
        std::smatch m;
        if (std::regex_search(filename, m, re_ymd)) {
            int y = std::stoi(m[1].str()), mo = std::stoi(m[2].str()), d = std::stoi(m[3].str());
            if (is_valid_date(y, mo, d)) cands.push_back({ format_iso_date(y, mo, d), 5 });
        } else if (std::regex_search(filename, m, re_dmy)) {
            int d = std::stoi(m[1].str()), mo = std::stoi(m[2].str()), y = std::stoi(m[3].str());
            if (y < 100) y += 2000;
            if (is_valid_date(y, mo, d)) cands.push_back({ format_iso_date(y, mo, d), 5 });
        }
    }

    if (cands.empty()) return {};
    auto best = std::max_element(cands.begin(), cands.end(),
                                 [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    return best->iso;
}

std::string extract_doc_number(const std::vector<std::string>& lines) {
    const std::vector<std::string> labels = {
        "invoice no", "invoice #", "inv no", "grn no", "grn #", "receipt no", "order no",
        "αριθμοσ", "αρ. παραστατικου", "αρ. τιμολογιου", "αρ. δελτιου", "παραστατικο", "σειρα", "α/α"
    };
    const std::regex re_num(R"((?:no\.?|#|αρ\.?|αριθμ\S*|σειρα)?\s*[:\-]?\s*([A-Za-z\x80-\xFF]{0,4}[\-/]?\d{2,12}(?:[\-/]\d{1,6})?))",
                            std::regex::icase);
    const std::regex re_plain_num(R"(\b([A-Za-z]{0,3}[\-/]?\d{2,12}(?:[\-/]\d{1,6})?)\b)");

    size_t scan_limit = (std::min<size_t>)(lines.size(), 35);
    for (size_t i = 0; i < scan_limit; ++i) {
        std::string norm = normalize_for_search(lines[i]);
        if (!contains_any(norm, labels)) continue;
        // Skip VAT/AFM/GEMI/MARK lines
        if (norm.find("αφμ") != std::string::npos || norm.find("α.φ.μ") != std::string::npos ||
            norm.find("vat") != std::string::npos || norm.find("γεμη") != std::string::npos ||
            norm.find("μαρκ") != std::string::npos || norm.find("mydata") != std::string::npos)
            continue;
        std::smatch m;
        if (std::regex_search(lines[i], m, re_num)) {
            std::string val = trim(m[1].str());
            if (val.size() >= 2 && val.size() <= 24) return val;
        }
        // Look ahead to the next line for Greek invoice two-row header boxes (Label on line i, value on line i+1)
        if (i + 1 < scan_limit) {
            std::string next_norm = normalize_for_search(lines[i + 1]);
            if (next_norm.find("αφμ") == std::string::npos && next_norm.find("α.φ.μ") == std::string::npos &&
                next_norm.find("μαρκ") == std::string::npos) {
                if (std::regex_search(lines[i + 1], m, re_plain_num)) {
                    std::string val = trim(m[1].str());
                    // Avoid mistaking a date (DD/MM/YYYY) for a doc number
                    if (val.size() >= 2 && val.size() <= 20 && val.find('/') == std::string::npos) {
                        return val;
                    }
                }
            }
        }
    }
    return {};
}

std::string extract_vendor(const std::vector<std::string>& lines) {
    const std::vector<std::string> company_hints = {
        "α.ε.", "αεβε", "ε.π.ε.", "ο.ε.", "ε.ε.", "ι.κ.ε.", "ικε", "μονοπροσωπη",
        "ltd", "llc", "inc", "corp", "gmbh", "s.a.", "co.", "group", "systems", "tech", "service"
    };
    const std::vector<std::string> skip_words = {
        "τιμολογιο", "δελτιο", "invoice", "receipt", "goods received", "ημερομηνια",
        "date", "σελιδα", "page", "α.φ.μ", "αφμ", "δ.ο.υ", "γεμη", "γ.ε.μη", "mydata", "μαρκ",
        "τηλ", "tel", "fax", "email", "http", "www."
    };

    size_t limit = (std::min<size_t>)(lines.size(), 18);
    // Pass 1: Look for explicit company suffix in header lines
    for (size_t i = 0; i < limit; ++i) {
        std::string line = collapse_whitespace(lines[i]);
        if (line.size() < 4 || line.size() > 90) continue;
        std::string norm = normalize_for_search(line);
        if (contains_any(norm, company_hints) && !contains_any(norm, skip_words)) {
            return line;
        }
    }
    // Pass 2: First reasonably clean header line
    for (size_t i = 0; i < (std::min<size_t>)(lines.size(), 8); ++i) {
        std::string line = collapse_whitespace(lines[i]);
        if (line.size() < 4 || line.size() > 75) continue;
        std::string norm = normalize_for_search(line);
        if (contains_any(norm, skip_words)) continue;
        // Require at least 4 letters
        int letters = 0;
        for (unsigned char c : line) {
            if (std::isalpha(c) || c >= 0x80) ++letters;
        }
        if (letters >= 4) return line;
    }
    return {};
}

std::string extract_items(const std::vector<std::string>& lines) {
    const std::vector<std::string> table_headers = {
        "περιγραφη", "ειδοσ", "προιον", "description", "item", "product", "qty", "ποσοτητα", "εργασιεσ"
    };
    const std::vector<std::string> stop_words = {
        "συνολο", "καθαρη αξια", "φ.π.α", "φπα", "υπολοιπο", "πληρωτεο", "subtotal", "total", "grand total", "vat", "iban", "τραπεζα"
    };
    const std::vector<std::string> noise_words = {
        "σελιδα", "page ", "α.φ.μ", "δ.ο.υ", "τηλεφωνο", "διευθυνση", "email", "www.", "http", "υπογραφη", "signature"
    };

    bool in_table = false;
    std::vector<std::string> picked;

    for (size_t i = 0; i < lines.size() && picked.size() < 20; ++i) {
        std::string line = collapse_whitespace(lines[i]);
        if (line.size() < 5) continue;
        std::string norm = normalize_for_search(line);

        if (contains_any(norm, table_headers) && line.size() < 120) {
            in_table = true;
            continue;
        }
        if (in_table && contains_any(norm, stop_words)) {
            in_table = false;
            continue;
        }
        if (contains_any(norm, noise_words)) continue;

        if (in_table) {
            // Keep lines with meaningful text (at least 4 alpha/UTF-8 bytes)
            int alpha = 0;
            for (unsigned char c : line) {
                if (std::isalpha(c) || c >= 0x80) ++alpha;
            }
            if (alpha >= 4) {
                picked.push_back(line);
            }
        }
    }

    // Fallback if no clear table header was found: grab lines that look like item+qty/price
    if (picked.empty()) {
        const std::regex re_price_or_qty(R"((\d+[.,]\d{2}|\b\d+\s*(?:τεμ|τμχ|pcs|ea|units?|kg|m|hr|hrs)\b))", std::regex::icase);
        for (size_t i = 0; i < lines.size() && picked.size() < 12; ++i) {
            std::string line = collapse_whitespace(lines[i]);
            if (line.size() < 8 || line.size() > 140) continue;
            std::string norm = normalize_for_search(line);
            if (contains_any(norm, stop_words) || contains_any(norm, noise_words)) continue;
            if (std::regex_search(line, re_price_or_qty)) {
                picked.push_back(line);
            }
        }
    }

    std::ostringstream oss;
    for (size_t i = 0; i < picked.size(); ++i) {
        if (i > 0) oss << "\n";
        oss << picked[i];
    }
    return oss.str();
}

} // namespace

void parse_document_offline(DocumentRecord& doc) {
    // Cap metadata scan window to first ~20 KB (first several pages) so 1,000-page books parse in < 2 ms
    std::string sample = doc.full_text.size() > 20000 ? doc.full_text.substr(0, 20000) : doc.full_text;

    std::vector<std::string> lines;
    {
        std::istringstream iss(sample);
        std::string line;
        while (std::getline(iss, line) && lines.size() < 400) {
            std::string t = trim(line);
            if (!t.empty()) lines.push_back(std::move(t));
        }
    }

    std::string norm_text = normalize_for_search(sample);
    std::string norm_file = normalize_for_search(doc.file_name);

    doc.doc_type   = detect_doc_type(norm_text, norm_file);
    doc.issue_date = extract_issue_date(lines, doc.file_name);
    doc.doc_number = extract_doc_number(lines);
    doc.vendor     = extract_vendor(lines);
    doc.items      = extract_items(lines);
}

} // namespace docvault

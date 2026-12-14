#include "ai_extractor.h"
#include "text_utils.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <sstream>

namespace docvault {

namespace {

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 32);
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

void append_utf8_codepoint(std::string& out, uint32_t cp) {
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
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        char c = s[pos + i];
        val <<= 4;
        if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(10 + c - 'A');
        else return false;
    }
    out = val;
    return true;
}

// Parses a JSON string starting at the opening quote `pos`. Advances `pos` past closing quote.
bool parse_json_string(const std::string& json, size_t& pos, std::string& out) {
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') return true;
        if (c == '\\') {
            if (pos >= json.size()) return false;
            char esc = json[pos++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(json, pos, cp)) return false;
                    pos += 4;
                    // Handle UTF-16 surrogate pair
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= json.size() && json[pos] == '\\' && json[pos + 1] == 'u') {
                        uint32_t low = 0;
                        if (parse_hex4(json, pos + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                            pos += 6;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                    }
                    append_utf8_codepoint(out, cp);
                    break;
                }
                default:
                    out.push_back(esc);
                    break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

size_t skip_ws(const std::string& s, size_t pos) {
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
    return pos;
}

// Extracts a string field value `"key": "value"` from a JSON object string.
bool extract_json_string_field(const std::string& json, const std::string& key, std::string& out_val) {
    std::string needle = "\"" + key + "\"";
    size_t search_pos = 0;
    while (true) {
        size_t idx = json.find(needle, search_pos);
        if (idx == std::string::npos) return false;
        size_t p = skip_ws(json, idx + needle.size());
        if (p < json.size() && json[p] == ':') {
            p = skip_ws(json, p + 1);
            if (p < json.size() && json[p] == '"') {
                return parse_json_string(json, p, out_val);
            }
            if (p + 4 <= json.size() && json.compare(p, 4, "null") == 0) {
                out_val.clear();
                return true;
            }
        }
        search_pos = idx + needle.size();
    }
}

// Extracts an array of strings `"key": ["a", "b"]` joined by newlines (or falls back to string).
bool extract_json_string_or_array(const std::string& json, const std::string& key, std::string& out_val) {
    std::string needle = "\"" + key + "\"";
    size_t search_pos = 0;
    while (true) {
        size_t idx = json.find(needle, search_pos);
        if (idx == std::string::npos) return false;
        size_t p = skip_ws(json, idx + needle.size());
        if (p < json.size() && json[p] == ':') {
            p = skip_ws(json, p + 1);
            if (p < json.size() && json[p] == '"') {
                return parse_json_string(json, p, out_val);
            }
            if (p < json.size() && json[p] == '[') {
                ++p;
                std::ostringstream oss;
                bool first = true;
                while (p < json.size()) {
                    p = skip_ws(json, p);
                    if (p < json.size() && json[p] == ']') break;
                    if (p < json.size() && json[p] == '"') {
                        std::string elem;
                        if (!parse_json_string(json, p, elem)) break;
                        elem = trim(elem);
                        if (!elem.empty()) {
                            if (!first) oss << "\n";
                            oss << elem;
                            first = false;
                        }
                        p = skip_ws(json, p);
                        if (p < json.size() && json[p] == ',') ++p;
                    } else {
                        ++p;
                    }
                }
                out_val = oss.str();
                return true;
            }
        }
        search_pos = idx + needle.size();
    }
}

std::string strip_markdown_fences(std::string s) {
    s = trim(s);
    if (s.rfind("```", 0) == 0) {
        size_t nl = s.find('\n');
        if (nl != std::string::npos) s.erase(0, nl + 1);
        size_t end_fence = s.rfind("```");
        if (end_fence != std::string::npos) s.erase(end_fence);
    }
    return trim(s);
}

bool https_post_json(
    const std::wstring& host,
    const std::wstring& path,
    const std::wstring& extra_headers,
    const std::string& body,
    std::string& out_response,
    std::string& out_error) {

    HINTERNET hSession = WinHttpOpen(L"DocVault/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        out_error = "WinHttpOpen failed";
        return false;
    }

    WinHttpSetTimeouts(hSession, 10000, 15000, 30000, 60000);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        out_error = "WinHttpConnect failed";
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        out_error = "WinHttpOpenRequest failed";
        return false;
    }

    std::wstring headers = L"Content-Type: application/json\r\n" + extra_headers;
    BOOL sent = WinHttpSendRequest(hRequest,
                                   headers.c_str(),
                                   static_cast<DWORD>(headers.size()),
                                   const_cast<char*>(body.data()),
                                   static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()),
                                   0);
    if (!sent || !WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        out_error = "HTTPS request failed (WinHTTP error " + std::to_string(err) + ")";
        return false;
    }

    DWORD status_code = 0;
    DWORD status_len = sizeof(status_code);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_len, WINHTTP_NO_HEADER_INDEX);

    out_response.clear();
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
        std::vector<char> chunk(avail);
        DWORD got = 0;
        if (WinHttpReadData(hRequest, chunk.data(), avail, &got) && got > 0) {
            out_response.append(chunk.data(), got);
        } else {
            break;
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (status_code < 200 || status_code >= 300) {
        out_error = "AI API HTTP " + std::to_string(status_code) + ": " + out_response.substr(0, 260);
        return false;
    }
    return true;
}

std::string build_extraction_prompt(const DocumentRecord& doc) {
    std::string clipped_ocr = doc.full_text;
    if (clipped_ocr.size() > 14000) clipped_ocr.resize(14000);

    std::ostringstream oss;
    oss << "Extract structured metadata from this scanned business document (usually an Invoice, "
           "Goods Received Note / Delivery Note, or Technician Visit / Service Receipt, in Greek or English). "
           "Return ONLY valid JSON with these exact keys:\n"
           "{\n"
           "  \"doc_type\": \"Invoice\" | \"GRN\" | \"Tech Visit\" | \"Other\",\n"
           "  \"issue_date\": \"YYYY-MM-DD\" (or \"\" if not found),\n"
           "  \"vendor\": \"supplier or technician company name\",\n"
           "  \"doc_number\": \"invoice/GRN/receipt number\",\n"
           "  \"items\": [\"item or service description 1\", \"item 2\"],\n"
           "  \"notes\": \"short summary including any handwritten notes if visible\"\n"
           "}\n\n"
           "Filename: " << doc.file_name << "\n"
           "OCR Text:\n" << clipped_ocr;
    return oss.str();
}

} // namespace

bool enhance_document_with_ai(
    const AppSettings& settings,
    const std::vector<uint8_t>& first_page_png,
    DocumentRecord& doc,
    std::string& out_error) {

    if (settings.ai_provider == AiProvider::None || trim(settings.ai_api_key).empty()) {
        return false;
    }

    std::string prompt = build_extraction_prompt(doc);
    bool include_img = settings.ai_send_first_page_image && !first_page_png.empty() && first_page_png.size() < 8 * 1024 * 1024;
    std::string b64_img = include_img ? base64_encode(first_page_png) : std::string();

    std::string raw_resp;
    std::string model_json_text;

    if (settings.ai_provider == AiProvider::Gemini) {
        std::string model = settings.ai_model.empty() ? "gemini-2.5-flash" : settings.ai_model;
        std::wstring host = L"generativelanguage.googleapis.com";
        std::wstring path = L"/v1beta/models/" + utf8_to_wide(model) + L":generateContent?key=" + utf8_to_wide(trim(settings.ai_api_key));

        std::ostringstream body;
        body << "{\"contents\":[{\"parts\":[{\"text\":\"" << json_escape(prompt) << "\"}";
        if (include_img) {
            body << ",{\"inline_data\":{\"mime_type\":\"image/png\",\"data\":\"" << b64_img << "\"}}";
        }
        body << "]}],\"generationConfig\":{\"responseMimeType\":\"application/json\",\"temperature\":0.1}}";

        if (!https_post_json(host, path, L"", body.str(), raw_resp, out_error)) {
            return false;
        }
        if (!extract_json_string_field(raw_resp, "text", model_json_text)) {
            out_error = "Gemini response did not contain JSON text";
            return false;
        }
    } else if (settings.ai_provider == AiProvider::OpenAI) {
        std::string model = settings.ai_model.empty() ? "gpt-4o-mini" : settings.ai_model;
        std::wstring host = L"api.openai.com";
        std::wstring path = L"/v1/chat/completions";
        std::wstring auth = L"Authorization: Bearer " + utf8_to_wide(trim(settings.ai_api_key)) + L"\r\n";

        std::ostringstream body;
        body << "{\"model\":\"" << json_escape(model) << "\",\"temperature\":0.1,"
             << "\"response_format\":{\"type\":\"json_object\"},"
             << "\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\""
             << json_escape(prompt) << "\"}";
        if (include_img) {
            body << ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/png;base64," << b64_img << "\"}}";
        }
        body << "]}]}";

        if (!https_post_json(host, path, auth, body.str(), raw_resp, out_error)) {
            return false;
        }
        if (!extract_json_string_field(raw_resp, "content", model_json_text)) {
            out_error = "OpenAI response did not contain message content";
            return false;
        }
    } else {
        return false;
    }

    model_json_text = strip_markdown_fences(model_json_text);

    std::string val;
    if (extract_json_string_field(model_json_text, "doc_type", val)) {
        val = trim(val);
        if (val == "Invoice" || val == "GRN" || val == "Tech Visit" || val == "Other") {
            doc.doc_type = val;
        }
    }
    if (extract_json_string_field(model_json_text, "issue_date", val)) {
        val = trim(val);
        if (val.size() == 10 && val[4] == '-' && val[7] == '-') {
            doc.issue_date = val;
        }
    }
    if (extract_json_string_field(model_json_text, "vendor", val) && !trim(val).empty()) {
        doc.vendor = trim(val);
    }
    if (extract_json_string_field(model_json_text, "doc_number", val) && !trim(val).empty()) {
        doc.doc_number = trim(val);
    }
    if (extract_json_string_or_array(model_json_text, "items", val) && !trim(val).empty()) {
        doc.items = trim(val);
    }
    if (extract_json_string_field(model_json_text, "notes", val) && !trim(val).empty()) {
        doc.notes = trim(val);
    }

    return true;
}

} // namespace docvault

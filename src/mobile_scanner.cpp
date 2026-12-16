#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "mobile_scanner.h"
#include "pdf_tools.h"
#include "text_utils.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace docvault {

namespace fs = std::filesystem;

namespace {

constexpr UINT WM_MOBILE_RECEIVED = WM_APP + 205;

// =============================================================================
// Compact ISO/IEC 18004 QR Code Encoder (Versions 2-4, ECC Level L, Byte Mode)
// Pure C++, single-block Reed-Solomon GF(256), scannable by iOS & Android.
// =============================================================================
struct QrMatrix {
    int size = 0;
    std::vector<uint8_t> modules; // 1 = dark, 0 = light

    bool at(int x, int y) const {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)] != 0;
    }
};

uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1) r ^= a;
        bool hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= 0x1D; // x^8 + x^4 + x^3 + x^2 + 1
        b >>= 1;
    }
    return r;
}

std::vector<uint8_t> rs_compute_ecc(const std::vector<uint8_t>& data, int ecc_len) {
    std::vector<uint8_t> gen(static_cast<size_t>(ecc_len), 0);
    gen[static_cast<size_t>(ecc_len) - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < ecc_len; ++i) {
        for (int j = 0; j < ecc_len; ++j) {
            gen[static_cast<size_t>(j)] = gf_mul(gen[static_cast<size_t>(j)], root);
            if (j + 1 < ecc_len) gen[static_cast<size_t>(j)] ^= gen[static_cast<size_t>(j + 1)];
        }
        root = gf_mul(root, 0x02);
    }

    std::vector<uint8_t> rem(static_cast<size_t>(ecc_len), 0);
    for (uint8_t b : data) {
        uint8_t factor = b ^ rem[0];
        std::memmove(rem.data(), rem.data() + 1, static_cast<size_t>(ecc_len - 1));
        rem[static_cast<size_t>(ecc_len - 1)] = 0;
        for (int j = 0; j < ecc_len; ++j) {
            rem[static_cast<size_t>(j)] ^= gf_mul(gen[static_cast<size_t>(j)], factor);
        }
    }
    return rem;
}

uint16_t compute_qr_format_bits(int mask_id) {
    // ECC Level L = 01 (binary) -> 5-bit data = (01 << 3) | mask_id
    uint32_t data = static_cast<uint32_t>((1 << 3) | (mask_id & 7));
    uint32_t rem = data << 10;
    for (int i = 14; i >= 10; --i) {
        if ((rem >> i) & 1) rem ^= (0x537u << (i - 10));
    }
    return static_cast<uint16_t>(((data << 10) | rem) ^ 0x5412u);
}

QrMatrix encode_qr_code(const std::string& text) {
    // Pick smallest single-block Version (2, 3, or 4) that fits `text` in Byte mode (ECC L)
    int ver = 2, data_cw = 34, ecc_cw = 10, align = 18;
    if (text.size() > 32) { ver = 3; data_cw = 55; ecc_cw = 15; align = 22; }
    if (text.size() > 53) { ver = 4; data_cw = 80; ecc_cw = 20; align = 26; }

    // Build bitstream: mode(0100) + len(8 bits) + payload bytes + terminator + pad
    std::vector<uint8_t> bits;
    auto push_bits = [&](uint32_t val, int count) {
        for (int i = count - 1; i >= 0; --i) bits.push_back(static_cast<uint8_t>((val >> i) & 1));
    };
    size_t max_payload = static_cast<size_t>(data_cw - 2);
    size_t payload_len = (std::min)(text.size(), max_payload);
    push_bits(0x4, 4); // Byte mode
    push_bits(static_cast<uint32_t>(payload_len), 8);
    for (size_t i = 0; i < payload_len; ++i) push_bits(static_cast<uint8_t>(text[i]), 8);
    for (int i = 0; i < 4 && bits.size() < static_cast<size_t>(data_cw * 8); ++i) bits.push_back(0);
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<uint8_t> codewords;
    codewords.reserve(static_cast<size_t>(data_cw + ecc_cw));
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int k = 0; k < 8; ++k) b = static_cast<uint8_t>((b << 1) | bits[i + k]);
        codewords.push_back(b);
    }
    const uint8_t pad_bytes[2] = { 0xEC, 0x11 };
    int pad_i = 0;
    while (static_cast<int>(codewords.size()) < data_cw) {
        codewords.push_back(pad_bytes[pad_i++ & 1]);
    }
    auto ecc = rs_compute_ecc(codewords, ecc_cw);
    codewords.insert(codewords.end(), ecc.begin(), ecc.end());

    const int S = 17 + 4 * ver;
    QrMatrix qr;
    qr.size = S;
    qr.modules.assign(static_cast<size_t>(S * S), 0);
    std::vector<uint8_t> is_func(static_cast<size_t>(S * S), 0);

    auto set_func = [&](int x, int y, bool dark) {
        if (x < 0 || y < 0 || x >= S || y >= S) return;
        size_t idx = static_cast<size_t>(y * S + x);
        qr.modules[idx] = dark ? 1 : 0;
        is_func[idx] = 1;
    };

    // Finder patterns + separators
    auto draw_finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                int x = cx + dx, y = cy + dy;
                if (x < 0 || y < 0 || x >= S || y >= S) continue;
                int dist = (std::max)(std::abs(dx), std::abs(dy));
                bool dark = (dist != 2 && dist != 4);
                set_func(x, y, dark);
            }
        }
    };
    draw_finder(3, 3);
    draw_finder(S - 4, 3);
    draw_finder(3, S - 4);

    // Alignment pattern
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int dist = (std::max)(std::abs(dx), std::abs(dy));
            set_func(align + dx, align + dy, dist != 1);
        }
    }

    // Timing patterns
    for (int i = 0; i < S; ++i) {
        if (!is_func[static_cast<size_t>(6 * S + i)]) set_func(i, 6, (i % 2) == 0);
        if (!is_func[static_cast<size_t>(i * S + 6)]) set_func(6, i, (i % 2) == 0);
    }

    // Reserve format info areas + fixed dark module
    for (int i = 0; i <= 8; ++i) {
        if (!is_func[static_cast<size_t>(8 * S + i)]) set_func(i, 8, false);
        if (!is_func[static_cast<size_t>(i * S + 8)]) set_func(8, i, false);
    }
    for (int i = S - 8; i < S; ++i) {
        set_func(i, 8, false);
        set_func(8, i, false);
    }
    set_func(8, S - 8, true); // Dark module

    // Place data + ECC bits in standard upward/downward zigzag columns
    size_t bit_idx = 0;
    size_t total_bits = codewords.size() * 8;
    for (int right = S - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < S; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int y = upward ? (S - 1 - vert) : vert;
                size_t idx = static_cast<size_t>(y * S + x);
                if (!is_func[idx]) {
                    bool dark = false;
                    if (bit_idx < total_bits) {
                        dark = ((codewords[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1) != 0;
                        ++bit_idx;
                    }
                    // Apply Mask 0: (x + y) % 2 == 0
                    if (((x + y) % 2) == 0) dark = !dark;
                    qr.modules[idx] = dark ? 1 : 0;
                }
            }
        }
    }

    // Write format bits for ECC L, Mask 0
    uint16_t fmt = compute_qr_format_bits(0);
    for (int i = 0; i <= 5; ++i) set_func(8, i, ((fmt >> i) & 1) != 0);
    set_func(8, 7, ((fmt >> 6) & 1) != 0);
    set_func(8, 8, ((fmt >> 7) & 1) != 0);
    set_func(7, 8, ((fmt >> 8) & 1) != 0);
    for (int i = 9; i < 15; ++i) set_func(14 - i, 8, ((fmt >> i) & 1) != 0);

    for (int i = 0; i < 8; ++i) set_func(S - 1 - i, 8, ((fmt >> i) & 1) != 0);
    for (int i = 8; i < 15; ++i) set_func(8, S - 15 + i, ((fmt >> i) & 1) != 0);
    set_func(8, S - 8, true);

    return qr;
}

// =============================================================================
// LAN IP Detection & Lightweight Winsock2 HTTP Server
// =============================================================================
std::string detect_lan_ipv4() {
    ULONG buf_len = 16384;
    std::vector<uint8_t> buf(buf_len);
    auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                             nullptr, addrs, &buf_len) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_len);
        addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    }
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                             nullptr, addrs, &buf_len) != NO_ERROR) {
        return "127.0.0.1";
    }

    std::string best_private;
    std::string fallback;

    for (auto* a = addrs; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
        for (auto* ua = a->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            char ip[INET_ADDRSTRLEN]{};
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
            std::string s(ip);
            if (s.rfind("169.254.", 0) == 0 || s == "127.0.0.1") continue;
            if (s.rfind("192.168.", 0) == 0 || s.rfind("10.", 0) == 0 || s.rfind("172.", 0) == 0) {
                if (best_private.empty() || a->IfType == IF_TYPE_IEEE80211 || a->IfType == IF_TYPE_ETHERNET_CSMACD) {
                    best_private = s;
                }
            } else if (fallback.empty()) {
                fallback = s;
            }
        }
    }
    if (!best_private.empty()) return best_private;
    if (!fallback.empty()) return fallback;
    return "127.0.0.1";
}

std::string generate_session_token() {
    static const char* kChars = "abcdefghjkmnpqrstuvwxyz23456789";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dist(0, strlen(kChars) - 1);
    std::string tok;
    for (int i = 0; i < 8; ++i) tok.push_back(kChars[dist(gen)]);
    return tok;
}

std::string build_mobile_capture_html(const std::string& token, const std::string& flash_msg) {
    std::ostringstream h;
    h << "<!DOCTYPE html><html><head><meta charset='utf-8'>"
      << "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      << "<title>DocVault Phone Scanner</title>"
      << "<style>"
      << "body{font-family:-apple-system,Segoe UI,Roboto,sans-serif;background:#0f172a;color:#f8fafc;margin:0;padding:20px;}"
      << ".card{max-width:460px;margin:0 auto;background:#1e293b;border-radius:16px;padding:22px;box-shadow:0 10px 30px rgba(0,0,0,.35);}"
      << "h2{margin:0 0 8px;font-size:22px;} p{color:#94a3b8;font-size:14px;margin:0 0 18px;}"
      << "label{display:block;font-size:13px;color:#cbd5e1;margin:12px 0 6px;font-weight:600;}"
      << "input[type=text],input[type=file]{width:100%;box-sizing:border-box;padding:12px;border-radius:10px;border:1px solid #334155;background:#0f172a;color:#f8fafc;font-size:16px;}"
      << "button{width:100%;margin-top:18px;padding:14px;border:0;border-radius:12px;background:#2563eb;color:#fff;font-size:17px;font-weight:700;cursor:pointer;}"
      << "button:active{background:#1d4ed8;} .ok{background:#14532d;border:1px solid #22c55e;color:#dcfce7;padding:12px;border-radius:10px;margin-bottom:14px;font-size:14px;}"
      << "</style></head><body><div class='card'>"
      << "<h2>DocVault Phone Scanner</h2>"
      << "<p>Snap one or more invoice/receipt pages and send directly to your PC as a PDF.</p>";
    if (!flash_msg.empty()) {
        h << "<div class='ok'>" << flash_msg << "</div>";
    }
    h << "<form method='POST' action='/upload/" << token << "' enctype='multipart/form-data'>"
      << "<label>1. Take Photo(s) or Pick Images</label>"
      << "<input type='file' name='photos' accept='image/*' capture='environment' multiple required>"
      << "<label>2. Optional File Name (without .pdf)</label>"
      << "<input type='text' name='docname' placeholder='e.g. Plaisio_Receipt_2026'>"
      << "<label style='display:flex;align-items:center;gap:8px;margin-top:14px;font-weight:500;cursor:pointer;'>"
      << "<input type='checkbox' name='enhance' value='1' checked style='width:18px;height:18px;'>"
      << "Auto-crop, straighten &amp; clean shadows</label>"
      << "<button type='submit'>Send PDF to DocVault</button>"
      << "</form></div></body></html>";
    return h.str();
}

void send_http_response(SOCKET s, const char* status, const char* content_type, const std::string& body) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n";
    std::string h = hdr.str();
    send(s, h.data(), static_cast<int>(h.size()), 0);
    size_t sent = 0;
    while (sent < body.size()) {
        int n = send(s, body.data() + sent, static_cast<int>((std::min<size_t>)(body.size() - sent, 65536)), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void parse_multipart_upload(
    const std::string& body,
    const std::string& boundary,
    std::string& out_docname,
    bool& out_enhance,
    std::vector<std::vector<uint8_t>>& out_images) {

    out_enhance = false;
    std::string delim = "--" + boundary;
    size_t pos = body.find(delim);
    while (pos != std::string::npos) {
        pos += delim.size();
        if (pos + 2 <= body.size() && body.compare(pos, 2, "--") == 0) break;
        if (pos + 2 <= body.size() && body.compare(pos, 2, "\r\n") == 0) pos += 2;

        size_t next = body.find(delim, pos);
        if (next == std::string::npos) break;

        size_t part_end = next;
        if (part_end >= 2 && body[part_end - 2] == '\r' && body[part_end - 1] == '\n') part_end -= 2;

        size_t hdr_end = body.find("\r\n\r\n", pos);
        if (hdr_end != std::string::npos && hdr_end < part_end) {
            std::string headers = body.substr(pos, hdr_end - pos);
            size_t data_start = hdr_end + 4;
            size_t data_len = part_end - data_start;

            if (headers.find("name=\"docname\"") != std::string::npos) {
                out_docname = trim(body.substr(data_start, data_len));
            } else if (headers.find("name=\"enhance\"") != std::string::npos) {
                out_enhance = (trim(body.substr(data_start, data_len)) == "1");
            } else if (headers.find("filename=") != std::string::npos && data_len > 64) {
                std::vector<uint8_t> blob(
                    reinterpret_cast<const uint8_t*>(body.data() + data_start),
                    reinterpret_cast<const uint8_t*>(body.data() + data_start + data_len));
                out_images.push_back(std::move(blob));
            }
        }
        pos = next;
    }
}

struct MobileDlgState {
    HFONT font = nullptr;
    std::string target_folder;
    std::string token;
    std::string url;
    QrMatrix qr;
    bool done = false;

    HWND hwnd = nullptr;
    HWND lbl_url = nullptr;
    HWND lbl_status = nullptr;
    HWND lst_received = nullptr;

    std::atomic<bool> stop_server{ false };
    SOCKET listen_sock = INVALID_SOCKET;
    std::thread server_thread;
    std::mutex files_mu;
    std::vector<std::string> received_pdfs;
};

void run_http_server(MobileDlgState* st) {
    while (!st->stop_server.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(st->listen_sock, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        int ready = select(0, &rfds, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        SOCKET cli = accept(st->listen_sock, nullptr, nullptr);
        if (cli == INVALID_SOCKET) continue;

        DWORD rcv_to = 15000;
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_to), sizeof(rcv_to));

        std::string req;
        char buf[8192];
        size_t header_end = std::string::npos;
        size_t content_length = 0;

        while (req.size() < 40 * 1024 * 1024) {
            int n = recv(cli, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
            if (header_end == std::string::npos) {
                header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    std::string hdrs = req.substr(0, header_end);
                    std::string lower = hdrs;
                    std::transform(lower.begin(), lower.end(), lower.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    size_t cl = lower.find("content-length:");
                    if (cl != std::string::npos) {
                        try { content_length = static_cast<size_t>(std::stoull(lower.substr(cl + 15))); } catch (...) {}
                    }
                    if (req.compare(0, 4, "GET ") == 0) break;
                }
            }
            if (header_end != std::string::npos && req.size() >= header_end + 4 + content_length) break;
        }

        if (header_end != std::string::npos) {
            std::string hdrs = req.substr(0, header_end);
            std::string body = req.substr(header_end + 4);

            if (hdrs.compare(0, 4, "GET ") == 0) {
                send_http_response(cli, "200 OK", "text/html; charset=utf-8",
                                   build_mobile_capture_html(st->token, ""));
            } else if (hdrs.compare(0, 5, "POST ") == 0 && hdrs.find("/upload/" + st->token) != std::string::npos) {
                // Extract multipart boundary
                std::string boundary;
                size_t bpos = hdrs.find("boundary=");
                if (bpos != std::string::npos) {
                    size_t bend = hdrs.find_first_of("\r\n;", bpos + 9);
                    boundary = trim(hdrs.substr(bpos + 9, bend == std::string::npos ? std::string::npos : bend - (bpos + 9)));
                    if (boundary.size() >= 2 && boundary.front() == '"' && boundary.back() == '"') {
                        boundary = boundary.substr(1, boundary.size() - 2);
                    }
                }

                std::string docname;
                bool enhance_scan = true;
                std::vector<std::vector<uint8_t>> imgs;
                if (!boundary.empty()) {
                    parse_multipart_upload(body, boundary, docname, enhance_scan, imgs);
                }

                if (imgs.empty()) {
                    send_http_response(cli, "200 OK", "text/html; charset=utf-8",
                                       build_mobile_capture_html(st->token, "No image received — please try again."));
                } else {
                    // Build safe output PDF filename in target_folder
                    std::wstring stem;
                    if (!docname.empty()) {
                        std::wstring w = utf8_to_wide(docname);
                        const std::wstring bad = L"<>:\"/\\|?*";
                        for (wchar_t c : w) {
                            if (c >= 0x20 && bad.find(c) == std::wstring::npos) stem.push_back(c);
                        }
                    }
                    if (stem.empty()) {
                        SYSTEMTIME now{};
                        GetLocalTime(&now);
                        wchar_t ts[64];
                        swprintf_s(ts, L"PhoneScan_%04u-%02u-%02u_%02u%02u%02u",
                                   now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
                        stem = ts;
                    }
                    fs::path dir(utf8_to_wide(st->target_folder));
                    fs::path out_p = dir / (stem + L".pdf");
                    int suffix = 1;
                    std::error_code ec;
                    while (fs::exists(out_p, ec)) {
                        out_p = dir / (stem + L"_" + std::to_wstring(++suffix) + L".pdf");
                    }

                    std::string err;
                    int cropped_pages = 0;
                    if (images_to_pdf(imgs, out_p.wstring(), err, enhance_scan, &cropped_pages)) {
                        std::string saved_utf8 = wide_to_utf8(out_p.wstring());
                        std::string fname = wide_to_utf8(out_p.filename().wstring());
                        {
                            std::lock_guard<std::mutex> lk(st->files_mu);
                            st->received_pdfs.push_back(saved_utf8);
                        }
                        if (st->hwnd) {
                            PostMessageW(st->hwnd, WM_MOBILE_RECEIVED, 0,
                                         reinterpret_cast<LPARAM>(new std::string(fname)));
                        }
                        std::string msg = "Sent " + std::to_string(imgs.size()) + " page(s)";
                        if (enhance_scan) {
                            msg += cropped_pages > 0
                                ? (" (auto-cropped " + std::to_string(cropped_pages) + " & cleaned shadows)")
                                : " (shadows cleaned)";
                        }
                        msg += " -> Saved as " + fname;
                        send_http_response(cli, "200 OK", "text/html; charset=utf-8",
                                           build_mobile_capture_html(st->token, msg));
                    } else {
                        send_http_response(cli, "200 OK", "text/html; charset=utf-8",
                                           build_mobile_capture_html(st->token, "Error creating PDF: " + err));
                    }
                }
            } else {
                send_http_response(cli, "404 Not Found", "text/plain", "Not Found");
            }
        }
        closesocket(cli);
    }
}

LRESULT CALLBACK mobile_dlg_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<MobileDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<MobileDlgState*>(cs->lpCreateParams);
            st->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                            int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            make(L"STATIC", L"1. Connect phone to the same Wi-Fi and scan this QR code:", 0, 0, 18, 14, 460, 20, 0);
            st->lbl_url = make(L"EDIT", utf8_to_wide(st->url).c_str(), ES_READONLY | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, 18, 258, 236, 24, 0);
            make(L"STATIC", (L"Saving to: " + utf8_to_wide(st->target_folder)).c_str(), SS_PATHELLIPSIS, 0, 18, 290, 460, 20, 0);

            make(L"STATIC", L"Received Scans:", 0, 0, 272, 42, 206, 20, 0);
            st->lst_received = make(L"LISTBOX", L"", LBS_NOINTEGRALHEIGHT | WS_VSCROLL, WS_EX_CLIENTEDGE, 272, 64, 206, 218, 0);

            st->lbl_status = make(L"STATIC", L"Waiting for phone uploads... (Close when done to index)", 0, 0, 18, 318, 360, 22, 0);
            make(L"BUTTON", L"Done & Index", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 382, 314, 96, 28, IDOK);
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (st && st->qr.size > 0) {
                const int box_x = 18;
                const int box_y = 42;
                const int quiet = 2;
                const int total_mods = st->qr.size + quiet * 2;
                const int cell = 210 / total_mods;
                const int draw_size = total_mods * cell;

                RECT bg{ box_x, box_y, box_x + draw_size, box_y + draw_size };
                HBRUSH white_br = CreateSolidBrush(RGB(255, 255, 255));
                HBRUSH black_br = CreateSolidBrush(RGB(15, 23, 42));
                FillRect(hdc, &bg, white_br);

                for (int y = 0; y < st->qr.size; ++y) {
                    for (int x = 0; x < st->qr.size; ++x) {
                        if (st->qr.at(x, y)) {
                            RECT r{
                                box_x + (x + quiet) * cell,
                                box_y + (y + quiet) * cell,
                                box_x + (x + quiet + 1) * cell,
                                box_y + (y + quiet + 1) * cell
                            };
                            FillRect(hdc, &r, black_br);
                        }
                    }
                }
                DeleteObject(white_br);
                DeleteObject(black_br);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_MOBILE_RECEIVED: {
            auto* fname = reinterpret_cast<std::string*>(lParam);
            if (st && fname) {
                std::wstring w = utf8_to_wide(*fname);
                SendMessageW(st->lst_received, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
                std::wstring status_txt = L"Received: " + w;
                SetWindowTextW(st->lbl_status, status_txt.c_str());
                delete fname;
            }
            return 0;
        }

        case WM_COMMAND:
            if (LOWORD(wParam) == IDOK && HIWORD(wParam) == BN_CLICKED) {
                if (st) st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;

        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

std::vector<std::string> show_mobile_scanner_dialog(
    HWND parent,
    HINSTANCE hInstance,
    HFONT ui_font,
    const std::string& target_folder) {

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        MessageBoxW(parent, L"Failed to initialize Windows networking (Winsock2).", L"Phone Scanner", MB_OK | MB_ICONERROR);
        return {};
    }

    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        WSACleanup();
        MessageBoxW(parent, L"Failed to create local HTTP socket.", L"Phone Scanner", MB_OK | MB_ICONERROR);
        return {};
    }

    int bound_port = 0;
    for (int port = 8765; port <= 8785; ++port) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(static_cast<u_short>(port));
        if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(srv, 8) == 0) {
            bound_port = port;
            break;
        }
    }

    if (bound_port == 0) {
        closesocket(srv);
        WSACleanup();
        MessageBoxW(parent, L"Could not bind a local Wi-Fi port (8765-8785).", L"Phone Scanner", MB_OK | MB_ICONERROR);
        return {};
    }

    static bool registered = false;
    const wchar_t* kCls = L"DocVaultMobileScannerDlgClass";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = mobile_dlg_proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        registered = true;
    }

    MobileDlgState st;
    st.font = ui_font;
    st.target_folder = target_folder;
    st.token = generate_session_token();
    st.url = "http://" + detect_lan_ipv4() + ":" + std::to_string(bound_port) + "/s/" + st.token;
    st.qr = encode_qr_code(st.url);
    st.listen_sock = srv;
    st.server_thread = std::thread(run_http_server, &st);

    RECT pr{};
    GetWindowRect(parent, &pr);
    const int dlg_w = 512;
    const int dlg_h = 398;
    int x = pr.left + ((pr.right - pr.left) - dlg_w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - dlg_h) / 2;
    if (x < 20) x = 20;
    if (y < 20) y = 20;

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kCls,
        L"DocVault — Phone Scanner (Wi-Fi QR)",
        WS_CAPTION | WS_SYSMENU | WS_POPUP | WS_VISIBLE,
        x, y, dlg_w, dlg_h,
        parent, nullptr, hInstance, &st);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(hDlg, WM_CLOSE, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    st.stop_server.store(true);
    closesocket(srv);
    if (st.server_thread.joinable()) st.server_thread.join();
    WSACleanup();

    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);

    return st.received_pdfs;
}

} // namespace docvault

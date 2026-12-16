#include "pdf_enhance.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <unordered_map>

namespace docvault {

namespace {

constexpr double kPi = 3.14159265358979323846;

inline double deg_to_rad(double d) { return d * (kPi / 180.0); }
inline double rad_to_deg(double r) { return r * (180.0 / kPi); }

inline double rem_euclid(double a, double b) {
    double r = std::fmod(a, b);
    return r < 0.0 ? r + b : r;
}

inline int rem_euclid_int(int a, int b) {
    int r = a % b;
    return r < 0 ? r + b : r;
}

inline uint8_t clamp_u8(double v) {
    if (!std::isfinite(v) || v <= 0.0) return 0;
    if (v >= 255.0) return 255;
    return static_cast<uint8_t>(std::lround(v));
}

inline uint8_t bgr_luma(uint8_t b, uint8_t g, uint8_t r) {
    return static_cast<uint8_t>((static_cast<uint32_t>(r) * 299u +
                                 static_cast<uint32_t>(g) * 587u +
                                 static_cast<uint32_t>(b) * 114u) / 1000u);
}

// =============================================================================
// Perspective Homography & Convex Quad Ordering (adapted from perspective.rs)
// =============================================================================
struct Homography {
    std::array<double, 9> h{};

    std::optional<Point2D> apply(Point2D p) const {
        double w = h[6] * p.x + h[7] * p.y + h[8];
        if (!std::isfinite(w) || std::abs(w) < 1e-12) return std::nullopt;
        double u = (h[0] * p.x + h[1] * p.y + h[2]) / w;
        double v = (h[3] * p.x + h[4] * p.y + h[5]) / w;
        if (!std::isfinite(u) || !std::isfinite(v)) return std::nullopt;
        return Point2D{ u, v };
    }

    static std::optional<std::array<double, 8>> solve8(std::array<std::array<double, 9>, 8> m) {
        for (int col = 0; col < 8; ++col) {
            int pivot = col;
            double best = std::abs(m[col][col]);
            for (int r = col + 1; r < 8; ++r) {
                double a = std::abs(m[r][col]);
                if (a > best) {
                    best = a;
                    pivot = r;
                }
            }
            if (best < 1e-12) return std::nullopt;
            if (pivot != col) std::swap(m[col], m[pivot]);
            auto p = m[col];
            for (int r = 0; r < 8; ++r) {
                if (r == col) continue;
                double f = m[r][col] / p[col];
                if (f != 0.0) {
                    for (int c = 0; c < 9; ++c) m[r][c] -= f * p[c];
                }
            }
        }
        std::array<double, 8> out{};
        for (int i = 0; i < 8; ++i) {
            out[i] = m[i][8] / m[i][i];
            if (!std::isfinite(out[i])) return std::nullopt;
        }
        return out;
    }

    static std::optional<Homography> from_points(
        const std::array<Point2D, 4>& from,
        const std::array<Point2D, 4>& to) {
        for (int i = 0; i < 4; ++i) {
            if (!std::isfinite(from[i].x) || !std::isfinite(from[i].y) ||
                !std::isfinite(to[i].x) || !std::isfinite(to[i].y)) {
                return std::nullopt;
            }
        }
        std::array<std::array<double, 9>, 8> m{};
        for (int i = 0; i < 4; ++i) {
            double x = from[i].x, y = from[i].y;
            double u = to[i].x, v = to[i].y;
            m[2 * i] = { x, y, 1.0, 0.0, 0.0, 0.0, -u * x, -u * y, u };
            m[2 * i + 1] = { 0.0, 0.0, 0.0, x, y, 1.0, -v * x, -v * y, v };
        }
        auto sol = solve8(m);
        if (!sol) return std::nullopt;
        Homography out;
        out.h = { (*sol)[0], (*sol)[1], (*sol)[2], (*sol)[3], (*sol)[4], (*sol)[5], (*sol)[6], (*sol)[7], 1.0 };
        for (int i = 0; i < 4; ++i) {
            auto r = out.apply(from[i]);
            if (!r) return std::nullopt;
            double scale = 1.0 + (std::max)(std::abs(to[i].x), std::abs(to[i].y));
            if (std::abs(r->x - to[i].x) > 1e-6 * scale || std::abs(r->y - to[i].y) > 1e-6 * scale) {
                return std::nullopt;
            }
        }
        return out;
    }
};

std::optional<std::array<Point2D, 4>> order_quad(const std::array<Point2D, 4>& pts) {
    for (const auto& p : pts) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y)) return std::nullopt;
    }
    double min_x = pts[0].x, max_x = pts[0].x;
    double min_y = pts[0].y, max_y = pts[0].y;
    for (int i = 1; i < 4; ++i) {
        min_x = (std::min)(min_x, pts[i].x);
        max_x = (std::max)(max_x, pts[i].x);
        min_y = (std::min)(min_y, pts[i].y);
        max_y = (std::max)(max_y, pts[i].y);
    }
    double span = max_x - min_x;
    double rise = max_y - min_y;
    double size = (std::max)(span, rise);
    if (span <= 0.0 || rise <= 0.0 || !std::isfinite(size)) return std::nullopt;

    auto norm = [&](Point2D p) -> Point2D {
        return { (p.x - min_x) / size, (p.y - min_y) / size };
    };
    double cx = 0.0, cy = 0.0;
    for (const auto& p : pts) {
        Point2D np = norm(p);
        cx += np.x;
        cy += np.y;
    }
    cx *= 0.25;
    cy *= 0.25;

    std::array<Point2D, 4> q = pts;
    std::sort(q.begin(), q.end(), [&](Point2D a, Point2D b) {
        Point2D na = norm(a), nb = norm(b);
        return std::atan2(na.y - cy, na.x - cx) < std::atan2(nb.y - cy, nb.x - cx);
    });

    auto score = [&](int i) -> double {
        Point2D tl = q[i];
        Point2D tr = q[(i + 1) % 4];
        Point2D bl = q[(i + 3) % 4];
        return ((tl.x - min_x) + (bl.x - min_x)) / span + ((tl.y - min_y) + (tr.y - min_y)) / rise;
    };
    int best_i = 0;
    double best_s = score(0);
    for (int i = 1; i < 4; ++i) {
        double s = score(i);
        if (s < best_s) {
            best_s = s;
            best_i = i;
        }
    }
    std::rotate(q.begin(), q.begin() + best_i, q.end());

    std::array<Point2D, 4> nq{};
    for (int i = 0; i < 4; ++i) nq[i] = norm(q[i]);
    auto cross = [](Point2D o, Point2D a, Point2D b) {
        return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
    };
    double area = 0.0;
    for (int i = 0; i < 4; ++i) {
        double t = cross(nq[i], nq[(i + 1) % 4], nq[(i + 2) % 4]);
        if (t <= 1e-9) return std::nullopt;
        area += t;
    }
    area *= 0.5;
    if (area <= 1e-6) return std::nullopt;
    return q;
}

// =============================================================================
// Document Corner Detection (adapted from camera_edges.rs)
// =============================================================================
struct GreyF {
    int w = 0;
    int h = 0;
    std::vector<float> v;

    float at(int x, int y) const {
        x = (std::clamp)(x, 0, w - 1);
        y = (std::clamp)(y, 0, h - 1);
        return v[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
    }
};

struct EdgePx {
    bool valid = false;
    float mag = 0.0f;
    float dir = 0.0f;
};

struct HoughLine {
    double theta = 0.0;
    double rho = 0.0;
};

GreyF shrink_bgr_to_grey(const ImageBgr& img, int work_max) {
    int max_side = (std::max)(img.width, img.height);
    int step = (std::max)(1, (max_side + work_max - 1) / work_max);
    int sw = (img.width + step - 1) / step;
    int sh = (img.height + step - 1) / step;
    GreyF out;
    out.w = sw;
    out.h = sh;
    out.v.resize(static_cast<size_t>(sw) * static_cast<size_t>(sh), 255.0f);
    for (int sy = 0; sy < sh; ++sy) {
        int y0 = sy * step;
        int y1 = (std::min)(y0 + step, img.height);
        for (int sx = 0; sx < sw; ++sx) {
            int x0 = sx * step;
            int x1 = (std::min)(x0 + step, img.width);
            float sum = 0.0f;
            float n = 0.0f;
            for (int y = y0; y < y1; ++y) {
                const uint8_t* row = img.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(img.stride);
                for (int x = x0; x < x1; ++x) {
                    const uint8_t* p = row + static_cast<size_t>(x) * 3;
                    sum += 0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2];
                    n += 1.0f;
                }
            }
            out.v[static_cast<size_t>(sy) * static_cast<size_t>(sw) + static_cast<size_t>(sx)] =
                n > 0.0f ? (sum / n) : 255.0f;
        }
    }
    return out;
}

GreyF blur_3x3(const GreyF& g) {
    GreyF out;
    out.w = g.w;
    out.h = g.h;
    out.v.resize(g.v.size());
    constexpr float kW[3] = { 1.0f, 2.0f, 1.0f };
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            float s = 0.0f;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    s += kW[dy + 1] * kW[dx + 1] * g.at(x + dx, y + dy);
                }
            }
            out.v[static_cast<size_t>(y) * static_cast<size_t>(g.w) + static_cast<size_t>(x)] = s / 16.0f;
        }
    }
    return out;
}

std::vector<EdgePx> sobel_nms_edges(const GreyF& g) {
    size_t total = static_cast<size_t>(g.w) * static_cast<size_t>(g.h);
    std::vector<EdgePx> grad(total);
    std::vector<float> mags;
    mags.reserve(total);
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            float gx = (g.at(x + 1, y - 1) + 2.0f * g.at(x + 1, y) + g.at(x + 1, y + 1)) -
                       (g.at(x - 1, y - 1) + 2.0f * g.at(x - 1, y) + g.at(x - 1, y + 1));
            float gy = (g.at(x - 1, y + 1) + 2.0f * g.at(x, y + 1) + g.at(x + 1, y + 1)) -
                       (g.at(x - 1, y - 1) + 2.0f * g.at(x, y - 1) + g.at(x + 1, y - 1));
            float m = std::hypot(gx, gy);
            float d = std::atan2(gy, gx);
            grad[static_cast<size_t>(y) * static_cast<size_t>(g.w) + static_cast<size_t>(x)] = { true, m, d };
            if (std::isfinite(m)) mags.push_back(m);
        }
    }
    float p98 = 0.0f;
    if (!mags.empty()) {
        size_t idx = (mags.size() * 98) / 100;
        if (idx >= mags.size()) idx = mags.size() - 1;
        std::nth_element(mags.begin(), mags.begin() + static_cast<ptrdiff_t>(idx), mags.end());
        p98 = mags[idx];
    }
    float threshold = (std::max)(0.25f * p98, 24.0f);
    auto mag_at = [&](int x, int y) -> float {
        if (x < 0 || y < 0 || x >= g.w || y >= g.h) return 0.0f;
        return grad[static_cast<size_t>(y) * static_cast<size_t>(g.w) + static_cast<size_t>(x)].mag;
    };

    std::vector<EdgePx> out(total);
    for (int y = 2; y < g.h - 2; ++y) {
        for (int x = 2; x < g.w - 2; ++x) {
            size_t idx = static_cast<size_t>(y) * static_cast<size_t>(g.w) + static_cast<size_t>(x);
            const auto& e = grad[idx];
            if (e.mag < threshold) continue;
            int dx = static_cast<int>(std::lround(std::cos(e.dir)));
            int dy = static_cast<int>(std::lround(std::sin(e.dir)));
            if (e.mag >= mag_at(x + dx, y + dy) && e.mag >= mag_at(x - dx, y - dy)) {
                out[idx] = e;
            }
        }
    }
    return out;
}

std::vector<HoughLine> hough_lines(const std::vector<EdgePx>& edges, int w, int h) {
    constexpr int kSteps = 180;
    constexpr int kMaxLines = 24;
    int diag = static_cast<int>(std::ceil(std::hypot(static_cast<double>(w), static_cast<double>(h))));
    int rows = 2 * diag + 1;
    std::vector<float> acc(static_cast<size_t>(kSteps) * static_cast<size_t>(rows), 0.0f);

    std::array<std::pair<double, double>, kSteps> trig{};
    for (int t = 0; t < kSteps; ++t) {
        double a = deg_to_rad(static_cast<double>(t));
        trig[t] = { std::cos(a), std::sin(a) };
    }

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const auto& e = edges[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
            if (!e.valid) continue;
            int normal = static_cast<int>(std::lround(rem_euclid(rad_to_deg(static_cast<double>(e.dir)), 180.0)));
            for (int t = normal - 6; t <= normal + 6; ++t) {
                int tt = rem_euclid_int(t, kSteps);
                double c = trig[tt].first;
                double s = trig[tt].second;
                int r = static_cast<int>(std::lround(x * c + y * s)) + diag;
                if (r >= 0 && r < rows) {
                    acc[static_cast<size_t>(tt) * static_cast<size_t>(rows) + static_cast<size_t>(r)] += e.mag;
                }
            }
        }
    }

    float first = 0.0f;
    for (float v : acc) if (v > first) first = v;

    std::vector<HoughLine> lines;
    while (static_cast<int>(lines.size()) < kMaxLines && first > 0.0f) {
        size_t best_idx = 0;
        float best_v = -1.0f;
        for (size_t i = 0; i < acc.size(); ++i) {
            if (acc[i] > best_v) {
                best_v = acc[i];
                best_idx = i;
            }
        }
        if (best_v <= 0.0f || best_v < 0.08f * first) break;
        int t = static_cast<int>(best_idx / static_cast<size_t>(rows));
        int r = static_cast<int>(best_idx % static_cast<size_t>(rows));
        lines.push_back({ deg_to_rad(static_cast<double>(t)), static_cast<double>(r - diag) });

        for (int dt = -6; dt <= 6; ++dt) {
            int tt = t + dt;
            bool flip = false;
            if (tt < 0) { tt += kSteps; flip = true; }
            else if (tt >= kSteps) { tt -= kSteps; flip = true; }
            int rr = flip ? (2 * diag - r) : r;
            for (int dr = -6; dr <= 6; ++dr) {
                int q = rr + dr;
                if (q >= 0 && q < rows) {
                    acc[static_cast<size_t>(tt) * static_cast<size_t>(rows) + static_cast<size_t>(q)] = 0.0f;
                }
            }
        }
    }
    return lines;
}

std::optional<Point2D> intersect_lines(HoughLine a, HoughLine b) {
    double c1 = std::cos(a.theta), s1 = std::sin(a.theta);
    double c2 = std::cos(b.theta), s2 = std::sin(b.theta);
    double det = c1 * s2 - s1 * c2;
    if (std::abs(det) < 1e-6) return std::nullopt;
    Point2D p{ (a.rho * s2 - b.rho * s1) / det, (c1 * b.rho - c2 * a.rho) / det };
    if (!std::isfinite(p.x) || !std::isfinite(p.y)) return std::nullopt;
    return p;
}

double edge_support(Point2D a, Point2D b, const std::vector<EdgePx>& edges, int w, int h) {
    double len = std::hypot(b.x - a.x, b.y - a.y);
    if (len < 1.0) return 0.0;
    double ux = (b.x - a.x) / len;
    double uy = (b.y - a.y) / len;
    double normal = std::atan2(ux, -uy);
    int n = static_cast<int>((std::clamp)(len / 2.0, 8.0, 200.0));
    int hits = 0;
    for (int i = 0; i < n; ++i) {
        double t = 0.05 + 0.9 * (static_cast<double>(i) + 0.5) / static_cast<double>(n);
        double px = a.x + (b.x - a.x) * t;
        double py = a.y + (b.y - a.y) * t;
        bool hit = false;
        for (int o = -2; o <= 2 && !hit; ++o) {
            int x = static_cast<int>(std::lround(px - uy * o));
            int y = static_cast<int>(std::lround(py + ux * o));
            if (x < 0 || y < 0 || x >= w || y >= h) continue;
            const auto& e = edges[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
            if (!e.valid) continue;
            double d = rem_euclid(static_cast<double>(e.dir) - normal, kPi);
            if (!std::isnan(d) && !(d >= 0.35 && d <= kPi - 0.35)) {
                hit = true;
            }
        }
        if (hit) ++hits;
    }
    return static_cast<double>(hits) / static_cast<double>(n);
}

std::optional<std::array<Point2D, 4>> refine_quad(
    const std::array<Point2D, 4>& q,
    const std::vector<EdgePx>& edges,
    int w, int h) {
    std::array<std::pair<Point2D, Point2D>, 4> sides{};
    for (int k = 0; k < 4; ++k) {
        Point2D a = q[k];
        Point2D b = q[(k + 1) % 4];
        double len = std::hypot(b.x - a.x, b.y - a.y);
        if (len < 4.0) return std::nullopt;
        double ux = (b.x - a.x) / len;
        double uy = (b.y - a.y) / len;
        double normal = std::atan2(ux, -uy);
        std::vector<Point2D> pts;
        int x0 = (std::max)(0, static_cast<int>(std::floor((std::min)(a.x, b.x))) - 3);
        int x1 = (std::min)(w - 1, static_cast<int>(std::ceil((std::max)(a.x, b.x))) + 3);
        int y0 = (std::max)(0, static_cast<int>(std::floor((std::min)(a.y, b.y))) - 3);
        int y1 = (std::min)(h - 1, static_cast<int>(std::ceil((std::max)(a.y, b.y))) + 3);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const auto& e = edges[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
                if (!e.valid) continue;
                double d = rem_euclid(static_cast<double>(e.dir) - normal, kPi);
                if (d > 0.35 && d < kPi - 0.35) continue;
                double dx = static_cast<double>(x) - a.x;
                double dy = static_cast<double>(y) - a.y;
                double t = (dx * ux + dy * uy) / len;
                double off = -dx * uy + dy * ux;
                if (t >= 0.05 && t <= 0.95 && std::abs(off) <= 3.0) {
                    pts.push_back({ static_cast<double>(x), static_cast<double>(y) });
                }
            }
        }
        if (pts.size() < 10) return std::nullopt;
        double cx = 0.0, cy = 0.0;
        for (const auto& p : pts) { cx += p.x; cy += p.y; }
        cx /= static_cast<double>(pts.size());
        cy /= static_cast<double>(pts.size());
        double sxx = 0.0, sxy = 0.0, syy = 0.0;
        for (const auto& p : pts) {
            double dx = p.x - cx, dy = p.y - cy;
            sxx += dx * dx;
            sxy += dx * dy;
            syy += dy * dy;
        }
        double angle = 0.5 * std::atan2(2.0 * sxy, sxx - syy);
        sides[k] = { { cx, cy }, { std::cos(angle), std::sin(angle) } };
    }

    auto meet = [](std::pair<Point2D, Point2D> s1, std::pair<Point2D, Point2D> s2) -> std::optional<Point2D> {
        Point2D p = s1.first, u = s1.second;
        Point2D r = s2.first, v = s2.second;
        double det = u.x * v.y - u.y * v.x;
        if (std::abs(det) < 1e-6) return std::nullopt;
        double t = ((r.x - p.x) * v.y - (r.y - p.y) * v.x) / det;
        Point2D out{ p.x + t * u.x, p.y + t * u.y };
        if (!std::isfinite(out.x) || !std::isfinite(out.y)) return std::nullopt;
        return out;
    };

    std::array<Point2D, 4> refined{};
    for (int k = 0; k < 4; ++k) {
        auto c = meet(sides[(k + 3) % 4], sides[k]);
        if (!c) return std::nullopt;
        refined[k] = *c;
        if (std::hypot(refined[k].x - q[k].x, refined[k].y - q[k].y) > 6.0) return std::nullopt;
    }
    return order_quad(refined);
}

// =============================================================================
// Scan Cleanup / Illumination Estimation (adapted from camera_clean.rs)
// =============================================================================
void even_edges_rgb(std::vector<uint8_t>& px, int n, int w, int h) {
    constexpr float kEdgeBand = 0.2f;
    constexpr float kMaxEdgeGain = 3.0f;

    for (int pass = 0; pass < 2; ++pass) {
        bool vertical = (pass == 0);
        int lines = vertical ? w : h;
        int along = vertical ? h : w;
        int band = (std::min)(lines / 2, static_cast<int>(static_cast<float>(lines) * kEdgeBand));
        if (band <= 0) continue;

        int reach = (std::min)(lines, band + 3);
        auto at = [&](int line, int i) -> size_t {
            return vertical
                ? (static_cast<size_t>(i) * static_cast<size_t>(w) + static_cast<size_t>(line))
                : (static_cast<size_t>(line) * static_cast<size_t>(w) + static_cast<size_t>(i));
        };
        auto is_measured = [&](int line) { return line < reach || line >= lines - reach; };

        std::vector<bool> has_lvl(static_cast<size_t>(lines), false);
        std::vector<std::array<float, 3>> lvl(static_cast<size_t>(lines), { 1.0f, 1.0f, 1.0f });
        std::array<std::array<uint32_t, 256>, 3> hist{};

        for (int line = 0; line < lines; ++line) {
            if (!is_measured(line)) continue;
            for (int c = 0; c < n; ++c) hist[c].fill(0);
            for (int i = 0; i < along; ++i) {
                size_t p = at(line, i) * static_cast<size_t>(n);
                for (int c = 0; c < n; ++c) ++hist[c][px[p + c]];
            }
            uint32_t want = static_cast<uint32_t>(static_cast<float>(along) * 0.9f);
            has_lvl[line] = true;
            for (int c = 0; c < n; ++c) {
                uint32_t seen = 0;
                int found = 255;
                for (int v = 0; v < 256; ++v) {
                    seen += hist[c][v];
                    if (seen > want) { found = v; break; }
                }
                lvl[line][c] = static_cast<float>(found) / 255.0f;
            }
        }

        std::vector<bool> has_sm(static_cast<size_t>(lines), false);
        std::vector<std::array<float, 3>> smooth(static_cast<size_t>(lines), { 1.0f, 1.0f, 1.0f });
        for (int line = 0; line < lines; ++line) {
            if (!has_lvl[line]) continue;
            int r = (std::min)({ line, lines - 1 - line, 2 });
            has_sm[line] = true;
            for (int c = 0; c < n; ++c) {
                float near[5];
                int cnt = 0;
                for (int l = line - r; l <= line + r; ++l) {
                    if (has_lvl[l]) near[cnt++] = lvl[l][c];
                }
                std::sort(near, near + cnt);
                smooth[line][c] = cnt > 0 ? near[cnt / 2] : 1.0f;
            }
        }

        int bands[2][4] = {
            { 0, band, 0, reach },
            { lines - band, lines, (std::max)(0, lines - reach), lines }
        };
        for (int bidx = 0; bidx < 2; ++bidx) {
            int s0 = bands[bidx][0], s1 = bands[bidx][1];
            int m0 = bands[bidx][2], m1 = bands[bidx][3];
            std::array<float, 3> paper{ 0.0f, 0.0f, 0.0f };
            for (int l = m0; l < m1; ++l) {
                if (!has_sm[l]) continue;
                for (int c = 0; c < n; ++c) paper[c] = (std::max)(paper[c], smooth[l][c]);
            }
            for (int line = s0; line < s1; ++line) {
                if (!has_sm[line]) continue;
                std::array<float, 3> gain{ 1.0f, 1.0f, 1.0f };
                bool any_gain = false;
                for (int c = 0; c < n; ++c) {
                    float g = paper[c] / (std::max)(smooth[line][c], 1e-3f);
                    if (g >= 1.0f && g <= kMaxEdgeGain) {
                        gain[c] = g;
                        if (g != 1.0f) any_gain = true;
                    }
                }
                if (!any_gain) continue;
                for (int i = 0; i < along; ++i) {
                    size_t p = at(line, i) * static_cast<size_t>(n);
                    for (int c = 0; c < n; ++c) {
                        px[p + c] = clamp_u8(static_cast<double>(px[p + c]) * gain[c]);
                    }
                }
            }
        }
    }
}

void despeckle_buf(std::vector<uint8_t>& px, int n, int w, int h) {
    size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint8_t> dark(total, 0);
    for (size_t i = 0; i < total; ++i) {
        uint8_t l = (n == 3) ? bgr_luma(px[i * 3 + 0], px[i * 3 + 1], px[i * 3 + 2]) : px[i];
        dark[i] = (l < 128) ? 1 : 0;
    }
    auto is_dark = [&](int x, int y) -> int {
        if (x < 0 || y < 0 || x >= w || y >= h) return 0;
        return dark[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
    };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t i = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
            if (!dark[i]) continue;
            int neigh = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    neigh += is_dark(x + dx, y + dy);
                }
            }
            if (neigh <= 1) {
                for (int c = 0; c < n; ++c) px[i * static_cast<size_t>(n) + c] = 255;
            }
        }
    }
}

std::vector<uint8_t> even_out_buf(const std::vector<uint8_t>& px, int n, int w, int h, int level) {
    int block = (std::clamp)((std::min)(w, h) / 16, 8, 128);
    int cols = (w + block - 1) / block;
    int rows = (h + block - 1) / block;
    std::vector<std::array<float, 3>> cells(static_cast<size_t>(cols) * static_cast<size_t>(rows), { 1.0f, 1.0f, 1.0f });
    std::array<std::array<uint32_t, 256>, 3> hist{};

    for (int by = 0; by < rows; ++by) {
        int y0 = by * block;
        int y1 = (std::min)(y0 + block, h);
        for (int bx = 0; bx < cols; ++bx) {
            int x0 = bx * block;
            int x1 = (std::min)(x0 + block, w);
            for (int c = 0; c < n; ++c) hist[c].fill(0);
            uint32_t count = 0;
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    size_t p = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * static_cast<size_t>(n);
                    for (int c = 0; c < n; ++c) ++hist[c][px[p + c]];
                    ++count;
                }
            }
            uint32_t want = static_cast<uint32_t>(static_cast<float>(count) * 0.9f);
            auto& cell = cells[static_cast<size_t>(by) * static_cast<size_t>(cols) + static_cast<size_t>(bx)];
            for (int c = 0; c < n; ++c) {
                uint32_t seen = 0;
                int found = 255;
                for (int v = 0; v < 256; ++v) {
                    seen += hist[c][v];
                    if (seen > want) { found = v; break; }
                }
                cell[c] = static_cast<float>(found) / 255.0f;
            }
        }
    }

    auto get_cell = [&](const std::vector<std::array<float, 3>>& arr, int cx, int cy) -> std::array<float, 3> {
        cx = (std::clamp)(cx, 0, cols - 1);
        cy = (std::clamp)(cy, 0, rows - 1);
        return arr[static_cast<size_t>(cy) * static_cast<size_t>(cols) + static_cast<size_t>(cx)];
    };

    // Lift dark ink blocks using 75th percentile of 5x5 block neighborhood
    std::vector<std::array<float, 3>> lifted(cells.size(), { 1.0f, 1.0f, 1.0f });
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            auto own = get_cell(cells, x, y);
            auto& dst = lifted[static_cast<size_t>(y) * static_cast<size_t>(cols) + static_cast<size_t>(x)];
            for (int c = 0; c < n; ++c) {
                float around[25];
                int idx = 0;
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        around[idx++] = get_cell(cells, x + dx, y + dy)[c];
                    }
                }
                std::nth_element(around, around + 18, around + 25);
                dst[c] = (std::max)(own[c], around[18]);
            }
        }
    }

    cells.swap(lifted);
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<std::array<float, 3>> next(cells.size(), { 0.0f, 0.0f, 0.0f });
        for (int y = 0; y < rows; ++y) {
            for (int x = 0; x < cols; ++x) {
                std::array<float, 3> sum{ 0.0f, 0.0f, 0.0f };
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        auto v = get_cell(cells, x + dx, y + dy);
                        for (int c = 0; c < n; ++c) sum[c] += v[c] / 9.0f;
                    }
                }
                next[static_cast<size_t>(y) * static_cast<size_t>(cols) + static_cast<size_t>(x)] = sum;
            }
        }
        cells.swap(next);
    }

    float k = static_cast<float>(level) / 100.0f;
    float flatten = (std::min)(2.0f * k, 1.0f);
    float white = 1.0f - 0.12f * k;
    float black = 0.30f * k;
    float denom = (std::max)(white - black, 0.05f);
    float fblock = static_cast<float>(block);

    std::vector<uint8_t> out(px.size());
    for (int y = 0; y < h; ++y) {
        float fy = (static_cast<float>(y) + 0.5f) / fblock - 0.5f;
        int y0 = static_cast<int>(std::floor(fy));
        float ay = fy - static_cast<float>(y0);
        for (int x = 0; x < w; ++x) {
            float fx = (static_cast<float>(x) + 0.5f) / fblock - 0.5f;
            int x0 = static_cast<int>(std::floor(fx));
            float ax = fx - static_cast<float>(x0);
            auto a = get_cell(cells, x0, y0);
            auto b = get_cell(cells, x0 + 1, y0);
            auto c0 = get_cell(cells, x0, y0 + 1);
            auto d = get_cell(cells, x0 + 1, y0 + 1);
            size_t p = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * static_cast<size_t>(n);
            for (int ch = 0; ch < n; ++ch) {
                float top = a[ch] * (1.0f - ax) + b[ch] * ax;
                float bot = c0[ch] * (1.0f - ax) + d[ch] * ax;
                float bg = (std::max)(top * (1.0f - ay) + bot * ay, 0.05f);
                float v = static_cast<float>(px[p + ch]) / 255.0f;
                float even = (std::min)(v / bg, 1.0f);
                float flat = v + (even - v) * flatten;
                float stretched = (std::clamp)((flat - black) / denom, 0.0f, 1.0f);
                out[p + ch] = static_cast<uint8_t>(std::lround(stretched * 255.0f));
            }
        }
    }
    return out;
}

// =============================================================================
// OCR Preprocessing Helpers (adapted from ocr/src/preprocess.rs)
// =============================================================================
std::optional<double> estimate_skew_bgr(const ImageBgr& img) {
    if ((std::min)(img.width, img.height) < 64) return std::nullopt;
    int w = img.width;
    int h = img.height;
    std::vector<uint8_t> gray(static_cast<size_t>(w) * static_cast<size_t>(h));
    uint8_t lo = 255, hi = 0;
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(img.stride);
        for (int x = 0; x < w; ++x) {
            uint8_t g = bgr_luma(row[x * 3 + 0], row[x * 3 + 1], row[x * 3 + 2]);
            gray[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = g;
            if (g < lo) lo = g;
            if (g > hi) hi = g;
        }
    }
    if (hi <= lo + 8) return std::nullopt;
    uint32_t thresh = (static_cast<uint32_t>(lo) + static_cast<uint32_t>(hi)) / 2u;

    // Downsample step for very large pages so skew detection stays fast (< 25 ms)
    int step = (std::max)(1, (std::max)(w, h) / 1400);
    int sw = (w + step - 1) / step;
    int sh = (h + step - 1) / step;
    std::vector<std::pair<int, int>> ink_pts;
    ink_pts.reserve(static_cast<size_t>(sw) * static_cast<size_t>(sh) / 8);
    for (int y = 0; y < h; y += step) {
        for (int x = 0; x < w; x += step) {
            if (gray[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] < thresh) {
                ink_pts.emplace_back(x / step, y / step);
            }
        }
    }
    if (ink_pts.size() < 40) return std::nullopt;

    double cx = static_cast<double>(sw) * 0.5;
    int max_shift = static_cast<int>(std::ceil(cx * std::tan(deg_to_rad(5.0)))) + 2;
    size_t prof_len = static_cast<size_t>(sh + 2 * max_shift + 1);
    std::vector<uint64_t> profile(prof_len, 0);

    auto score = [&](double phi_deg) -> double {
        std::fill(profile.begin(), profile.end(), 0);
        double slope = std::tan(deg_to_rad(phi_deg));
        for (const auto& pt : ink_pts) {
            double r = static_cast<double>(pt.second) - (static_cast<double>(pt.first) - cx) * slope;
            int idx = static_cast<int>(std::lround(r)) + max_shift;
            if (idx >= 0 && static_cast<size_t>(idx) < prof_len) {
                ++profile[static_cast<size_t>(idx)];
            }
        }
        double s = 0.0;
        for (uint64_t v : profile) {
            double dv = static_cast<double>(v);
            s += dv * dv;
        }
        return s;
    };

    double zero_score = score(0.0);
    double best_angle = 0.0;
    double best_score = zero_score;
    for (int step_i = -20; step_i <= 20; ++step_i) {
        double phi = static_cast<double>(step_i) * 0.25;
        double s = score(phi);
        if (s > best_score) {
            best_score = s;
            best_angle = phi;
        }
    }
    if (std::abs(best_angle) < 0.1 || best_score < 1.02 * zero_score) {
        return std::nullopt;
    }
    return best_angle;
}

void deskew_rotate_bgr(const ImageBgr& src, double angle_deg, ImageBgr& out, InverseTransform2D& out_back) {
    double phi = deg_to_rad(angle_deg);
    double cs = std::cos(phi);
    double sn = std::sin(phi);
    double cx = static_cast<double>(src.width) * 0.5;
    double cy = static_cast<double>(src.height) * 0.5;

    out_back = { cs, sn, -sn, cs, cx - cs * cx + sn * cy, cy - sn * cx - cs * cy };
    out.width = src.width;
    out.height = src.height;
    out.stride = src.width * 3;
    out.pixels.assign(static_cast<size_t>(out.stride) * static_cast<size_t>(out.height), 255);

    for (int y = 0; y < out.height; ++y) {
        uint8_t* drow = out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(out.stride);
        for (int x = 0; x < out.width; ++x) {
            Point2D sp = out_back.apply(static_cast<double>(x), static_cast<double>(y));
            int xi = static_cast<int>(std::lround(sp.x));
            int yi = static_cast<int>(std::lround(sp.y));
            if (xi < 0 || yi < 0 || xi >= src.width || yi >= src.height) continue;
            const uint8_t* spx = src.pixels.data() + static_cast<size_t>(yi) * static_cast<size_t>(src.stride) + static_cast<size_t>(xi) * 3;
            drow[x * 3 + 0] = spx[0];
            drow[x * 3 + 1] = spx[1];
            drow[x * 3 + 2] = spx[2];
        }
    }
}

void median3_bgr(const ImageBgr& src, ImageBgr& out) {
    out.width = src.width;
    out.height = src.height;
    out.stride = src.width * 3;
    out.pixels.resize(static_cast<size_t>(out.stride) * static_cast<size_t>(out.height));
    uint8_t win[9];
    for (int y = 0; y < src.height; ++y) {
        uint8_t* drow = out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(out.stride);
        for (int x = 0; x < src.width; ++x) {
            for (int ch = 0; ch < 3; ++ch) {
                int idx = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = (std::clamp)(y + dy, 0, src.height - 1);
                    const uint8_t* srow = src.pixels.data() + static_cast<size_t>(ny) * static_cast<size_t>(src.stride);
                    for (int dx = -1; dx <= 1; ++dx) {
                        int nx = (std::clamp)(x + dx, 0, src.width - 1);
                        win[idx++] = srow[nx * 3 + ch];
                    }
                }
                std::nth_element(win, win + 4, win + 9);
                drow[x * 3 + ch] = win[4];
            }
        }
    }
}

void sauvola_bgr(const ImageBgr& src, ImageBgr& out) {
    int w = src.width;
    int h = src.height;
    size_t stride = static_cast<size_t>(w) + 1;
    std::vector<uint8_t> gray(static_cast<size_t>(w) * static_cast<size_t>(h));
    std::vector<uint64_t> sums(stride * (static_cast<size_t>(h) + 1), 0);
    std::vector<uint64_t> sqs(stride * (static_cast<size_t>(h) + 1), 0);

    for (int y = 0; y < h; ++y) {
        const uint8_t* srow = src.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(src.stride);
        uint64_t rsum = 0, rsq = 0;
        for (int x = 0; x < w; ++x) {
            uint8_t g = bgr_luma(srow[x * 3 + 0], srow[x * 3 + 1], srow[x * 3 + 2]);
            gray[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = g;
            rsum += g;
            rsq += static_cast<uint64_t>(g) * static_cast<uint64_t>(g);
            sums[static_cast<size_t>(y + 1) * stride + static_cast<size_t>(x + 1)] =
                sums[static_cast<size_t>(y) * stride + static_cast<size_t>(x + 1)] + rsum;
            sqs[static_cast<size_t>(y + 1) * stride + static_cast<size_t>(x + 1)] =
                sqs[static_cast<size_t>(y) * stride + static_cast<size_t>(x + 1)] + rsq;
        }
    }

    auto rect_sum = [&](const std::vector<uint64_t>& t, int x0, int y0, int x1, int y1) -> double {
        uint64_t a = t[static_cast<size_t>(y1) * stride + static_cast<size_t>(x1)];
        uint64_t b = t[static_cast<size_t>(y0) * stride + static_cast<size_t>(x1)];
        uint64_t c = t[static_cast<size_t>(y1) * stride + static_cast<size_t>(x0)];
        uint64_t d = t[static_cast<size_t>(y0) * stride + static_cast<size_t>(x0)];
        return static_cast<double>(a + d - b - c);
    };

    std::vector<uint8_t> ink(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    constexpr double k = 0.34;
    constexpr double R = 128.0;
    constexpr int half = 4;
    for (int y = 0; y < h; ++y) {
        int y0 = (std::max)(0, y - half);
        int y1 = (std::min)(h, y + half);
        for (int x = 0; x < w; ++x) {
            int x0 = (std::max)(0, x - half);
            int x1 = (std::min)(w, x + half);
            double n = static_cast<double>((x1 - x0) * (y1 - y0));
            double mean = rect_sum(sums, x0, y0, x1, y1) / n;
            double var = (std::max)(0.0, rect_sum(sqs, x0, y0, x1, y1) / n - mean * mean);
            double thresh = mean * (1.0 + k * (std::sqrt(var) / R - 1.0));
            size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
            if (static_cast<double>(gray[idx]) <= thresh) ink[idx] = 1;
        }
    }

    // 1px dilation keeps thin anti-aliased strokes connected
    std::vector<uint8_t> dilated = ink;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (!ink[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)]) continue;
            for (int dy = -1; dy <= 1; ++dy) {
                int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    int nx = x + dx;
                    if (nx < 0 || nx >= w) continue;
                    dilated[static_cast<size_t>(ny) * static_cast<size_t>(w) + static_cast<size_t>(nx)] = 1;
                }
            }
        }
    }

    out.width = w;
    out.height = h;
    out.stride = w * 3;
    out.pixels.resize(static_cast<size_t>(out.stride) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        uint8_t* drow = out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(out.stride);
        for (int x = 0; x < w; ++x) {
            uint8_t v = dilated[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] ? 0 : 255;
            drow[x * 3 + 0] = v;
            drow[x * 3 + 1] = v;
            drow[x * 3 + 2] = v;
        }
    }
}

// =============================================================================
// PII Matchers (adapted from crates/redact/src/patterns.rs)
// =============================================================================
inline bool is_ascii_digit(wchar_t c) { return c >= L'0' && c <= L'9'; }
inline bool is_ascii_alpha(wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }
inline bool is_ascii_alnum(wchar_t c) { return is_ascii_digit(c) || is_ascii_alpha(c); }
inline wchar_t to_ascii_upper(wchar_t c) { return (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c; }

inline bool is_unicode_letter_or_digit(wchar_t c) {
    if (is_ascii_alnum(c)) return true;
    // Greek, Latin-1 Supplement, Latin Extended, Cyrillic
    if ((c >= 0x00C0 && c <= 0x024F) || (c >= 0x0370 && c <= 0x052F) || (c >= 0x1F00 && c <= 0x1FFF)) {
        return true;
    }
    return false;
}

inline wchar_t fold_dash_or_digit(wchar_t c) {
    if (c == 0x2010 || c == 0x2011 || c == 0x2012 || c == 0x2013 || c == 0x2014 || c == 0x2212) return L'-';
    if (c >= 0xFF10 && c <= 0xFF19) return static_cast<wchar_t>(L'0' + (c - 0xFF10));
    return c;
}

int iban_country_length(wchar_t c0, wchar_t c1) {
    struct Entry { char a, b; int len; };
    static constexpr Entry kReg[] = {
        {'A','D',24},{'A','E',23},{'A','L',28},{'A','T',20},{'A','Z',28},{'B','A',20},{'B','E',16},{'B','G',22},
        {'B','H',22},{'B','I',27},{'B','R',29},{'B','Y',28},{'C','H',21},{'C','R',22},{'C','Y',28},{'C','Z',24},
        {'D','E',22},{'D','J',27},{'D','K',18},{'D','O',28},{'E','E',20},{'E','G',29},{'E','S',24},{'F','I',18},
        {'F','K',18},{'F','O',18},{'F','R',27},{'G','B',22},{'G','E',22},{'G','I',23},{'G','L',18},{'G','R',27},
        {'G','T',28},{'H','N',28},{'H','R',21},{'H','U',28},{'I','E',22},{'I','L',23},{'I','Q',23},{'I','S',26},
        {'I','T',27},{'J','O',30},{'K','W',30},{'K','Z',20},{'L','B',28},{'L','C',32},{'L','I',21},{'L','T',20},
        {'L','U',20},{'L','V',21},{'L','Y',25},{'M','C',27},{'M','D',24},{'M','E',22},{'M','K',19},{'M','N',20},
        {'M','R',27},{'M','T',31},{'M','U',30},{'N','I',28},{'N','L',18},{'N','O',15},{'O','M',23},{'P','K',24},
        {'P','L',28},{'P','S',29},{'P','T',25},{'Q','A',29},{'R','O',24},{'R','S',22},{'R','U',33},{'S','A',24},
        {'S','C',31},{'S','D',18},{'S','E',24},{'S','I',19},{'S','K',24},{'S','M',27},{'S','O',23},{'S','T',25},
        {'S','V',28},{'T','L',23},{'T','N',24},{'T','R',26},{'U','A',29},{'V','A',22},{'V','G',24},{'X','K',20},
        {'Y','E',30}
    };
    char a = static_cast<char>(to_ascii_upper(c0));
    char b = static_cast<char>(to_ascii_upper(c1));
    for (const auto& e : kReg) {
        if (e.a == a && e.b == b) return e.len;
    }
    return 0;
}

bool iban_mod97_valid(const std::string& chars) {
    uint32_t rem = 0;
    auto feed = [&](char c) {
        if (c >= '0' && c <= '9') {
            rem = (rem * 10u + static_cast<uint32_t>(c - '0')) % 97u;
        } else {
            uint32_t val = static_cast<uint32_t>(c - 'A') + 10u;
            rem = (rem * 100u + val) % 97u;
        }
    };
    for (size_t i = 4; i < chars.size(); ++i) feed(chars[i]);
    for (size_t i = 0; i < 4 && i < chars.size(); ++i) feed(chars[i]);
    return rem == 1u;
}

size_t match_iban(const std::wstring& s, size_t i) {
    if (i + 4 > s.size()) return 0;
    if (!is_ascii_alpha(s[i]) || !is_ascii_alpha(s[i + 1]) || !is_ascii_digit(s[i + 2]) || !is_ascii_digit(s[i + 3])) {
        return 0;
    }
    if (i > 0 && is_unicode_letter_or_digit(s[i - 1])) return 0;
    int target_len = iban_country_length(s[i], s[i + 1]);
    if (target_len <= 0) return 0;

    std::string compact;
    compact.reserve(static_cast<size_t>(target_len));
    size_t j = i;
    bool after_sep = false;
    while (static_cast<int>(compact.size()) < target_len) {
        if (j >= s.size()) return 0;
        wchar_t c = s[j];
        if (is_ascii_alnum(c)) {
            compact.push_back(static_cast<char>(to_ascii_upper(c)));
            after_sep = false;
        } else if ((c == L' ' || c == L'-') && (compact.size() % 4 == 0) && !after_sep) {
            after_sep = true;
        } else {
            return 0;
        }
        ++j;
    }
    if (j < s.size() && is_unicode_letter_or_digit(s[j])) return 0;
    return iban_mod97_valid(compact) ? (j - i) : 0;
}

bool luhn_valid(const std::vector<int>& d) {
    int sum = 0;
    for (size_t k = 0; k < d.size(); ++k) {
        int val = d[d.size() - 1 - k];
        if (k % 2 == 1) {
            val *= 2;
            if (val > 9) val -= 9;
        }
        sum += val;
    }
    return (sum % 10) == 0;
}

std::pair<size_t, size_t> scan_digit_run(const std::wstring& s, size_t start, const wchar_t* seps, size_t max_len) {
    size_t j = start;
    size_t last_digit_end = start;
    size_t digits = 0;
    bool prev_sep = false;
    while (j < s.size() && (j - start) < max_len) {
        wchar_t c = fold_dash_or_digit(s[j]);
        if (is_ascii_digit(c)) {
            ++digits;
            last_digit_end = j + 1;
            prev_sep = false;
        } else if (std::wcschr(seps, c) != nullptr && !prev_sep) {
            prev_sep = (c == L' ' || c == L'-' || c == L'.' || c == L'/');
        } else {
            break;
        }
        ++j;
    }
    return { last_digit_end, digits };
}

size_t match_credit_card(const std::wstring& s, size_t i) {
    if (!is_ascii_digit(s[i])) return 0;
    if (i > 0 && is_ascii_digit(s[i - 1])) return 0;
    auto [end, n] = scan_digit_run(s, i, L" -", 29);
    if (end == i || n < 13) return 0;

    size_t count = n;
    for (size_t e = end; e > i; --e) {
        if (n - count > 4) break;
        if (!is_ascii_digit(s[e - 1])) continue;
        bool boundary = (e == end)
            ? (end >= s.size() || !is_ascii_digit(s[end]))
            : (s[e] == L' ' || fold_dash_or_digit(s[e]) == L'-');
        if (boundary && count >= 13 && count <= 19) {
            std::vector<int> digits;
            digits.reserve(count);
            for (size_t k = i; k < e; ++k) {
                if (is_ascii_digit(s[k])) digits.push_back(s[k] - L'0');
            }
            if (luhn_valid(digits)) return e - i;
        }
        if (count > 0) --count;
    }
    return 0;
}

size_t match_email(const std::wstring& s, size_t i) {
    auto is_local = [](wchar_t c) {
        return is_unicode_letter_or_digit(c) || c == L'.' || c == L'_' || c == L'%' || c == L'+' || c == L'-';
    };
    if (!is_local(s[i])) return 0;
    if (i > 0 && (is_local(s[i - 1]) || s[i - 1] == L'\'')) return 0;
    size_t j = i;
    bool has_alnum = false;
    while (j < s.size() && (is_local(s[j]) || s[j] == L'\'')) {
        if (is_unicode_letter_or_digit(s[j])) has_alnum = true;
        ++j;
    }
    if (!has_alnum || j >= s.size() || s[j] != L'@') return 0;
    size_t d0 = j + 1;
    size_t k = d0;
    bool has_dot = false;
    size_t last_dot = std::wstring::npos;
    while (k < s.size()) {
        wchar_t c = s[k];
        if (is_unicode_letter_or_digit(c) || c == L'-') {
            ++k;
        } else if (c == L'.' && k + 1 < s.size() && is_unicode_letter_or_digit(s[k + 1])) {
            has_dot = true;
            last_dot = k;
            ++k;
        } else {
            break;
        }
    }
    if (!has_dot || last_dot == std::wstring::npos || k <= last_dot + 2) return 0;
    for (size_t t = last_dot + 1; t < k; ++t) {
        if (is_ascii_digit(s[t]) || s[t] == L'-') return 0;
    }
    return k - i;
}

bool has_phone_label_before(const std::wstring& s, size_t i) {
    if (i == 0) return false;
    size_t end = i;
    size_t skip = 0;
    while (end > 0 && skip < 4 && (s[end - 1] == L' ' || s[end - 1] == L':' || s[end - 1] == L'.')) {
        --end;
        ++skip;
    }
    size_t start = end;
    while (start > 0 && is_unicode_letter_or_digit(s[start - 1])) --start;
    if (end <= start) return false;
    std::wstring w = s.substr(start, end - start);
    for (auto& ch : w) if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    return (w == L"tel" || w == L"phone" || w == L"mob" || w == L"mobile" || w == L"cell" || w == L"fax" ||
            w == L"τηλ" || w == L"κιν" || w == L"τηλεφωνο" || w == L"κινητο");
}

size_t match_phone(const std::wstring& s, size_t i) {
    bool start_ok = (s[i] == L'+' && i + 1 < s.size() && is_ascii_digit(s[i + 1])) ||
                    (s[i] == L'(' && i + 1 < s.size() && is_ascii_digit(s[i + 1])) ||
                    is_ascii_digit(s[i]);
    if (!start_ok) return 0;
    if (i > 0 && (is_unicode_letter_or_digit(s[i - 1]) || s[i - 1] == L'+')) return 0;

    bool plus = (s[i] == L'+');
    size_t first = plus ? i + 1 : i;
    auto [end, n] = scan_digit_run(s, first, L" -.()/", 24);
    if (end <= first || n < 7 || n > 15) return 0;
    if (end < s.size() && is_ascii_digit(s[end])) return 0;

    size_t seps = 0;
    int slashes = 0;
    int dots = 0;
    for (size_t k = first; k < end; ++k) {
        if (!is_ascii_digit(s[k])) {
            ++seps;
            if (s[k] == L'/') ++slashes;
            if (s[k] == L'.') ++dots;
        }
    }
    if (slashes > 1) return 0;
    // Exclude plain dates like 01.10.2026 or 2026-03-14
    if (!plus && dots == 2 && n == 8) return 0;

    bool labelled = has_phone_label_before(s, i);
    if (seps == 0 && !labelled && !plus) {
        // Greek 10-digit unformatted phones starting with 2 (landline) or 69 (mobile)
        if (n == 10 && (s[first] == L'2' || (s[first] == L'6' && first + 1 < end && s[first + 1] == L'9'))) {
            return end - i;
        }
        return 0;
    }

    if (plus) return (n >= 8 && n <= 15) ? (end - i) : 0;
    if (n == 10 || n == 11) return end - i;
    if (s[first] == L'0' && n >= 7 && n <= 15 && first + 1 < end && is_ascii_digit(s[first + 1])) {
        return end - i;
    }
    if (labelled && n >= 7 && n <= 15) return end - i;
    return 0;
}

// =============================================================================
// Myers + Patience Word Diff (adapted from crates/compare/src/lib.rs)
// =============================================================================
enum class EditOp : uint8_t { Equal, Delete, Insert };

uint64_t fnv1a_64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::vector<EditOp> myers_diff(const uint64_t* a, size_t n, const uint64_t* b, size_t m) {
    std::vector<EditOp> ops;
    if (n == 0 || m == 0) {
        ops.insert(ops.end(), n, EditOp::Delete);
        ops.insert(ops.end(), m, EditOp::Insert);
        return ops;
    }
    int64_t max_d = static_cast<int64_t>(n + m);
    int64_t off = max_d + 1;
    std::vector<size_t> v(static_cast<size_t>(2 * max_d + 3), 0);
    std::vector<std::vector<size_t>> trace;
    bool found = false;

    for (int64_t d = 0; d <= max_d && !found; ++d) {
        size_t s0 = static_cast<size_t>((std::max<int64_t>)(0, off - d - 1));
        size_t s1 = static_cast<size_t>(off + d + 1);
        trace.emplace_back(v.begin() + static_cast<ptrdiff_t>(s0), v.begin() + static_cast<ptrdiff_t>(s1 + 1));
        for (int64_t k = -d; k <= d; k += 2) {
            size_t idx = static_cast<size_t>(k + off);
            size_t x = (k == -d || (k != d && v[idx - 1] < v[idx + 1])) ? v[idx + 1] : (v[idx - 1] + 1);
            size_t y = static_cast<size_t>(static_cast<int64_t>(x) - k);
            while (x < n && y < m && a[x] == b[y]) { ++x; ++y; }
            v[idx] = x;
            if (x >= n && y >= m) {
                found = true;
                break;
            }
        }
    }
    if (!found) {
        ops.insert(ops.end(), n, EditOp::Delete);
        ops.insert(ops.end(), m, EditOp::Insert);
        return ops;
    }

    int64_t x = static_cast<int64_t>(n);
    int64_t y = static_cast<int64_t>(m);
    for (int64_t d = static_cast<int64_t>(trace.size()) - 1; d >= 0; --d) {
        const auto& tv = trace[static_cast<size_t>(d)];
        int64_t k = x - y;
        int64_t base = (std::max<int64_t>)(0, off - d - 1);
        auto get_v = [&](int64_t kk) -> size_t {
            return tv[static_cast<size_t>(kk + off - base)];
        };
        int64_t prev_k = (k == -d || (k != d && get_v(k - 1) < get_v(k + 1))) ? (k + 1) : (k - 1);
        int64_t prev_x = static_cast<int64_t>(get_v(prev_k));
        int64_t prev_y = prev_x - prev_k;
        while (x > prev_x && y > prev_y) {
            ops.push_back(EditOp::Equal);
            --x;
            --y;
        }
        if (d > 0) {
            ops.push_back(x == prev_x ? EditOp::Insert : EditOp::Delete);
        }
        x = prev_x;
        y = prev_y;
    }
    std::reverse(ops.begin(), ops.end());
    return ops;
}

std::vector<std::pair<size_t, size_t>> patience_anchors(const uint64_t* a, size_t n, const uint64_t* b, size_t m) {
    struct Rec { size_t ca = 0, cb = 0, ia = 0, ib = 0; };
    std::unordered_map<uint64_t, Rec> mp;
    mp.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        auto& r = mp[a[i]];
        ++r.ca;
        r.ia = i;
    }
    for (size_t j = 0; j < m; ++j) {
        auto it = mp.find(b[j]);
        if (it != mp.end()) {
            ++it->second.cb;
            it->second.ib = j;
        }
    }
    std::vector<std::pair<size_t, size_t>> pairs;
    for (const auto& kv : mp) {
        if (kv.second.ca == 1 && kv.second.cb == 1) {
            pairs.emplace_back(kv.second.ia, kv.second.ib);
        }
    }
    std::sort(pairs.begin(), pairs.end());

    std::vector<size_t> tails;
    std::vector<size_t> prev(pairs.size(), (std::numeric_limits<size_t>::max)());
    for (size_t k = 0; k < pairs.size(); ++k) {
        size_t y = pairs[k].second;
        auto it = std::lower_bound(tails.begin(), tails.end(), y, [&](size_t t, size_t val) {
            return pairs[t].second < val;
        });
        size_t pos = static_cast<size_t>(it - tails.begin());
        if (pos > 0) prev[k] = tails[pos - 1];
        if (pos == tails.size()) tails.push_back(k);
        else tails[pos] = k;
    }

    std::vector<std::pair<size_t, size_t>> out;
    if (!tails.empty()) {
        size_t k = tails.back();
        while (k != (std::numeric_limits<size_t>::max)()) {
            out.push_back(pairs[k]);
            k = prev[k];
        }
        std::reverse(out.begin(), out.end());
    }
    return out;
}

void diff_recursive(const uint64_t* a, size_t n, const uint64_t* b, size_t m, std::vector<EditOp>& out, int depth) {
    size_t prefix = 0;
    while (prefix < n && prefix < m && a[prefix] == b[prefix]) ++prefix;
    size_t suffix = 0;
    while (suffix < (n - prefix) && suffix < (m - prefix) && a[n - 1 - suffix] == b[m - 1 - suffix]) ++suffix;

    out.insert(out.end(), prefix, EditOp::Equal);
    const uint64_t* ma = a + prefix;
    size_t mn = n - prefix - suffix;
    const uint64_t* mb = b + prefix;
    size_t mm = m - prefix - suffix;

    constexpr size_t kDirect = 3000;
    if (mn + mm <= kDirect) {
        auto sub = myers_diff(ma, mn, mb, mm);
        out.insert(out.end(), sub.begin(), sub.end());
    } else {
        auto anch = (depth > 8) ? std::vector<std::pair<size_t, size_t>>{} : patience_anchors(ma, mn, mb, mm);
        if (anch.empty()) {
            out.insert(out.end(), mn, EditOp::Delete);
            out.insert(out.end(), mm, EditOp::Insert);
        } else {
            size_t i = 0, j = 0;
            for (const auto& [x, y] : anch) {
                diff_recursive(ma + i, x - i, mb + j, y - j, out, depth + 1);
                out.push_back(EditOp::Equal);
                i = x + 1;
                j = y + 1;
            }
            diff_recursive(ma + i, mn - i, mb + j, mm - j, out, depth + 1);
        }
    }
    out.insert(out.end(), suffix, EditOp::Equal);
}

} // namespace

// =============================================================================
// Public API Implementations
// =============================================================================

std::optional<std::array<Point2D, 4>> detect_document_quad_bgr(const ImageBgr& img) {
    if (img.width < 16 || img.height < 16 || img.stride < img.width * 3 ||
        img.pixels.size() < static_cast<size_t>(img.stride) * static_cast<size_t>(img.height)) {
        return std::nullopt;
    }
    constexpr int kWork = 400;
    constexpr double kMinSupport = 0.55;
    constexpr double kMinArea = 0.12;
    constexpr double kMargin = 0.02;

    GreyF grey = shrink_bgr_to_grey(img, kWork);
    double k = static_cast<double>((std::max)(img.width, img.height)) /
               static_cast<double>((std::max)(grey.w, grey.h));
    auto edges = sobel_nms_edges(blur_3x3(blur_3x3(grey)));
    auto lines = hough_lines(edges, grey.w, grey.h);

    std::vector<HoughLine> horiz, vert;
    for (const auto& l : lines) {
        if (std::abs(rad_to_deg(l.theta) - 90.0) <= 45.0) horiz.push_back(l);
        else vert.push_back(l);
    }

    double fw = static_cast<double>(grey.w);
    double fh = static_cast<double>(grey.h);
    double mx = kMargin * fw;
    double my = kMargin * fh;

    bool found = false;
    double best_score = 0.0;
    std::array<Point2D, 4> best_q{};

    for (size_t i = 0; i < horiz.size(); ++i) {
        for (size_t i2 = i + 1; i2 < horiz.size(); ++i2) {
            for (size_t j = 0; j < vert.size(); ++j) {
                for (size_t j2 = j + 1; j2 < vert.size(); ++j2) {
                    auto c0 = intersect_lines(horiz[i], vert[j]);
                    auto c1 = intersect_lines(horiz[i], vert[j2]);
                    auto c2 = intersect_lines(horiz[i2], vert[j2]);
                    auto c3 = intersect_lines(horiz[i2], vert[j]);
                    if (!c0 || !c1 || !c2 || !c3) continue;
                    auto q = order_quad({ *c0, *c1, *c2, *c3 });
                    if (!q) continue;

                    bool in_bounds = true;
                    for (const auto& p : *q) {
                        if (p.x < -mx || p.y < -my || p.x > fw + mx || p.y > fh + my) {
                            in_bounds = false;
                            break;
                        }
                    }
                    if (!in_bounds) continue;

                    double area = 0.0;
                    for (int s = 0; s < 4; ++s) {
                        const auto& p = (*q)[s];
                        const auto& n = (*q)[(s + 1) % 4];
                        area += p.x * n.y - n.x * p.y;
                    }
                    area = std::abs(area) * 0.5;
                    if (area < kMinArea * fw * fh) continue;

                    double sum_sup = 0.0;
                    bool sup_ok = true;
                    for (int s = 0; s < 4; ++s) {
                        double sp = edge_support((*q)[s], (*q)[(s + 1) % 4], edges, grey.w, grey.h);
                        if (sp < kMinSupport) { sup_ok = false; break; }
                        sum_sup += sp;
                    }
                    if (!sup_ok) continue;

                    double mean = sum_sup * 0.25;
                    double sc = area * mean * mean;
                    if (!found || sc > best_score) {
                        found = true;
                        best_score = sc;
                        best_q = *q;
                    }
                }
            }
        }
    }

    if (!found) return std::nullopt;
    if (auto ref = refine_quad(best_q, edges, grey.w, grey.h)) {
        best_q = *ref;
    }
    for (auto& p : best_q) {
        p.x = (p.x + 0.5) * k;
        p.y = (p.y + 0.5) * k;
    }
    return best_q;
}

bool warp_quad_bgr(const ImageBgr& src, const std::array<Point2D, 4>& quad, ImageBgr& out) {
    if (src.width <= 0 || src.height <= 0 || src.stride < src.width * 3 ||
        src.pixels.size() < static_cast<size_t>(src.stride) * static_cast<size_t>(src.height)) {
        return false;
    }
    auto ordered = order_quad(quad);
    if (!ordered) return false;
    const auto& [tl, tr, br, bl] = *ordered;

    auto dist = [](Point2D a, Point2D b) { return std::hypot(a.x - b.x, a.y - b.y); };
    double ow = (std::max)(dist(tl, tr), dist(bl, br));
    double oh = (std::max)(dist(tl, bl), dist(tr, br));
    constexpr double kMaxPixels = 20000000.0;
    double scale = (std::min)(1.0, std::sqrt(kMaxPixels / (std::max)(1.0, ow * oh)));
    ow = (std::max)(1.0, std::floor(ow * scale));
    oh = (std::max)(1.0, std::floor(oh * scale));
    if (!std::isfinite(ow) || !std::isfinite(oh)) return false;

    int out_w = static_cast<int>(ow);
    int out_h = static_cast<int>(oh);
    std::array<Point2D, 4> rect = {
        Point2D{ 0.0, 0.0 }, Point2D{ ow, 0.0 }, Point2D{ ow, oh }, Point2D{ 0.0, oh }
    };
    auto to_src = Homography::from_points(rect, *ordered);
    if (!to_src) return false;

    out.width = out_w;
    out.height = out_h;
    out.stride = out_w * 3;
    out.pixels.assign(static_cast<size_t>(out.stride) * static_cast<size_t>(out_h), 255);

    auto px_at = [&](int x, int y) -> const uint8_t* {
        x = (std::clamp)(x, 0, src.width - 1);
        y = (std::clamp)(y, 0, src.height - 1);
        return src.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(src.stride) + static_cast<size_t>(x) * 3;
    };

    for (int y = 0; y < out_h; ++y) {
        uint8_t* drow = out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(out.stride);
        for (int x = 0; x < out_w; ++x) {
            auto sp = to_src->apply({ static_cast<double>(x) + 0.5, static_cast<double>(y) + 0.5 });
            if (!sp) continue;
            double fx = sp->x - 0.5;
            double fy = sp->y - 0.5;
            if (fx <= -1.0 || fy <= -1.0 || fx >= static_cast<double>(src.width) || fy >= static_cast<double>(src.height)) {
                continue;
            }
            int x0 = static_cast<int>(std::floor(fx));
            int y0 = static_cast<int>(std::floor(fy));
            double ax = fx - static_cast<double>(x0);
            double ay = fy - static_cast<double>(y0);
            const uint8_t* p00 = px_at(x0, y0);
            const uint8_t* p10 = px_at(x0 + 1, y0);
            const uint8_t* p01 = px_at(x0, y0 + 1);
            const uint8_t* p11 = px_at(x0 + 1, y0 + 1);
            for (int c = 0; c < 3; ++c) {
                double top = p00[c] * (1.0 - ax) + p10[c] * ax;
                double bot = p01[c] * (1.0 - ax) + p11[c] * ax;
                drow[x * 3 + c] = clamp_u8(top * (1.0 - ay) + bot * ay);
            }
        }
    }
    return true;
}

bool clean_scan_bgr(
    const ImageBgr& src,
    ScanLook look,
    int level,
    bool edge_shadows,
    ImageBgr& out) {
    if (src.width <= 0 || src.height <= 0 || src.stride < src.width * 3 ||
        src.pixels.size() < static_cast<size_t>(src.stride) * static_cast<size_t>(src.height)) {
        return false;
    }
    int w = src.width;
    int h = src.height;
    level = (std::clamp)(level, 0, 100);

    // Pack tight BGR buffer (channels are processed independently in camera_clean.rs)
    std::vector<uint8_t> tight(static_cast<size_t>(w) * static_cast<size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        std::memcpy(
            tight.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 3,
            src.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(src.stride),
            static_cast<size_t>(w) * 3);
    }

    if (look == ScanLook::Original) {
        out.width = w;
        out.height = h;
        out.stride = w * 3;
        out.pixels = std::move(tight);
        return true;
    }

    if (edge_shadows) {
        even_edges_rgb(tight, 3, w, h);
    }

    if (look == ScanLook::BlackWhite) {
        auto even = even_out_buf(tight, 3, w, h, 50);
        float thresh = 0.45f + 0.40f * static_cast<float>(level) / 100.0f;
        std::vector<uint8_t> grey(static_cast<size_t>(w) * static_cast<size_t>(h));
        for (size_t i = 0; i < grey.size(); ++i) {
            uint8_t l = bgr_luma(even[i * 3 + 0], even[i * 3 + 1], even[i * 3 + 2]);
            grey[i] = (static_cast<float>(l) / 255.0f < thresh) ? 0 : 255;
        }
        despeckle_buf(grey, 1, w, h);
        out.width = w;
        out.height = h;
        out.stride = w * 3;
        out.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3);
        for (size_t i = 0; i < grey.size(); ++i) {
            uint8_t v = grey[i];
            out.pixels[i * 3 + 0] = v;
            out.pixels[i * 3 + 1] = v;
            out.pixels[i * 3 + 2] = v;
        }
        return true;
    }

    if (level > 0) {
        tight = even_out_buf(tight, 3, w, h, level);
    }
    if (level >= 60) {
        despeckle_buf(tight, 3, w, h);
    }

    if (look == ScanLook::Greyscale) {
        size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < total; ++i) {
            uint8_t l = bgr_luma(tight[i * 3 + 0], tight[i * 3 + 1], tight[i * 3 + 2]);
            tight[i * 3 + 0] = l;
            tight[i * 3 + 1] = l;
            tight[i * 3 + 2] = l;
        }
    }

    out.width = w;
    out.height = h;
    out.stride = w * 3;
    out.pixels = std::move(tight);
    return true;
}

bool enhance_camera_photo_bgr(
    const ImageBgr& src,
    ScanLook look,
    int level,
    bool auto_crop_perspective,
    bool& out_cropped,
    ImageBgr& out) {
    out_cropped = false;
    ImageBgr working;
    const ImageBgr* target = &src;
    if (auto_crop_perspective) {
        if (auto quad = detect_document_quad_bgr(src)) {
            if (warp_quad_bgr(src, *quad, working)) {
                target = &working;
                out_cropped = true;
            }
        }
    }
    return clean_scan_bgr(*target, look, level, true, out);
}

void InverseTransform2D::map_norm_box(
    double proc_w, double proc_h,
    double orig_w, double orig_h,
    double& x1, double& y1, double& x2, double& y2) const {
    if (proc_w <= 0.0 || proc_h <= 0.0 || orig_w <= 0.0 || orig_h <= 0.0) return;
    double px[4] = { x1 * proc_w, x2 * proc_w, x1 * proc_w, x2 * proc_w };
    double py[4] = { y1 * proc_h, y1 * proc_h, y2 * proc_h, y2 * proc_h };
    double min_x = (std::numeric_limits<double>::max)();
    double min_y = (std::numeric_limits<double>::max)();
    double max_x = -(std::numeric_limits<double>::max)();
    double max_y = -(std::numeric_limits<double>::max)();
    for (int i = 0; i < 4; ++i) {
        Point2D m = apply(px[i], py[i]);
        min_x = (std::min)(min_x, m.x);
        min_y = (std::min)(min_y, m.y);
        max_x = (std::max)(max_x, m.x);
        max_y = (std::max)(max_y, m.y);
    }
    x1 = (std::clamp)(min_x / orig_w, 0.0, 1.0);
    y1 = (std::clamp)(min_y / orig_h, 0.0, 1.0);
    x2 = (std::clamp)(max_x / orig_w, 0.0, 1.0);
    y2 = (std::clamp)(max_y / orig_h, 0.0, 1.0);
}

bool preprocess_ocr_bgr(
    const ImageBgr& src,
    const OcrPreprocessOptions& opts,
    ImageBgr& out,
    InverseTransform2D& out_inverse,
    bool& out_changed) {
    out_inverse = {};
    out_changed = false;
    if (src.width <= 0 || src.height <= 0 || src.stride < src.width * 3 ||
        src.pixels.size() < static_cast<size_t>(src.stride) * static_cast<size_t>(src.height)) {
        return false;
    }

    ImageBgr cur;
    bool using_cur = false;
    auto current_ref = [&]() -> const ImageBgr& { return using_cur ? cur : src; };

    if (opts.deskew) {
        if (auto angle = estimate_skew_bgr(current_ref())) {
            ImageBgr rot;
            InverseTransform2D back;
            deskew_rotate_bgr(current_ref(), *angle, rot, back);
            cur = std::move(rot);
            out_inverse = back;
            using_cur = true;
            out_changed = true;
        }
    }
    if (opts.denoise) {
        ImageBgr med;
        median3_bgr(current_ref(), med);
        cur = std::move(med);
        using_cur = true;
        out_changed = true;
    }
    if (opts.binarize) {
        ImageBgr bin;
        sauvola_bgr(current_ref(), bin);
        cur = std::move(bin);
        using_cur = true;
        out_changed = true;
    }

    if (using_cur) {
        out = std::move(cur);
    }
    return true;
}

std::vector<PiiSpan> find_pii_spans_wide(const std::wstring& text, uint32_t flags) {
    std::vector<PiiSpan> out;
    if (text.empty() || flags == PII_NONE) return out;

    size_t i = 0;
    while (i < text.size()) {
        size_t matched_len = 0;
        uint32_t matched_kind = PII_NONE;

        // Check most specific patterns first: IBAN -> Email -> Credit Card -> Phone
        if ((flags & PII_IBAN) && (matched_len = match_iban(text, i)) > 0) {
            matched_kind = PII_IBAN;
        } else if ((flags & PII_EMAIL) && (matched_len = match_email(text, i)) > 0) {
            matched_kind = PII_EMAIL;
        } else if ((flags & PII_CREDIT_CARD) && (matched_len = match_credit_card(text, i)) > 0) {
            matched_kind = PII_CREDIT_CARD;
        } else if ((flags & PII_PHONE) && (matched_len = match_phone(text, i)) > 0) {
            matched_kind = PII_PHONE;
        }

        if (matched_len > 0) {
            out.push_back({ i, matched_len, matched_kind, text.substr(i, matched_len) });
            i += matched_len;
        } else {
            ++i;
        }
    }
    return out;
}

size_t DiffComparison::count(DiffKind k) const {
    size_t n = 0;
    for (const auto& c : changes) if (c.kind == k) ++n;
    return n;
}

DiffComparison compare_word_streams(const std::vector<DiffWord>& old_words, const std::vector<DiffWord>& new_words) {
    DiffComparison res;
    res.old_words = old_words.size();
    res.new_words = new_words.size();

    std::vector<uint64_t> a(old_words.size()), b(new_words.size());
    for (size_t i = 0; i < old_words.size(); ++i) a[i] = fnv1a_64(old_words[i].text);
    for (size_t j = 0; j < new_words.size(); ++j) b[j] = fnv1a_64(new_words[j].text);

    std::vector<EditOp> ops;
    ops.reserve((std::max)(a.size(), b.size()));
    diff_recursive(a.data(), a.size(), b.data(), b.size(), ops, 0);

    size_t i = 0, j = 0, k = 0;
    while (k < ops.size()) {
        if (ops[k] == EditOp::Equal) {
            ++i; ++j; ++k;
            continue;
        }
        std::vector<const DiffWord*> del, ins;
        while (k < ops.size() && ops[k] != EditOp::Equal) {
            if (ops[k] == EditOp::Delete) del.push_back(&old_words[i++]);
            else ins.push_back(&new_words[j++]);
            ++k;
        }
        DiffChange ch;
        if (!del.empty() && !ins.empty()) ch.kind = DiffKind::Replaced;
        else if (!del.empty()) ch.kind = DiffKind::Deleted;
        else ch.kind = DiffKind::Inserted;

        auto join_words = [](const std::vector<const DiffWord*>& ws) {
            std::string s;
            for (size_t idx = 0; idx < ws.size(); ++idx) {
                if (idx > 0) s.push_back(' ');
                s += ws[idx]->text;
            }
            return s;
        };
        ch.old_text = join_words(del);
        ch.new_text = join_words(ins);
        ch.old_page = !del.empty() ? del.front()->page
            : (i < old_words.size() ? old_words[i].page : (old_words.empty() ? 0 : old_words.back().page));
        ch.new_page = !ins.empty() ? ins.front()->page
            : (j < new_words.size() ? new_words[j].page : (new_words.empty() ? 0 : new_words.back().page));
        res.changes.push_back(std::move(ch));
    }
    return res;
}

std::optional<double> compute_ssim_bgr(const ImageBgr& a, const ImageBgr& b) {
    if (a.width <= 0 || a.height <= 0 || a.width != b.width || a.height != b.height) {
        return std::nullopt;
    }
    if (a.stride < a.width * 3 || b.stride < b.width * 3 ||
        a.pixels.size() < static_cast<size_t>(a.stride) * static_cast<size_t>(a.height) ||
        b.pixels.size() < static_cast<size_t>(b.stride) * static_cast<size_t>(b.height)) {
        return std::nullopt;
    }

    constexpr int kWin = 11;
    constexpr double kC1 = (0.01 * 255.0) * (0.01 * 255.0);
    constexpr double kC2 = (0.03 * 255.0) * (0.03 * 255.0);

    int w = a.width;
    int h = a.height;
    std::vector<uint8_t> la(static_cast<size_t>(w) * static_cast<size_t>(h));
    std::vector<uint8_t> lb(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        const uint8_t* ra = a.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(a.stride);
        const uint8_t* rb = b.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(b.stride);
        for (int x = 0; x < w; ++x) {
            size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
            la[idx] = bgr_luma(ra[x * 3 + 0], ra[x * 3 + 1], ra[x * 3 + 2]);
            lb[idx] = bgr_luma(rb[x * 3 + 0], rb[x * 3 + 1], rb[x * 3 + 2]);
        }
    }

    using Moments = std::array<double, 5>;
    auto index_of = [](const Moments& m) -> double {
        double vx = m[2] - m[0] * m[0];
        double vy = m[3] - m[1] * m[1];
        double cxy = m[4] - m[0] * m[1];
        return ((2.0 * m[0] * m[1] + kC1) * (2.0 * cxy + kC2)) /
               ((m[0] * m[0] + m[1] * m[1] + kC1) * (vx + vy + kC2));
    };

    if (w < kWin || h < kWin) {
        Moments m{};
        for (size_t i = 0; i < la.size(); ++i) {
            double p = static_cast<double>(la[i]);
            double q = static_cast<double>(lb[i]);
            m[0] += p; m[1] += q; m[2] += p * p; m[3] += q * q; m[4] += p * q;
        }
        double n = static_cast<double>(la.size());
        for (double& v : m) v /= n;
        return index_of(m);
    }

    std::array<double, kWin> kern{};
    double ksum = 0.0;
    for (int i = 0; i < kWin; ++i) {
        double d = static_cast<double>(i) - 5.0;
        kern[i] = std::exp(-(d * d) / (2.0 * 1.5 * 1.5));
        ksum += kern[i];
    }
    for (double& v : kern) v /= ksum;

    int out_w = w - kWin + 1;
    auto compute_row = [&](int y) -> std::vector<Moments> {
        std::vector<Moments> rm(static_cast<size_t>(out_w), Moments{});
        const uint8_t* ra = la.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        const uint8_t* rb = lb.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < out_w; ++x) {
            Moments m{};
            for (int t = 0; t < kWin; ++t) {
                double kt = kern[t];
                double p = static_cast<double>(ra[x + t]);
                double q = static_cast<double>(rb[x + t]);
                m[0] += kt * p;
                m[1] += kt * q;
                m[2] += kt * p * p;
                m[3] += kt * q * q;
                m[4] += kt * p * q;
            }
            rm[static_cast<size_t>(x)] = m;
        }
        return rm;
    };

    std::deque<std::vector<Moments>> rows;
    for (int y = 0; y < kWin; ++y) rows.push_back(compute_row(y));

    double total = 0.0;
    size_t count = 0;
    std::vector<Moments> col(static_cast<size_t>(out_w));
    for (int y = kWin; ; ++y) {
        std::fill(col.begin(), col.end(), Moments{});
        for (int t = 0; t < kWin; ++t) {
            double kt = kern[t];
            const auto& r = rows[static_cast<size_t>(t)];
            for (int x = 0; x < out_w; ++x) {
                for (int c = 0; c < 5; ++c) col[static_cast<size_t>(x)][c] += kt * r[static_cast<size_t>(x)][c];
            }
        }
        for (int x = 0; x < out_w; ++x) total += index_of(col[static_cast<size_t>(x)]);
        count += static_cast<size_t>(out_w);
        if (y >= h) break;
        rows.pop_front();
        rows.push_back(compute_row(y));
    }
    return total / static_cast<double>((std::max<size_t>)(1, count));
}

} // namespace docvault

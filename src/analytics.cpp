#include "oms/analytics.hpp"

#include <algorithm>
#include <cmath>

namespace oms {

SessionStats session_stats(const std::vector<Trade>& trades) {
    SessionStats s;
    s.n = trades.size();
    if (trades.empty()) return s;
    double sum = 0, above = 0;
    s.max_edge = -1e300;
    s.min_edge = 1e300;
    for (const Trade& t : trades) {
        const double e = t.edge();
        sum += e;
        above += e > 0;
        s.volume += t.qty;
        s.max_edge = std::max(s.max_edge, e);
        s.min_edge = std::min(s.min_edge, e);
    }
    s.mean_edge = sum / s.n;
    s.pct_above_fv = above / s.n * 100;
    return s;
}

namespace {

const char* const GREEN = "#00d4aa";
const char* const RED = "#ff6b6b";
const char* const GOLD = "#ffd166";

// One chart area with a linear data->pixel mapping, grid and axis labels.
struct Panel {
    std::FILE* f;
    double x0, y0, w, h, xmin, xmax, ymin, ymax;

    Panel(std::FILE* file, double ax, double ay, double pw, double ph, std::string title, const char* xl,
          const char* yl, double xa, double xb, double ya, double yb)
        : f(file), x0(ax), y0(ay), w(pw), h(ph) {
        if (xb <= xa) { xa -= 0.5; xb += 0.5; }
        const double pad = (yb - ya) * 0.08;
        if (yb <= ya) { ya -= 0.5; yb += 0.5; } else { ya -= pad; yb += pad; }
        xmin = xa; xmax = xb; ymin = ya; ymax = yb;
        std::fprintf(f, "<rect x='%g' y='%g' width='%g' height='%g' fill='#161922' stroke='#1e2130'/>\n", x0, y0, w, h);
        for (int i = 0; i <= 4; ++i) {
            const double xv = xmin + (xmax - xmin) * i / 4, yv = ymin + (ymax - ymin) * i / 4;
            std::fprintf(f, "<line x1='%g' y1='%g' x2='%g' y2='%g' stroke='#1e2130' stroke-dasharray='4 3'/>\n", X(xv), y0,
                         X(xv), y0 + h);
            std::fprintf(f, "<line x1='%g' y1='%g' x2='%g' y2='%g' stroke='#1e2130' stroke-dasharray='4 3'/>\n", x0, Y(yv),
                         x0 + w, Y(yv));
            std::fprintf(f, "<text x='%g' y='%g' fill='#e0e0e0' font-size='10' text-anchor='middle'>%.4g</text>\n", X(xv),
                         y0 + h + 14, xv);
            std::fprintf(f, "<text x='%g' y='%g' fill='#e0e0e0' font-size='10' text-anchor='end'>%.4g</text>\n", x0 - 5,
                         Y(yv) + 3, yv);
        }
        std::fprintf(f, "<text x='%g' y='%g' fill='#e0e0e0' font-size='13' text-anchor='middle'>%s</text>\n", x0 + w / 2,
                     y0 - 8, title.c_str());
        std::fprintf(f, "<text x='%g' y='%g' fill='#e0e0e0' font-size='11' text-anchor='middle'>%s</text>\n", x0 + w / 2,
                     y0 + h + 32, xl);
        std::fprintf(f, "<text transform='translate(%g %g) rotate(-90)' fill='#e0e0e0' font-size='11' text-anchor='middle'>%s</text>\n",
                     x0 - 48, y0 + h / 2, yl);
    }
    double X(double x) const { return x0 + (x - xmin) / (xmax - xmin) * w; }
    double Y(double y) const { return y0 + h - (y - ymin) / (ymax - ymin) * h; }

    void line(const std::vector<double>& xs, const std::vector<double>& ys, const char* col, bool dashed = false) const {
        std::fprintf(f, "<polyline fill='none' stroke='%s' stroke-width='2'%s points='", col,
                     dashed ? " stroke-dasharray='6 4'" : "");
        for (std::size_t i = 0; i < xs.size(); ++i) std::fprintf(f, "%g,%g ", X(xs[i]), Y(ys[i]));
        std::fprintf(f, "'/>\n");
    }
    void hline(double y, const char* col, const char* dash = "6 4") const {
        std::fprintf(f, "<line x1='%g' y1='%g' x2='%g' y2='%g' stroke='%s' stroke-dasharray='%s'/>\n", x0, Y(y), x0 + w,
                     Y(y), col, dash);
    }
    void legend(int row, const char* col, const std::string& text) const {
        std::fprintf(f, "<rect x='%g' y='%g' width='10' height='10' fill='%s'/><text x='%g' y='%g' fill='#e0e0e0' font-size='10'>%s</text>\n",
                     x0 + 8, y0 + 8 + row * 15, col, x0 + 22, y0 + 17 + row * 15, text.c_str());
    }
};

void bars(const Panel& p, const std::vector<double>& v, const char* col) {
    if (v.empty()) return;
    double lo = *std::min_element(v.begin(), v.end()), hi = *std::max_element(v.begin(), v.end());
    if (hi == lo) { lo -= 0.5; hi += 0.5; }
    int cnt[12] = {};
    for (double x : v) cnt[std::min(11, int((x - lo) / (hi - lo) * 12))]++;
    for (int i = 0; i < 12; ++i) {
        const double a = lo + (hi - lo) * i / 12, b = lo + (hi - lo) * (i + 1) / 12;
        std::fprintf(p.f, "<rect x='%g' y='%g' width='%g' height='%g' fill='%s' fill-opacity='0.8'/>\n", p.X(a),
                     p.Y(cnt[i]), p.X(b) - p.X(a), p.Y(0) - p.Y(cnt[i]), col);
    }
}

std::string fmt(const char* f, double a) {
    char b[96];
    std::snprintf(b, sizeof b, f, a);
    return b;
}

}  // namespace

bool write_analytics_svg(const ContractBook& book, double r, double sigma, const char* path) {
    const auto& tr = book.trades();
    if (tr.empty()) return false;
    std::FILE* f = std::fopen(path, "w");
    if (!f) return false;

    const std::size_t n = tr.size();
    std::vector<double> xs(n), price(n), fv(n), edge(n), cum(n), ivx, ivy;
    double c = 0;
    for (std::size_t i = 0; i < n; ++i) {
        xs[i] = double(i);
        price[i] = tr[i].price;
        fv[i] = tr[i].fair_value;
        edge[i] = tr[i].edge();
        cum[i] = (c += edge[i]);
        const double iv = implied_vol(tr[i].price, tr[i].spot_at_trade, book.spec().strike, book.spec().expiry, r,
                                      book.spec().type);
        if (!std::isnan(iv)) { ivx.push_back(double(i)); ivy.push_back(iv * 100); }
    }
    auto range = [](const std::vector<double>& a, const std::vector<double>& b, double& lo, double& hi) {
        lo = std::min(*std::min_element(a.begin(), a.end()), *std::min_element(b.begin(), b.end()));
        hi = std::max(*std::max_element(a.begin(), a.end()), *std::max_element(b.begin(), b.end()));
    };
    const SessionStats st = session_stats(tr);
    const double xmax = double(n - 1);

    std::fprintf(f, "<svg xmlns='http://www.w3.org/2000/svg' width='1400' height='900' font-family='sans-serif'>\n"
                    "<rect width='1400' height='900' fill='#0f1117'/>\n"
                    "<text x='700' y='30' fill='#e0e0e0' font-size='16' text-anchor='middle'>Session Analytics — %s  |  "
                    "%zu trades  %llu contracts  Mean edge: %+.4f</text>\n",
                 book.symbol().c_str(), st.n, st.volume, st.mean_edge);

    double lo, hi;
    range(price, fv, lo, hi);
    Panel p0(f, 90, 80, 560, 340, "Trade Price vs Black-Scholes Fair Value", "Trade #", "Price ($)", 0, xmax, lo, hi);
    p0.line(xs, fv, RED, true);
    p0.line(xs, price, GREEN);
    p0.legend(0, GREEN, "Trade price");
    p0.legend(1, RED, "Fair value (BS)");

    double elo = *std::min_element(edge.begin(), edge.end()), ehi = *std::max_element(edge.begin(), edge.end());
    Panel p1(f, 790, 80, 560, 340, "Trade Edge Distribution (Price − Fair Value)", "Edge ($)", "Count", std::min(elo, 0.0),
             std::max(ehi, 0.0), 0, double(n));
    std::vector<double> pos, neg;
    for (double e : edge) (e >= 0 ? pos : neg).push_back(e);
    bars(p1, pos, GREEN);
    bars(p1, neg, RED);
    p1.legend(0, GREEN, "Above FV (seller edge)");
    p1.legend(1, RED, "Below FV (buyer edge)");
    p1.legend(2, GOLD, "Mean edge: " + fmt("%+.4f", st.mean_edge));

    Panel p2(f, 90, 530, 560, 340, "Cumulative Edge Over Session", "Trade #", "Cumulative Edge ($)", 0, xmax,
             std::min(*std::min_element(cum.begin(), cum.end()), 0.0), std::max(*std::max_element(cum.begin(), cum.end()), 0.0));
    p2.hline(0, "white");
    p2.line(xs, cum, GOLD);
    p2.legend(0, GOLD, "Cumulative edge");

    Panel p3(f, 790, 530, 560, 340, "Implied Vol of Each Trade", "Trade #", "Implied Vol (%)", 0, xmax,
             ivy.empty() ? sigma * 100 - 1 : std::min(*std::min_element(ivy.begin(), ivy.end()), sigma * 100),
             ivy.empty() ? sigma * 100 + 1 : std::max(*std::max_element(ivy.begin(), ivy.end()), sigma * 100));
    if (!ivy.empty()) {
        for (std::size_t i = 0; i < ivx.size(); ++i)
            std::fprintf(f, "<circle cx='%g' cy='%g' r='4' fill='%s'/>\n", p3.X(ivx[i]), p3.Y(ivy[i]), GREEN);
        double m = 0;
        for (double v : ivy) m += v;
        m /= double(ivy.size());
        p3.hline(sigma * 100, RED);
        p3.hline(m, GOLD, "2 3");
        p3.legend(0, GREEN, "Trade IV");
        p3.legend(1, RED, "Model σ (" + fmt("%.0f", sigma * 100) + "%)");
        p3.legend(2, GOLD, "Mean trade IV (" + fmt("%.1f", m) + "%)");
    }
    std::fprintf(f, "</svg>\n");
    return std::fclose(f) == 0;
}

}  // namespace oms

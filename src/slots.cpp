#include "slots.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace peek {
    namespace {

        constexpr double EPS = 1e-6;

        double clampReveal(double reveal, double w, double h) {
            const double maxReveal = std::max(1.0, std::min(w, h) / 2.0);
            if (!std::isfinite(reveal))
                return std::min(56.0, maxReveal);
            return std::clamp(reveal, 1.0, maxReveal);
        }

        // Keeps at least `reveal` px (or the whole window, if smaller) inside [lo, hi].
        double clampAxis(double pos, double size, double lo, double hi, double reveal) {
            const double visible = std::min(reveal, size);
            const double minPos  = lo - size + visible;
            const double maxPos  = hi - visible;
            if (minPos >= maxPos)
                return (lo + hi - size) / 2.0;
            return std::clamp(pos, minPos, maxPos);
        }

        double clockwiseKey(const WindowBox& w, const Rect& mon) {
            const double halfW = mon.w / 2.0;
            const double halfH = mon.h / 2.0;
            const double dx    = (w.cx - (mon.x + halfW)) / std::max(EPS, halfW);
            const double dy    = (w.cy - (mon.y + halfH)) / std::max(EPS, halfH);
            const double angle = std::atan2(dy, dx);

            // Screen coords have y down. -135 deg is the top-left direction.
            constexpr double START = -3.0 * std::numbers::pi / 4.0;
            double           key   = std::fmod(angle - START, 2.0 * std::numbers::pi);
            if (key < 0)
                key += 2.0 * std::numbers::pi;
            return key;
        }

        struct SSortedWindow {
            std::size_t    original = 0;
            const WindowBox* box     = nullptr;
            double         key      = 0;
        };

        Placement centerOnEdge(Edge edge, const Rect& mon, const WindowBox& w, double reveal, std::size_t slot) {
            Placement p{.id = w.id, .edge = edge, .slot = slot};
            switch (edge) {
                case Edge::Top:
                    p.x = mon.x + (mon.w - w.w) / 2.0;
                    p.y = mon.y + reveal - w.h;
                    break;
                case Edge::Right:
                    p.x = mon.x + mon.w - reveal;
                    p.y = mon.y + (mon.h - w.h) / 2.0;
                    break;
                case Edge::Bottom:
                    p.x = mon.x + (mon.w - w.w) / 2.0;
                    p.y = mon.y + mon.h - reveal;
                    break;
                case Edge::Left:
                    p.x = mon.x + reveal - w.w;
                    p.y = mon.y + (mon.h - w.h) / 2.0;
                    break;
            }
            return p;
        }

        Edge nearestEdge(const Rect& mon, const WindowBox& w) {
            const double left   = w.cx - mon.x;
            const double right  = mon.x + mon.w - w.cx;
            const double top    = w.cy - mon.y;
            const double bottom = mon.y + mon.h - w.cy;

            Edge   edge = Edge::Top;
            double best = top;
            if (right < best) {
                best = right;
                edge = Edge::Right;
            }
            if (bottom < best) {
                best = bottom;
                edge = Edge::Bottom;
            }
            if (left < best) {
                edge = Edge::Left;
            }
            return edge;
        }

    } // namespace

    std::vector<Placement> computeSlots(Rect monitor, double revealRaw, std::span<const WindowBox> windows) {
        const std::size_t N = windows.size();
        if (N == 0 || monitor.w <= 0 || monitor.h <= 0)
            return {};

        const double reveal = clampReveal(revealRaw, monitor.w, monitor.h);
        const double W      = monitor.w;
        const double H      = monitor.h;
        const double P      = 2.0 * (W + H);

        std::vector<Placement> result(N);

        if (N == 1) {
            const auto& w   = windows.front();
            const auto  edge = nearestEdge(monitor, w);
            auto        p    = centerOnEdge(edge, monitor, w, reveal, 0);
            p.x              = clampAxis(p.x, w.w, monitor.x, monitor.x + W, reveal);
            p.y              = clampAxis(p.y, w.h, monitor.y, monitor.y + H, reveal);
            result.front()   = p;
            return result;
        }

        std::vector<SSortedWindow> sorted;
        sorted.reserve(N);
        for (std::size_t i = 0; i < N; ++i)
            sorted.push_back({.original = i, .box = &windows[i], .key = clockwiseKey(windows[i], monitor)});

        std::stable_sort(sorted.begin(), sorted.end(), [](const SSortedWindow& a, const SSortedWindow& b) {
            if (std::abs(a.key - b.key) > 1e-9)
                return a.key < b.key;
            if (std::abs(a.box->cy - b.box->cy) > 1e-9)
                return a.box->cy < b.box->cy;
            return a.box->cx < b.box->cx;
        });

        const double L = P / static_cast<double>(N);

        for (std::size_t i = 0; i < N; ++i) {
            const auto&  w       = *sorted[i].box;
            const double slotEnd = static_cast<double>(i + 1) * L;
            const double slotMid = static_cast<double>(i) * L + L / 2.0;

            Placement p{.id = w.id, .slot = i};

            if (slotMid < W) {
                p.edge = Edge::Top;
                p.y    = monitor.y + reveal - w.h;
                if (w.w <= L)
                    p.x = monitor.x + slotMid - w.w / 2.0;
                else
                    p.x = monitor.x + slotEnd - w.w;
            } else if (slotMid < W + H) {
                p.edge = Edge::Right;
                p.x    = monitor.x + W - reveal;
                const double localMid = slotMid - W;
                if (w.h <= L)
                    p.y = monitor.y + localMid - w.h / 2.0;
                else
                    p.y = monitor.y + slotEnd - W - w.h;
            } else if (slotMid < 2.0 * W + H) {
                p.edge = Edge::Bottom;
                p.y    = monitor.y + H - reveal;
                const double localEnd = slotEnd - (W + H);
                if (w.w <= L)
                    p.x = monitor.x + W - localEnd + L / 2.0 - w.w / 2.0;
                else
                    p.x = monitor.x + W - localEnd;
            } else {
                p.edge = Edge::Left;
                p.x    = monitor.x + reveal - w.w;
                const double localEnd = slotEnd - (2.0 * W + H);
                if (w.h <= L)
                    p.y = monitor.y + H - localEnd + L / 2.0 - w.h / 2.0;
                else
                    p.y = monitor.y + H - localEnd;
            }

            p.x = clampAxis(p.x, w.w, monitor.x, monitor.x + W, reveal);
            p.y = clampAxis(p.y, w.h, monitor.y, monitor.y + H, reveal);

            result[sorted[i].original] = p;
        }

        return result;
    }

} // namespace peek

#pragma once

#include <cstddef>
#include <span>
#include <vector>

namespace peek {

    struct Rect {
        double x = 0;
        double y = 0;
        double w = 0;
        double h = 0;
    };

    struct WindowBox {
        std::size_t id = 0;
        double      cx = 0; // current center, global coords
        double      cy = 0;
        double      w  = 0;
        double      h  = 0;
    };

    enum class Edge : unsigned char {
        Top = 0,
        Right,
        Bottom,
        Left,
    };

    struct Placement {
        std::size_t id   = 0;
        double      x    = 0;
        double      y    = 0;
        Edge        edge = Edge::Top;
        std::size_t slot = 0;
    };

    // Pure function, no Hyprland dependency.
    // Returns placements in the same order as the input windows.
    std::vector<Placement> computeSlots(Rect monitor, double reveal, std::span<const WindowBox> windows);

} // namespace peek

/* -*- mode: c++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 *
 * Copyright (C) 2026 Marco Craveiro <marco.craveiro@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation; either version 3 of the License, or (at your option) any later
 * version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program; if not, write to the Free Software Foundation, Inc., 51
 * Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 *
 */
#include "hedgr.ui/render/surface_plot.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <limits>

namespace hedgr::ui::render {

namespace state = hedgr::model::state;

namespace {

/**
 * @brief The value a gap at @p at is drawn at, from the quoted points of one
 * line through it: linear between the nearest quoted neighbours either side,
 * or the nearest one when the gap is at an end.
 *
 * @p value_of reads the line's @p count points; NaN when none is quoted.
 */
template <typename Read>
double interpolate_line(std::size_t at, std::size_t count, Read value_of) {
    std::size_t before = at;
    while (before > 0 && !std::isfinite(value_of(before - 1)))
        --before;
    std::size_t after = at + 1;
    while (after < count && !std::isfinite(value_of(after)))
        ++after;
    const bool has_before = before > 0;
    const bool has_after = after < count;
    if (has_before && has_after) {
        const auto left = before - 1;
        const auto share = static_cast<double>(at - left)
            / static_cast<double>(after - left);
        return value_of(left) + share * (value_of(after) - value_of(left));
    }
    if (has_before)
        return value_of(before - 1);
    if (has_after)
        return value_of(after);
    return std::numeric_limits<double>::quiet_NaN();
}

/**
 * @brief Gives every gap of the sheet a finite value, and marks it.
 *
 * Along its row first, because a smile is the line a volatility is quoted
 * on; down its column when the whole row is unquoted; the low end of the
 * scale when the sheet has nothing to borrow from.
 */
void fill_gaps(surface_plot& plot, std::size_t columns, std::size_t rows) {
    const auto& quoted = plot.zs;
    std::vector<double> drawn = quoted;
    plot.gap.assign(quoted.size(), 0);
    plot.gaps = 0;
    for (std::size_t at = 0; at < rows; ++at) {
        for (std::size_t column = 0; column < columns; ++column) {
            const auto vertex = at * columns + column;
            if (std::isfinite(quoted[vertex]))
                continue;
            ++plot.gaps;
            plot.gap[vertex] = 1;
            auto value = interpolate_line(column, columns,
                [&](std::size_t c) { return quoted[at * columns + c]; });
            if (!std::isfinite(value))
                value = interpolate_line(at, rows,
                    [&](std::size_t r) { return quoted[r * columns + column]; });
            drawn[vertex] = std::isfinite(value) ? value : plot.low;
        }
    }
    plot.zs = std::move(drawn);
}

}

bool update_surface_plot(surface_plot& plot, const surface_plot_key& key,
    const state::surface_row& row, const state::surface_table& surfaces) {
    if (plot.builds != 0 && plot.key == key)
        return false;
    plot.key = key;
    ++plot.builds;
    plot.x_count = 0;
    plot.y_count = 0;
    plot.low = 0.0;
    plot.high = 0.0;
    plot.gap.clear();
    plot.gaps = 0;
    if (!row.complete())
        return true;

    /*
     * Which sheet of the grid is drawn. A surface with one block per expiry -
     * every FX surface, and an IR cap surface - is drawn strikes across. An IR
     * swaption surface is a cube, and a swaption desk reads it as expiry by
     * term at one strike level, so its terms run across and the strike level
     * is the key's.
     */
    const bool by_term = row.layers() > 1;
    const auto strike = std::min(key.strike_index,
        row.columns == 0 ? std::size_t{0} : row.columns - 1);
    const auto columns = by_term ? row.layers() : row.columns;
    const auto rows = row.rows;
    plot.x_count = columns;
    plot.y_count = rows;
    plot.x_title = by_term ? "Term" : "Strike";
    plot.y_title = "Expiry";

    const auto vertices = columns * rows;
    plot.xs.resize(vertices);
    plot.ys.resize(vertices);
    plot.zs.resize(vertices);
    auto low = std::numeric_limits<double>::max();
    auto high = std::numeric_limits<double>::lowest();
    for (std::size_t at = 0; at < rows; ++at) {
        for (std::size_t column = 0; column < columns; ++column) {
            const auto vertex = at * columns + column;
            const auto value = by_term ? row.at(at, column, strike)
                                       : row.at(at, 0, column);
            plot.xs[vertex] = static_cast<double>(column);
            plot.ys[vertex] = static_cast<double>(at);
            plot.zs[vertex] = value;
            /* The colour scale spans the sheet, and only values it can draw. */
            if (std::isfinite(value)) {
                low = std::min(low, value);
                high = std::max(high, value);
            }
        }
    }
    if (low > high) {
        low = 0.0;
        high = 0.0;
    }
    plot.low = low;
    plot.high = high;
    fill_gaps(plot, columns, rows);

    /*
     * The plot library colours a vertex at (z - low) / (high - low), which is
     * NaN on a flat sheet - one quote, or none - and reads its colormap out of
     * bounds just as a NaN height does. A flat sheet gets a scale around it.
     */
    if (plot.high <= plot.low) {
        const auto pad = std::max(std::abs(plot.low) * 0.01, 1e-6);
        plot.low -= pad;
        plot.high += pad;
    }

    /*
     * The axis ticks are the grid's own labels: a strike is a name, not a
     * number, so the coordinate is its position and the label is what the
     * blueprint called it. The text is copied because the plot library keeps
     * the pointers for as long as it draws, and a rebuild may replace the axis.
     */
    const auto& across = surfaces.axis(by_term ? row.term_axis : row.strike_axis);
    const auto& expiries = surfaces.axis(row.expiry_axis);
    plot.x_at.resize(columns);
    plot.x_text.resize(columns);
    for (std::size_t column = 0; column < columns; ++column) {
        plot.x_at[column] = static_cast<double>(column);
        const auto name = column < across.pillars.size()
            ? std::string_view{across.pillars[column]}
            : std::string_view{};
        plot.x_text[column]
            = by_term ? std::string{name} : short_strike_label(name);
    }
    const auto& strike_names = surfaces.axis(row.strike_axis).pillars;
    plot.strike_text.clear();
    for (const auto& name : strike_names)
        plot.strike_text.push_back(short_strike_label(name));
    plot.strike_labels.clear();
    for (const auto& text : plot.strike_text)
        plot.strike_labels.push_back(text.c_str());
    plot.y_at.resize(rows);
    plot.y_text.resize(rows);
    for (std::size_t at = 0; at < rows; ++at) {
        plot.y_at[at] = static_cast<double>(at);
        plot.y_text[at] = at < expiries.pillars.size()
            ? expiries.pillars[at]
            : std::string{};
    }
    plot.x_labels.resize(columns);
    for (std::size_t column = 0; column < columns; ++column)
        plot.x_labels[column] = plot.x_text[column].c_str();
    plot.y_labels.resize(rows);
    for (std::size_t at = 0; at < rows; ++at)
        plot.y_labels[at] = plot.y_text[at].c_str();
    return true;
}

int format_volatility(double value, char* buffer, int size, bool normal) {
    const auto room = static_cast<std::size_t>(size);
    if (!std::isfinite(value))
        return std::snprintf(buffer, room, "none");
    return normal ? std::snprintf(buffer, room, "%.1f bp", value * 1e4)
                  : std::snprintf(buffer, room, "%.2f%%", value * 100.0);
}

bool is_normal_volatility(std::string_view type) {
    const auto same = [&](std::string_view name) {
        return std::ranges::equal(type, name, [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) == b;
        });
    };
    return same("nvol") || same("normal");
}

ImPlot3DQuat orbit_surface(const ImPlot3DQuat& rotation, ImVec2 delta) {
    constexpr float per_pixel = 3.1415f / 180.0f;
    const auto up = rotation * ImPlot3DPoint(0.0f, 0.0f, 1.0f);
    const ImPlot3DPoint axis(0.0f, 0.0f, up.z < 0.0f ? -1.0f : 1.0f);
    const ImPlot3DQuat tilt(delta.y * per_pixel, ImPlot3DPoint(1.0f, 0.0f, 0.0f));
    const ImPlot3DQuat spin(delta.x * per_pixel, axis);
    auto turned = tilt * rotation * spin;
    turned.Normalize();
    return turned;
}

std::string short_strike_label(std::string_view name) {
    /* DEL/<delta type>/<Put|Call>/<delta>, exactly four parts. */
    std::vector<std::string_view> parts;
    for (std::size_t start = 0;;) {
        const auto slash = name.find('/', start);
        parts.push_back(name.substr(start, slash - start));
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    if (parts.size() != 4 || parts[0] != "DEL" || parts[3].empty()
        || (parts[2] != "Put" && parts[2] != "Call"))
        return std::string{name};
    return std::string{parts[3]} + "\u0394" + (parts[2] == "Put" ? "P" : "C");
}

namespace {

/** @brief The extent on screen of a box of @p scale at one pixel a unit. */
ImVec2 seen_extent(const ImPlot3DPoint& scale, const ImPlot3DQuat& rotation) {
    double width = 0.0;
    double height = 0.0;
    for (int corner = 0; corner < 8; ++corner) {
        const ImPlot3DPoint at((corner & 1 ? 0.5 : -0.5) * scale.x,
            (corner & 2 ? 0.5 : -0.5) * scale.y,
            (corner & 4 ? 0.5 : -0.5) * scale.z);
        const auto seen = rotation * at;
        width = std::max(width, 2.0 * std::abs(seen.x));
        height = std::max(height, 2.0 * std::abs(seen.y));
    }
    return {static_cast<float>(width), static_cast<float>(height)};
}

}

surface_box fit_surface_box(ImVec2 area, const ImPlot3DQuat& rotation) {
    surface_box box;
    if (area.x <= 0.0f || area.y <= 0.0f)
        return box;

    /*
     * The floor's length whose box, seen at the rotation, is the shape of the
     * area - a longer floor also lifts the box's far edge, so the shape is
     * found by looking rather than by the area's ratio alone. A tall area
     * keeps the cube, and the floor stops at 3.5 times the height so a very
     * wide window does not flatten the surface into a strip.
     */
    constexpr double longest = 3.5;
    const double wanted = static_cast<double>(area.x / area.y);
    double floor = 1.0;
    for (double trial = 1.0; trial <= longest + 1e-9; trial += 0.05) {
        const auto seen = seen_extent({trial, trial, 1.0}, rotation);
        if (seen.y <= 0.0f || seen.x / seen.y > wanted)
            break;
        floor = trial;
    }
    box.scale = ImPlot3DPoint(floor, floor, 1.0);

    const auto seen = seen_extent(box.scale, rotation);
    if (seen.x <= 0.0f || seen.y <= 0.0f)
        return box;
    /* The tick labels and axis titles sit outside the box. */
    constexpr double filled = 0.82;
    const double fits = std::min(filled * area.x / seen.x,
        filled * area.y / seen.y);
    const double library = std::min(area.x, area.y) / 1.8;
    box.view_factor = static_cast<float>(fits / library);
    return box;
}

}

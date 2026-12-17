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
#include <cmath>
#include <limits>

namespace hedgr::ui::render {

namespace state = hedgr::model::state;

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
        plot.x_text[column] = column < across.pillars.size()
            ? across.pillars[column]
            : std::string{};
    }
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

}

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
#ifndef HEDGR_UI_RENDER_SURFACE_PLOT_HPP
#define HEDGR_UI_RENDER_SURFACE_PLOT_HPP

#include "hedgr.model/state/surface_table.hpp"
#include "hedgr.ui/export.hpp"
#include "imgui.h"
#include "implot3d.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hedgr::ui::render {

/**
 * @brief What a surface plot answers, so it is rebuilt only when it moved.
 *
 * The surface's stamp is the table's own, and the instant travels with it
 * because a republish at the same stamp is still a new surface. A view that
 * changed neither is the view already drawn.
 */
struct surface_plot_key final {
    std::uint64_t version = 0;
    std::int64_t as_of_ns = 0;

    /** @brief The strike level whose expiry by term sheet an IR cube draws. */
    std::size_t strike_index = 0;

    [[nodiscard]] bool operator==(const surface_plot_key&) const = default;
};

/**
 * @brief A surface as the 3D plot library wants it, kept between frames.
 *
 * The plot library takes three flat arrays - one coordinate per vertex, each
 * grid of @c x_count by @c y_count vertices - so the grid is flattened once,
 * when the surface changes, and not on every frame. The axes are categorical
 * (a strike is "25D", an expiry is "3M"), so the coordinates are positions on
 * the grid and the labels ride beside them as the axis ticks.
 *
 * The values stay row-major with the expiry varying slowest, which is the
 * orientation the deployment published them in: a reader who has seen the
 * table and a reader who has seen the plot are looking at the same thing.
 */
struct surface_plot final {
    /** @brief What the plot answers, valid once @c builds is above zero. */
    surface_plot_key key;

    /** @brief The vertices' strike coordinate, one per grid point. */
    std::vector<double> xs;

    /** @brief The vertices' expiry coordinate, one per grid point. */
    std::vector<double> ys;

    /**
     * @brief The volatility at each grid point, row-major, always finite.
     *
     * The mesh cannot have a hole, and the plot library reads its colour
     * scale out of bounds at a NaN, so a cell the deployment published no
     * quote for is drawn at a value interpolated from its quoted neighbours
     * and marked in @c gap.
     */
    std::vector<double> zs;

    /** @brief Whether each grid point is a gap drawn interpolated; row-major. */
    std::vector<std::uint8_t> gap;

    /** @brief How many grid points are gaps. */
    std::size_t gaps = 0;

    /** @brief What the axes across and deep are: strikes or terms, expiries. */
    const char* x_title = "Strike";
    const char* y_title = "Expiry";

    /** @brief Where each label across (a strike, or an IR term) sits. */
    std::vector<double> x_at;
    std::vector<std::string> x_text;
    std::vector<const char*> x_labels;

    /**
     * @brief Every strike's short name, in the grid's order, whichever axis
     * runs across: the smile reads them, and a swaption cube draws terms
     * across while its smile still runs over the strike levels.
     */
    std::vector<std::string> strike_text;
    std::vector<const char*> strike_labels;

    /** @brief Where each expiry label sits on the y axis. */
    std::vector<double> y_at;
    std::vector<std::string> y_text;
    std::vector<const char*> y_labels;

    /** @brief The sheet's shape: strikes (or IR terms) across, expiries deep. */
    std::size_t x_count = 0;
    std::size_t y_count = 0;

    /** @brief The range of the grid, for the plot's colour scale. */
    double low = 0.0;
    double high = 0.0;

    /** @brief How many times it has been rebuilt. */
    std::uint64_t builds = 0;
};

/**
 * @brief Rebuilds @p plot when @p key differs from the one it answers.
 *
 * A grid whose value count does not match its shape is not plotted: drawing a
 * missing tail as zero volatility would put a cliff in a surface the
 * deployment never stated. A cell the deployment published no quote for is
 * NaN, and stays NaN in the sheet rather than becoming a number.
 *
 * An FX surface, or an IR surface with one term, draws strikes across. An IR
 * cube draws terms across at the key's strike level.
 *
 * @return whether it rebuilt.
 */
HEDGR_UI_EXPORT bool update_surface_plot(surface_plot& plot,
    const surface_plot_key& key,
    const hedgr::model::state::surface_row& row,
    const hedgr::model::state::surface_table& surfaces);

/**
 * @brief One volatility as a desk reads it, into @p buffer.
 *
 * A normal (nvol) IR volatility is an absolute rate move, read in basis
 * points; an FX or lognormal volatility is relative, read in percent. A cell
 * the deployment published no quote for says "none" rather than a number.
 *
 * @return what @c snprintf returns.
 */
HEDGR_UI_EXPORT int format_volatility(double value, char* buffer, int size,
    bool normal);

/**
 * @brief @p rotation turned by a drag of @p delta pixels, as ImPlot3D turns
 * it on its own right-drag: across orbits the box about its vertical axis,
 * up and down tilts it towards or away from the reader, a degree a pixel.
 *
 * ImPlot3D 0.4 rotates on the right button and pans on the left, and a pan
 * slides the surface out through its own axes. The surface window turns the
 * left drag into this orbit instead, which is the gesture a reader reaches
 * for first.
 */
[[nodiscard]] HEDGR_UI_EXPORT ImPlot3DQuat orbit_surface(
    const ImPlot3DQuat& rotation, ImVec2 delta);

/** @brief The shape of the box a surface is drawn in, and how large. */
struct surface_box final {
    /** @brief The box's size along strike, expiry and volatility. */
    ImPlot3DPoint scale{1.0, 1.0, 1.0};

    /** @brief ImPlot3D's ViewScaleFactor that fills the area with it. */
    float view_factor = 1.0f;
};

/**
 * @brief The box a surface is drawn in, for a plot area of @p area pixels,
 * seen at @p rotation.
 *
 * ImPlot3D sizes a unit cube to the area's shorter side, leaving room for any
 * rotation, so a wide window draws a tall cube with empty space either side.
 * A wide area instead gets a box whose floor - strikes and expiries - is
 * stretched in step with the area's shape, up to a limit, while volatility
 * keeps its height. The box is then sized so that, seen at @p rotation, its
 * corners fill the area less a margin for the axis labels. The window passes
 * the plot's starting rotation, so the size holds still while a reader
 * turns the box.
 */
[[nodiscard]] HEDGR_UI_EXPORT surface_box fit_surface_box(ImVec2 area,
    const ImPlot3DQuat& rotation);

/**
 * @brief A strike's name as a desk writes it on an axis: "DEL/PaSpot/Put/25"
 * is "25\u0394P", a call "25\u0394C". The delta type is left out because the
 * window's header states it once for the whole surface; any other name -
 * "ATM", an absolute strike, an IR strike level - is returned as it is.
 */
[[nodiscard]] HEDGR_UI_EXPORT std::string short_strike_label(
    std::string_view name);

/**
 * @brief Whether a blueprint's volatility type is normal (an absolute rate
 * move, read in basis points): "nvol" or "normal", in any case.
 */
[[nodiscard]] HEDGR_UI_EXPORT bool is_normal_volatility(std::string_view type);

}

#endif

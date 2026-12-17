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

#include "hedgr.model/state/surface_table.hpp"
#include "hedgr.ui/render/surface_plot.hpp"
#include <catch2/catch_all.hpp>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace {

namespace state = hedgr::model::state;
namespace render = hedgr::ui::render;

/** @brief A surface table holding one published grid; its handle and row. */
struct published final {
    state::surface_table surfaces;
    state::surface_handle handle;
    const state::surface_row* row = nullptr;

    published(std::vector<std::string> expiries, std::vector<std::string> strikes,
        std::vector<double> values) {
        handle = surfaces.intern("i", "a", "bp-1");
        surfaces.apply(handle, "EURUSD_SSVI", "EUR", "USD",
            1'760'000'000'000'000'000, std::move(expiries), std::move(strikes),
            std::move(values));
        row = surfaces.get(handle);
    }
};

}

TEST_CASE("the surface plot flattens the grid into the coordinates a plot takes",
    "[surface][plot]") {
    /*
     * Two expiries by three strikes, row-major: the expiry varies slowest. The
     * x coordinate is the strike's position and the y the expiry's, because both
     * are names rather than numbers.
     */
    const published grid({"1M", "2M"}, {"ATM", "25D", "10D"},
        {0.08, 0.09, 0.10, 0.11, 0.12, 0.13});
    REQUIRE(grid.row != nullptr);
    render::surface_plot plot;
    CHECK(render::update_surface_plot(plot,
        {.version = grid.surfaces.version(grid.handle),
            .as_of_ns = grid.row->as_of_ns},
        *grid.row, grid.surfaces));

    REQUIRE(plot.x_count == 3);
    REQUIRE(plot.y_count == 2);
    REQUIRE(plot.xs.size() == 6);
    CHECK(plot.xs[0] == 0.0);
    CHECK(plot.xs[1] == 1.0);
    CHECK(plot.xs[2] == 2.0);
    CHECK(plot.xs[3] == 0.0);
    CHECK(plot.ys[0] == 0.0);
    CHECK(plot.ys[3] == 1.0);
    CHECK(plot.zs[0] == 0.08);
    CHECK(plot.zs[2] == 0.10);
    CHECK(plot.zs[3] == 0.11);
    CHECK(plot.zs[5] == 0.13);
    CHECK(plot.low == 0.08);
    CHECK(plot.high == 0.13);

    /* The axis ticks are the names the blueprint stated, in the grid's order. */
    CHECK(plot.x_text
        == std::vector<std::string>{"ATM", "25D", "10D"});
    CHECK(plot.y_text == std::vector<std::string>{"1M", "2M"});
}

TEST_CASE("the surface plot is rebuilt only when the surface moved",
    "[surface][plot]") {
    const published grid({"1M"}, {"ATM"}, {0.08});
    REQUIRE(grid.row != nullptr);
    render::surface_plot plot;
    const render::surface_plot_key key{
        .version = grid.surfaces.version(grid.handle),
        .as_of_ns = grid.row->as_of_ns};
    CHECK(render::update_surface_plot(plot, key, *grid.row, grid.surfaces));
    CHECK(plot.builds == 1);
    CHECK_FALSE(
        render::update_surface_plot(plot, key, *grid.row, grid.surfaces));
    CHECK(plot.builds == 1);

    /* A republish at the same version is still a new surface. */
    CHECK(render::update_surface_plot(plot,
        {.version = key.version, .as_of_ns = key.as_of_ns + 1}, *grid.row,
        grid.surfaces));
    CHECK(plot.builds == 2);
}

TEST_CASE("an incomplete grid is not plotted", "[surface][plot]") {
    /*
     * A grid with fewer values than its shape says is a read that has not
     * finished. Drawing the hole as a zero volatility would put a cliff in a
     * surface the deployment never stated.
     */
    const published grid({"1M", "2M"}, {"ATM", "25D"}, {0.08, 0.09});
    REQUIRE(grid.row != nullptr);
    render::surface_plot plot;
    CHECK(render::update_surface_plot(plot, {.version = 1, .as_of_ns = 0},
        *grid.row, grid.surfaces));
    CHECK(plot.x_count == 0);
    CHECK(plot.y_count == 0);
    CHECK(plot.zs.empty());
}

TEST_CASE("the surface plot's range ignores values that are not finite",
    "[surface][plot]") {
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const published grid({"1M", "2M"}, {"ATM", "25D"}, {nan, 0.09, 0.11, nan});
    REQUIRE(grid.row != nullptr);
    render::surface_plot plot;
    CHECK(render::update_surface_plot(plot, {.version = 1, .as_of_ns = 0},
        *grid.row, grid.surfaces));
    CHECK(plot.low == 0.09);
    CHECK(plot.high == 0.11);
}

TEST_CASE("an IR cube is drawn expiry by term at one strike level",
    "[surface][plot][ir]") {
    /*
     * Two expiries, two terms, three strike levels. A value encodes its own
     * place: expiry in the hundreds, term in the tens, strike in the units.
     */
    state::surface_table surfaces;
    const auto handle = surfaces.intern("i", "a", "bp-ir");
    std::vector<double> values;
    for (int e = 1; e <= 2; ++e)
        for (int t = 1; t <= 2; ++t)
            for (int s = 1; s <= 3; ++s)
                values.push_back(e * 100 + t * 10 + s);
    surfaces.apply_cube(handle, "USD-SWAPTION", "USD", "", 1,
        {"1Y", "2Y"}, {"5Y", "10Y"}, {"-1", "ATM", "+1"}, values);
    const auto* row = surfaces.get(handle);
    REQUIRE(row != nullptr);
    REQUIRE(row->complete());

    render::surface_plot plot;
    render::update_surface_plot(plot,
        {.version = surfaces.version(handle), .strike_index = 1}, *row,
        surfaces);
    CHECK(std::string{plot.x_title} == "Term");
    REQUIRE(plot.x_count == 2);
    REQUIRE(plot.y_count == 2);
    CHECK(plot.x_text == std::vector<std::string>{"5Y", "10Y"});
    /* At ATM, the middle level: expiry 1 term 1, then term 2, then expiry 2. */
    CHECK(plot.zs == std::vector<double>{112, 122, 212, 222});

    /* Another strike level is another sheet of the same cube. */
    CHECK(render::update_surface_plot(plot,
        {.version = surfaces.version(handle), .strike_index = 2}, *row,
        surfaces));
    CHECK(plot.zs == std::vector<double>{113, 123, 213, 223});
}

TEST_CASE("an IR surface with one term is drawn strikes across, gaps kept",
    "[surface][plot][ir]") {
    /* A cap surface: one term, and a cell the deployment published no quote for. */
    const auto gap = std::numeric_limits<double>::quiet_NaN();
    state::surface_table surfaces;
    const auto handle = surfaces.intern("i", "a", "bp-cap");
    surfaces.apply_cube(handle, "USD-SOFR-CAP", "USD", "", 1, {"1Y", "2Y"},
        {"1D"}, {"0.01", "0.02"}, {0.010, gap, 0.012, 0.013});
    const auto* row = surfaces.get(handle);
    REQUIRE(row != nullptr);

    render::surface_plot plot;
    render::update_surface_plot(plot, {.version = surfaces.version(handle)},
        *row, surfaces);
    CHECK(std::string{plot.x_title} == "Strike");
    REQUIRE(plot.x_count == 2);
    /*
     * The plot library reads its colour scale out of bounds at a NaN, so the
     * gap is drawn at its quoted neighbour and marked, and no NaN reaches it.
     */
    CHECK(std::ranges::all_of(plot.zs, [](double v) { return std::isfinite(v); }));
    CHECK(plot.gaps == 1);
    CHECK(plot.gap == std::vector<std::uint8_t>{0, 1, 0, 0});
    CHECK(plot.zs[1] == 0.010);
    CHECK(plot.low == 0.010);
    CHECK(plot.high == 0.013);
}

TEST_CASE("a gap is drawn between its quoted neighbours, or down its column",
    "[surface][plot]") {
    const auto gap = std::numeric_limits<double>::quiet_NaN();
    /* Row one has a gap mid-smile; row two is wholly unquoted. */
    const published grid({"1M", "2M", "3M"}, {"10D", "25D", "ATM"},
        {0.10, gap, 0.20, gap, gap, gap, 0.30, 0.40, 0.50});
    REQUIRE(grid.row != nullptr);
    render::surface_plot plot;
    render::update_surface_plot(plot, {.version = grid.surfaces.version(grid.handle)},
        *grid.row, grid.surfaces);
    CHECK(plot.gaps == 4);
    CHECK(plot.zs[1] == Catch::Approx(0.15));
    CHECK(plot.zs[3] == Catch::Approx(0.20));
    /* Its column holds a quote only below it, so it takes that one. */
    CHECK(plot.zs[4] == Catch::Approx(0.40));
    CHECK(plot.zs[5] == Catch::Approx(0.35));
}

TEST_CASE("a volatility reads in basis points when normal, percent otherwise",
    "[surface][format]") {
    char text[32];
    render::format_volatility(0.0081, text, sizeof(text), true);
    CHECK(std::string{text} == "81.0 bp");
    render::format_volatility(0.0428, text, sizeof(text), false);
    CHECK(std::string{text} == "4.28%");
    render::format_volatility(std::numeric_limits<double>::quiet_NaN(), text,
        sizeof(text), true);
    CHECK(std::string{text} == "none");
}

TEST_CASE("a flat sheet still has a colour scale to draw with",
    "[surface][plot]") {
    /*
     * The plot library divides by (high - low) to colour a vertex, so a sheet
     * with one quote, or none, must not reach it with the two equal.
     */
    const auto gap = std::numeric_limits<double>::quiet_NaN();
    const published one({"1M", "2M"}, {"25D", "ATM"}, {gap, 0.09, gap, gap});
    REQUIRE(one.row != nullptr);
    render::surface_plot plot;
    render::update_surface_plot(plot, {.version = one.surfaces.version(one.handle)},
        *one.row, one.surfaces);
    CHECK(plot.low < plot.high);
    CHECK(plot.low < 0.09);
    CHECK(plot.high > 0.09);
    CHECK(std::ranges::all_of(plot.zs, [](double v) { return v == 0.09; }));

    const published none({"1M"}, {"25D", "ATM"}, {gap, gap});
    REQUIRE(none.row != nullptr);
    render::surface_plot empty;
    render::update_surface_plot(empty, {.version = none.surfaces.version(none.handle)},
        *none.row, none.surfaces);
    CHECK(empty.low < empty.high);
    CHECK(empty.gaps == 2);
    CHECK(std::ranges::all_of(empty.zs, [](double v) { return std::isfinite(v); }));
}

TEST_CASE("a normal volatility type is known in any case", "[surface][format]") {
    CHECK(render::is_normal_volatility("nvol"));
    CHECK(render::is_normal_volatility("NVOL"));
    CHECK(render::is_normal_volatility("Normal"));
    CHECK_FALSE(render::is_normal_volatility("lognormal"));
    CHECK_FALSE(render::is_normal_volatility(""));
}

TEST_CASE("a sideways drag orbits the surface about its vertical axis",
    "[surface][plot][orbit]") {
    /*
     * The box's up direction is what keeps volatility pointing up while the
     * reader walks round the surface: a drag across must leave it where it
     * was, and a drag up or down must tilt it.
     */
    const ImPlot3DQuat start(0.3, ImPlot3DPoint(1.0, 0.0, 0.0));
    const auto up_of = [](const ImPlot3DQuat& q) {
        return q * ImPlot3DPoint(0.0, 0.0, 1.0);
    };
    const auto before = up_of(start);

    const auto across = render::orbit_surface(start, ImVec2(40.0f, 0.0f));
    const auto after_across = up_of(across);
    CHECK(after_across.x == Catch::Approx(before.x).margin(1e-5));
    CHECK(after_across.y == Catch::Approx(before.y).margin(1e-5));
    CHECK(after_across.z == Catch::Approx(before.z).margin(1e-5));
    CHECK_FALSE(across == start);

    const auto tilted = render::orbit_surface(start, ImVec2(0.0f, 40.0f));
    CHECK(up_of(tilted).z != Catch::Approx(before.z).margin(1e-3));
}

TEST_CASE("a delta strike is written as a desk writes it", "[surface][plot][strike]") {
    CHECK(render::short_strike_label("DEL/PaSpot/Put/25") == "25\u0394P");
    CHECK(render::short_strike_label("DEL/Spot/Call/10") == "10\u0394C");
    CHECK(render::short_strike_label("DEL/PaFwd/Put/10") == "10\u0394P");
    /* Anything else is the deployment's own name. */
    CHECK(render::short_strike_label("ATM") == "ATM");
    CHECK(render::short_strike_label("0.03") == "0.03");
    CHECK(render::short_strike_label("+1") == "+1");
    CHECK(render::short_strike_label("DEL/Spot/Straddle/25") == "DEL/Spot/Straddle/25");
    CHECK(render::short_strike_label("DEL/Spot/Put") == "DEL/Spot/Put");
    CHECK(render::short_strike_label("DEL/Spot/Put/25/x") == "DEL/Spot/Put/25/x");
}

TEST_CASE("the surface's strike ticks are the short names", "[surface][plot][strike]") {
    const published grid({"1M"},
        {"DEL/PaSpot/Put/25", "ATM", "DEL/PaSpot/Call/25"}, {0.10, 0.09, 0.11});
    REQUIRE(grid.row != nullptr);
    render::surface_plot plot;
    render::update_surface_plot(plot, {.version = grid.surfaces.version(grid.handle)},
        *grid.row, grid.surfaces);
    const std::vector<std::string> expected{"25\u0394P", "ATM", "25\u0394C"};
    CHECK(plot.x_text == expected);
    CHECK(plot.strike_text == expected);
    REQUIRE(plot.strike_labels.size() == 3);
    CHECK(std::string{plot.strike_labels[0]} == "25\u0394P");
}

namespace {

/** @brief The box's extent on screen, in pixels, as ImPlot3D draws it. */
ImVec2 drawn_extent(const render::surface_box& box, ImVec2 area,
    const ImPlot3DQuat& rotation) {
    const double view = std::min(area.x, area.y) / 1.8 * box.view_factor;
    double width = 0.0;
    double height = 0.0;
    for (int corner = 0; corner < 8; ++corner) {
        const ImPlot3DPoint at((corner & 1 ? 0.5 : -0.5) * box.scale.x,
            (corner & 2 ? 0.5 : -0.5) * box.scale.y,
            (corner & 4 ? 0.5 : -0.5) * box.scale.z);
        const auto seen = rotation * at;
        width = std::max(width, 2.0 * std::abs(seen.x) * view);
        height = std::max(height, 2.0 * std::abs(seen.y) * view);
    }
    return {static_cast<float>(width), static_cast<float>(height)};
}

}

TEST_CASE("a wide window draws a wide box that fills it",
    "[surface][plot][box]") {
    /*
     * The library sizes a cube to the shorter side, which left a wide window
     * mostly empty. The box must use the width as well as the height, and
     * stay inside the area with room for its labels.
     */
    const auto rotation = ImPlot3DQuat::FromElAz(18.0 * 3.14159265 / 180.0,
        -45.0 * 3.14159265 / 180.0);
    const ImVec2 wide(1740.0f, 760.0f);
    const auto box = render::fit_surface_box(wide, rotation);
    CHECK(box.scale.x > 1.5);
    CHECK(box.scale.x == box.scale.y);
    CHECK(box.scale.z == 1.0);
    const auto drawn = drawn_extent(box, wide, rotation);
    CHECK(drawn.x <= wide.x * 0.83f);
    CHECK(drawn.y <= wide.y * 0.83f);
    /* One side or the other is filled, less the labels' margin. */
    CHECK(std::max(drawn.x / wide.x, drawn.y / wide.y) > 0.8f);
    CHECK(drawn.x / wide.x > 0.6f);
}

TEST_CASE("a square or tall window keeps the cube", "[surface][plot][box]") {
    const auto rotation = ImPlot3DQuat::FromElAz(18.0 * 3.14159265 / 180.0,
        -45.0 * 3.14159265 / 180.0);
    for (const auto area : {ImVec2(600.0f, 600.0f), ImVec2(400.0f, 900.0f)}) {
        const auto box = render::fit_surface_box(area, rotation);
        CHECK(box.scale.x == 1.0);
        CHECK(box.scale.y == 1.0);
        const auto drawn = drawn_extent(box, area, rotation);
        CHECK(drawn.x <= area.x * 0.83f);
        CHECK(drawn.y <= area.y * 0.83f);
    }
    /* An area with no room draws the library's own box. */
    const auto none = render::fit_surface_box(ImVec2(0.0f, 0.0f), rotation);
    CHECK(none.view_factor == 1.0f);
}

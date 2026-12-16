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
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program; if not, write to the Free Software Foundation, Inc., 51
 * Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 *
 */
#include "headless_desk.hpp"
#include "hedgr.ui/render/curve_ladder.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

namespace {

namespace model = hedgr::model;
namespace render = hedgr::ui::render;

using hedgr::testing::desk;

/** @brief The newest curve instant the ladder reads, one minute old. */
constexpr std::int64_t curve_at_ns = 1'760'000'000'000'000'000;

/**
 * @brief A desk holding one published curve.
 *
 * The curve is seeded with a single instant, so what the ladder shows is
 * exactly what one whole-curve read said.
 */
struct ladder_desk final {
    hedgr::testing::headless_imgui imgui;
    desk desk;
    model::state::curve_handle curve;

    ladder_desk() {
        curve = hedgr::testing::seed_curve(desk.curves, "i", "a", "curve-key",
            "IR AUD DISCOUNT AUD-AONIA", 1, curve_at_ns);
    }

    [[nodiscard]] std::vector<render::ladder_rung> ladder() {
        const auto& row = *desk.curves.get(curve);
        const auto& axis = desk.curves.axis(row.axis);
        std::vector<render::ladder_rung> rungs(axis.pillars.size());
        render::curve_ladder(row, axis, rungs);
        return rungs;
    }
};

}

TEST_CASE("a ladder reads the curve it is drawn under", "[curve][ladder]") {
    ladder_desk d;

    const auto rungs = d.ladder();

    /* The seeded curve holds ten pillars; the ladder has one row per pillar. */
    REQUIRE(rungs.size() == 10);
    CHECK(std::string{rungs.front().label} == "ON");
    REQUIRE(rungs.front().mid.has_value());
    CHECK(*rungs.front().mid == Catch::Approx(0.038));
    CHECK(rungs.front().at_ns == curve_at_ns);
    for (const auto& rung : rungs)
        CHECK(rung.mid.has_value());
    CHECK(std::string{rungs[9].label} == "30Y");
}

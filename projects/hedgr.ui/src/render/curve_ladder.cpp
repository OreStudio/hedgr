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
#include "hedgr.ui/render/curve_ladder.hpp"

#include <algorithm>
#include <cmath>
#include <span>

namespace hedgr::ui::render {

void curve_ladder(const hedgr::model::state::curve_row& row,
    const hedgr::model::state::curve_axis& axis,
    std::span<ladder_rung> out) {
    const auto pillars = axis.pillars.size();
    const auto rows = std::min(out.size(), pillars);
    const bool has_curve = !row.as_of_ns.empty()
        && row.values.size() == row.as_of_ns.size() * pillars;
    const auto newest_instant
        = row.as_of_ns.empty() ? 0 : row.as_of_ns.size() - 1;

    for (std::size_t i = 0; i < rows; ++i) {
        ladder_rung& rung = out[i];
        rung = ladder_rung{.label = axis.labels[i]};
        if (!has_curve)
            continue;
        const double value = row.values[newest_instant * pillars + i];
        if (std::isfinite(value)) {
            rung.mid = value;
            rung.at_ns = row.as_of_ns[newest_instant];
        }
    }
}

}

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
#include "hedgr.runtime/worker/curve_worker.hpp"
#include "hedgr.runtime/service/curve_mapping.hpp"
#include "ores.logging/logger.hpp"
#include <cstdint>
#include <utility>

namespace hedgr::runtime::worker {

namespace {

namespace transport = hedgr::session::transport;

/** @brief This worker's logger: what a curve read found, and where it failed. */
[[nodiscard]] auto& lg() {
    using namespace ores::logging;
    static auto instance = make_logger("hedgr.runtime.worker.curve_worker");
    return instance;
}

/**
 * @brief How many instants one curve read asks the deployment for.
 *
 * A read is one call, so the ceiling on how many instants it can name is what
 * a window's history control can dial up to. The model keeps whatever arrives
 * up to its own limit.
 */
constexpr std::uint32_t curve_instants = 32;

}

void run_curve_read(hedgr::session::transport::session_link& link,
    const curve_request& request, model::event::event& answer) {
    const auto sets = link.published_curve_sets(request.key, curve_instants);
    if (!sets) {
        answer.message = transport::describe(sets.error());
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The published curve '" << request.key << "' failed: "
            << answer.message;
        return;
    }
    auto reading = service::read_published_curves(*sets);
    if (reading.pillars.empty()) {
        answer.message = sets->empty()
            ? "the deployment has published no state of this curve yet"
            : "the deployment's published states of this curve hold no "
              "points";
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The published curve '" << request.key
            << "' answered " << sets->size() << " sets and no pillar";
        return;
    }
    if (!request.label.empty())
        reading.label = request.label;
    ORES_LOG_SEV(lg(), ores::logging::info)
        << "Published curve '" << request.key << "' (" << reading.label
        << "): " << reading.pillars.size() << " pillars, "
        << reading.as_of_ns.size() << " instants";
    answer.curve_label = std::move(reading.label);
    answer.curve_pillars = std::move(reading.pillars);
    answer.curve_as_of_ns = std::move(reading.as_of_ns);
    answer.curve_values = std::move(reading.values);
}

}

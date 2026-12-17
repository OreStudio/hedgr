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
#ifndef HEDGR_RUNTIME_WORKER_CURVE_WORKER_HPP
#define HEDGR_RUNTIME_WORKER_CURVE_WORKER_HPP

#include "hedgr.model/event/event.hpp"
#include "hedgr.runtime/export.hpp"
#include "hedgr.runtime/worker/read_request.hpp"
#include "hedgr.session/transport/session_link.hpp"

namespace hedgr::runtime::worker {

/**
 * @brief Fills @p answer with the curve @p request names, or why it failed.
 *
 * The curve is the one the deployment publishes, read in one call. A curve the
 * deployment does not publish is not built here from its tenors' series: the
 * window shows the deployment's refusal, so what it draws is always the object
 * the deployment calibrated and never an approximation of it.
 */
HEDGR_RUNTIME_EXPORT void run_curve_read(
    hedgr::session::transport::session_link& link,
    const curve_request& request, model::event::event& answer);

}

#endif

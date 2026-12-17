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
#ifndef HEDGR_MODEL_DOMAIN_SURFACE_KIND_HPP
#define HEDGR_MODEL_DOMAIN_SURFACE_KIND_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace hedgr::model::domain {

/**
 * @brief Which kind of volatility surface a blueprint publishes.
 *
 * The two kinds share the as-of rule, the party scoping and the publish facts,
 * and differ in what they are read through and in shape: an FX surface is
 * expiry by strike on a pair, an IR (swaption) surface is expiry by swap term
 * by strike level on a currency.
 */
enum class surface_kind : std::uint8_t {
    fx = 0,
    ir = 1,
};

/** @brief How many kinds there are, for a table indexed by kind. */
inline constexpr std::size_t surface_kind_count = 2;

/**
 * @brief Why each kind's blueprint list could not be read, indexed by kind;
 * empty for a kind that answered. Kept per kind because one kind failing -
 * an older deployment without the IR list - says nothing about the other.
 */
using surface_kind_errors = std::array<std::string, surface_kind_count>;

/** @brief The slot of @p kind in a table indexed by kind. */
[[nodiscard]] constexpr std::size_t index_of(surface_kind kind) {
    return static_cast<std::size_t>(kind);
}

}

#endif

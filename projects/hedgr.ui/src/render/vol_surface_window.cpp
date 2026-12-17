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
#include "hedgr.ui/render/windows.hpp"

#include "hedgr.ui/icon/fonts.hpp"
#include "hedgr.ui/render/market_status.hpp"
#include "hedgr.ui/render/panels.hpp"
#include "hedgr.ui/render/party_foot.hpp"
#include "hedgr.ui/render/series_text.hpp"
#include "hedgr.ui/render/surface_plot.hpp"
#include "hedgr.ui/render/time_text.hpp"
#include "hedgr.ui/theme/theme.hpp"
#include "hedgr.ui/widget/cells.hpp"
#include "hedgr.ui/widget/segmented.hpp"
#include "hedgr.ui/widget/status_foot.hpp"
#include "hedgr.ui/widget/view_state.hpp"
#include "imgui.h"
#include "implot.h"
#include "implot3d.h"
#include "implot3d_internal.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string_view>
#include <vector>

namespace hedgr::ui::render {

using hedgr::model::state::window_handle;

namespace {

namespace theme = hedgr::ui::theme;
namespace model = hedgr::model;

/** @brief The plot's axis formatter over @c format_volatility. */
int volatility_tick(double value, char* buffer, int size, void* normal) {
    return format_volatility(value, buffer, size,
        *static_cast<const bool*>(normal));
}

/**
 * @brief Draws the surface on three axes.
 *
 * The surface is a surface, so it is drawn as one: strikes across, expiries
 * deep, volatility up. The library owns the projection, the lighting, the
 * colour scale and the rotation, which is what makes the same screen answer
 * "what shape is the smile" and "where is the wing" without a second view. A
 * hand-projected carpet could only ever be one fixed viewpoint, and its colour
 * legend said nothing about which way was up.
 *
 * The categories are the axes' own names - a strike is "25D", not 1.5 - so the
 * coordinates are grid positions and the labels travel as the ticks.
 */
void draw_surface(surface_plot& plot, const surface_plot_key& key,
    const model::state::surface_row& row,
    const model::state::surface_table& surfaces, ImVec2 size, bool normal) {
    update_surface_plot(plot, key, row, surfaces);
    if (plot.x_count == 0 || plot.y_count == 0 || plot.zs.empty()) {
        ImGui::TextDisabled("The surface has no grid to draw.");
        return;
    }

    /*
     * The controls are the library's, with the left button moved from pan to
     * orbit: a pan slides the surface out through its own axes, which reads
     * as broken, and orbiting is what a reader reaches for. The right button
     * keeps the library's orbit and its double-click, which snaps to the face
     * clicked or back to the start.
     */
    ImGui::TextDisabled("Drag to rotate \u00b7 scroll to zoom \u00b7 "
                        "right double-click a face to look straight at it, "
                        "elsewhere to reset");
    size.y = std::max(size.y - ImGui::GetTextLineHeightWithSpacing(), 80.0f);
    if (ImPlot3D::BeginPlot("##surface", size,
            ImPlot3DFlags_NoTitle | ImPlot3DFlags_NoLegend
                | ImPlot3DFlags_NoPan)) {
        if (auto* held = ImPlot3D::GetCurrentPlot();
            held != nullptr && held->Held
            && ImGui::IsMouseDown(ImGuiMouseButton_Left)
            && !held->IsRotationLocked()) {
            const ImVec2 delta = ImGui::GetIO().MouseDelta;
            if (delta.x != 0.0f || delta.y != 0.0f)
                held->Rotation = orbit_surface(held->Rotation, delta);
        }
        /*
         * A little lower than the library's 23 degrees: from above, the
         * floor's depth takes the window's height, and a surface is read
         * across its strikes and down its expiries, which a lower eye sees
         * wider.
         */
        constexpr double elevation = 18.0;
        constexpr double azimuth = -45.0;
        ImPlot3D::SetupBoxInitialRotation(elevation, azimuth);
        ImPlot3D::SetupBoxRotation(elevation, azimuth, false,
            ImPlot3DCond_Once);
        const auto* current = ImPlot3D::GetCurrentPlot();
        const auto box = fit_surface_box(size,
            current != nullptr ? current->InitialRotation : ImPlot3DQuat());
        ImPlot3D::SetupBoxScale(box.scale.x, box.scale.y, box.scale.z);
        ImPlot3D::PushStyleVar(ImPlot3DStyleVar_ViewScaleFactor,
            box.view_factor);
        ImPlot3D::SetupAxis(ImAxis3D_X, plot.x_title);
        ImPlot3D::SetupAxis(ImAxis3D_Y, plot.y_title);
        ImPlot3D::SetupAxis(ImAxis3D_Z, "Volatility");
        ImPlot3D::SetupAxisFormat(ImAxis3D_Z, volatility_tick, &normal);
        ImPlot3D::SetupAxisTicks(ImAxis3D_X, plot.x_at.data(),
            static_cast<int>(plot.x_at.size()),
            plot.x_labels.data());
        ImPlot3D::SetupAxisTicks(ImAxis3D_Y, plot.y_at.data(),
            static_cast<int>(plot.y_at.size()),
            plot.y_labels.data());
        ImPlot3D::PushColormap(ImPlot3DColormap_Viridis);
        ImPlot3D::PlotSurface("Volatility", plot.xs.data(), plot.ys.data(),
            plot.zs.data(), static_cast<int>(plot.x_count),
            static_cast<int>(plot.y_count), plot.low, plot.high);
        ImPlot3D::PopColormap();
        ImPlot3D::EndPlot();
        ImPlot3D::PopStyleVar();
    }
}

/**
 * @brief Which strike level an IR cube's sheet is drawn at.
 *
 * The one chosen, while the surface still has it; otherwise ATM, which is
 * where a swaption desk reads the expiry by term grid; otherwise the middle
 * level.
 */
[[nodiscard]] std::size_t strike_level_index(const std::string& chosen,
    const model::state::curve_axis& strikes) {
    const auto& names = strikes.pillars;
    if (const auto found = std::ranges::find(names, chosen);
        !chosen.empty() && found != names.end())
        return static_cast<std::size_t>(found - names.begin());
    if (const auto atm = std::ranges::find(names, std::string{"ATM"});
        atm != names.end())
        return static_cast<std::size_t>(atm - names.begin());
    return names.empty() ? 0 : names.size() / 2;
}



/**
 * @brief The numbers behind the picture: the sheet the surface view draws.
 *
 * One row per expiry and one column per strike - or, for a swaption cube, per
 * term at the strike level the header chose - headed by the axis names the
 * blueprint stated.
 */
void draw_surface_grid(const surface_plot& plot, bool normal) {
    const auto columns = plot.x_count;
    if (columns == 0 || plot.y_count == 0)
        return;
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_Borders
        | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX
        | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    if (!ImGui::BeginTable("##surface-grid", static_cast<int>(columns) + 1,
            flags))
        return;
    ImGui::TableSetupScrollFreeze(1, 1);
    ImGui::TableSetupColumn(plot.y_title);
    for (std::size_t column = 0; column < columns; ++column)
        ImGui::TableSetupColumn(plot.x_labels[column]);
    ImGui::TableHeadersRow();
    char text[32];
    for (std::size_t at = 0; at < plot.y_count; ++at) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(plot.y_labels[at]);
        for (std::size_t column = 0; column < columns; ++column) {
            ImGui::TableNextColumn();
            const auto vertex = at * columns + column;
            if (plot.gap[vertex] != 0) {
                ImGui::TextDisabled("none");
                ImGui::SetItemTooltip("The deployment published no quote "
                                      "here; the surface view draws it "
                                      "interpolated.");
                continue;
            }
            format_volatility(plot.zs[vertex], text, sizeof(text), normal);
            ImGui::TextUnformatted(text);
        }
    }
    ImGui::EndTable();
}

/** @brief A chooser over one axis' names; returns the index chosen. */
std::size_t choose_on_axis(const char* id, const char* caption,
    const char* help, const model::state::curve_axis& axis,
    std::string& chosen) {
    auto index = std::size_t{0};
    if (const auto found = std::ranges::find(axis.pillars, chosen);
        found != axis.pillars.end())
        index = static_cast<std::size_t>(found - axis.pillars.begin());
    if (axis.pillars.empty())
        return 0;
    widget::caption(caption, help);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    if (ImGui::BeginCombo(id, axis.labels[index])) {
        for (std::size_t at = 0; at < axis.pillars.size(); ++at) {
            if (ImGui::Selectable(axis.labels[at], at == index)) {
                chosen = axis.pillars[at];
                index = at;
            }
        }
        ImGui::EndCombo();
    }
    return index;
}

/**
 * @brief One expiry's smile across the strikes.
 *
 * The smile is a row of the grid, so it is drawn from the values held, put
 * wing to call wing in the blueprint's order. A swaption cube's smile is one
 * expiry and one term across the strike levels.
 */
void draw_surface_smile(const surface_plot& plot,
    const model::state::surface_row& row,
    const model::state::surface_table& surfaces, window_ui_state& state,
    bool normal) {
    const auto& expiries = surfaces.axis(row.expiry_axis);
    const auto& strikes = surfaces.axis(row.strike_axis);
    ImGui::AlignTextToFramePadding();
    const auto expiry = choose_on_axis("##smile-expiry", "Expiry",
        "The expiry whose smile is drawn.", expiries,
        state.surface_smile_expiry);
    auto term = std::size_t{0};
    if (row.layers() > 1) {
        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * 2.0f);
        term = choose_on_axis("##smile-term", "Term",
            "The swap term whose smile is drawn.", surfaces.axis(row.term_axis),
            state.surface_smile_term);
    }
    if (expiry >= row.rows || term >= row.layers() || strikes.pillars.empty()
        || plot.strike_labels.size() < row.columns)
        return;

    const auto* values
        = row.values.data() + (expiry * row.layers() + term) * row.columns;
    const auto count = static_cast<int>(row.columns);

    /*
     * The limits are the quoted values' own, padded, and set every frame: the
     * plot's own fit runs once, and a gap - which the line leaves out - must
     * not pull the axis towards a value nobody stated.
     */
    auto low = std::numeric_limits<double>::max();
    auto high = std::numeric_limits<double>::lowest();
    for (int at = 0; at < count; ++at) {
        if (std::isfinite(values[at])) {
            low = std::min(low, values[at]);
            high = std::max(high, values[at]);
        }
    }
    if (low > high) {
        ImGui::TextDisabled("Nothing is quoted at this expiry.");
        return;
    }
    const auto pad = std::max((high - low) * 0.08, std::abs(high) * 0.01);
    if (ImPlot::BeginPlot("##smile", ImVec2(-1.0f, -1.0f),
            ImPlotFlags_NoLegend | ImPlotFlags_NoTitle)) {
        ImPlot::SetupAxes("Strike", "Volatility");
        ImPlot::SetupAxisTicks(ImAxis_X1, strikes.positions.data(), count,
            plot.strike_labels.data());
        ImPlot::SetupAxisLimits(ImAxis_X1, -0.5,
            static_cast<double>(count) - 0.5, ImGuiCond_Always);
        ImPlot::SetupAxisLimits(ImAxis_Y1, low - pad, high + pad,
            ImGuiCond_Always);
        ImPlot::SetupAxisFormat(ImAxis_Y1, volatility_tick, &normal);
        ImPlotSpec spec;
        spec.Marker = ImPlotMarker_Circle;
        spec.MarkerSize = 4.0f;
        spec.LineWeight = 2.0f;
        ImPlot::PlotLine("##smile", strikes.positions.data(), values, count,
            spec);
        ImPlot::EndPlot();
    }
}

/**
 * @brief The line that says what the numbers mean and where they came from.
 *
 * A strike column is only a number once its convention and delta type are
 * known, so these sit above the surface rather than in a tooltip. A fact the
 * read did not state is left out rather than drawn as a blank.
 */
void draw_surface_facts(const model::state::surface_row& row) {
    const auto& facts = row.facts;
    bool first = true;
    const auto fact = [&](const char* name, const char* help,
                          const std::string& value) {
        if (value.empty())
            return;
        if (!first)
            ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * 2.0f);
        first = false;
        widget::caption(name, help);
        ImGui::SameLine();
        ImGui::TextUnformatted(value.c_str());
    };
    ImGui::AlignTextToFramePadding();
    fact("Model", "The model fitted at each expiry.", facts.model);
    fact("Strikes", "How the strike columns are stated.",
        facts.strike_convention);
    fact("Delta", "Which delta a strike column is.", facts.delta_type);
    if (facts.published_at_ns > 0) {
        fact("Published", "When the surface was published.",
            as_of_text(facts.published_at_ns));
        if (!facts.published_by.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("by %s", facts.published_by.c_str());
        }
    }
    if (facts.stale) {
        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * 2.0f);
        widget::value_pill("STALE");
        ImGui::SetItemTooltip("The deployment judges this surface stale.");
    }
}

}

void render_vol_surface(window_handle handle, const render_input& input,
    window_ui_state& state,
    hedgr::ui::widget::status_bar& status,
    lock_control& lock) {
    static_cast<void>(lock);
    using hedgr::model::domain::vol_surface_state;

    ImGui::PushID("vol-surface");
    widget::foot_state foot;
    foot.identity = identity_text(identity_of(input, handle));

    const auto& shape = input.windows.state(handle);
    const auto* window = std::get_if<vol_surface_state>(&shape);
    if (window == nullptr) {
        widget::draw_view_state_body(status, foot,
            {widget::view_state::error, widget::view_words::read_failed,
                "This window does not hold a volatility surface."});
        widget::draw_status_foot(status, input.now_ns, foot);
        ImGui::PopID();
        return;
    }

    const auto session = signed_in_session(input, handle);
    if (!session) {
        draw_session_state(input, handle, status, foot);
        ImGui::PopID();
        return;
    }

    const auto found = input.surfaces.find(
        input.sessions.instance_id(*session),
        input.sessions.account_id(*session), window->blueprint_id);
    const auto* row = found ? input.surfaces.get(*found) : nullptr;
    const bool reading = row != nullptr
        && row->state == model::state::surface_state::reading;
    const bool has_grid = row != nullptr && row->complete();

    auto facts = session_view_facts(input, handle);
    facts.reading = row == nullptr || reading;
    facts.read_failure = row != nullptr ? std::string_view{row->error}
                                        : std::string_view{};
    facts.has_data = has_grid;
    facts.empty_what = "This deployment publishes no surface for this blueprint.";
    const auto verdict = widget::view_state_of(facts);
    trace_view_state("volatility surface", window->label, foot.identity, state,
        verdict);

    /*
     * A surface is judged on a surface's clock, not a tick's: it is published
     * every fifteen minutes or so. The deployment's verdict, when the read
     * states one (an FX read does), decides stale; below that, the surface's
     * own age tells live from delayed. An IR read states no verdict, so its
     * age decides all three. The age is written in hours and days, because a
     * surface a day old is not "more than ten minutes" old.
     */
    using hedgr::model::domain::data_health;
    const auto aged = row != nullptr
        ? hedgr::model::domain::assess_data_health(row->as_of_ns,
              input.wall_now_ns, hedgr::model::domain::surface_health_thresholds)
        : data_health::unavailable;
    const auto health = !has_grid ? data_health::unavailable
        : !row->facts.stale_stated ? aged
        : row->facts.stale         ? data_health::stale
        : aged == data_health::stale ? data_health::delayed
                                     : aged;
    set_health_foot(foot, health, row != nullptr ? row->as_of_ns : 0,
        input.wall_now_ns, reading);
    if (row != nullptr && row->as_of_ns > 0 && input.wall_now_ns > 0)
        foot.age = published_age_text(input.wall_now_ns - row->as_of_ns);
    widget::set_view_foot(foot, verdict);

    ImGui::AlignTextToFramePadding();
    widget::value_pill(window->label);
    if (!window->blueprint_id.empty())
        ImGui::SetItemTooltip("%s", window->blueprint_id.c_str());
    const float gap = ImGui::GetStyle().ItemSpacing.x * 2.0f;
    const bool is_ir = window->kind == model::domain::surface_kind::ir;
    if (is_ir) {
        if (!window->base_currency.empty()) {
            ImGui::SameLine(0.0f, gap);
            widget::caption("Currency", "The currency the surface is on.");
            ImGui::SameLine();
            ImGui::TextUnformatted(window->base_currency.c_str());
        }
        if (!window->volatility_type.empty()) {
            ImGui::SameLine(0.0f, gap);
            widget::caption("Volatility",
                "Normal (nvol) or lognormal, and the shift a shifted "
                "lognormal is quoted with.");
            ImGui::SameLine();
            if (window->shift != 0.0)
                ImGui::Text("%s, shift %g", window->volatility_type.c_str(),
                    window->shift);
            else
                ImGui::TextUnformatted(window->volatility_type.c_str());
        }
    } else if (!window->base_currency.empty()) {
        ImGui::SameLine(0.0f, gap);
        widget::caption("Pair", "The currencies the surface is quoted on.");
        ImGui::SameLine();
        ImGui::Text("%s/%s", window->base_currency.c_str(),
            window->quote_currency.c_str());
    }
    if (has_grid) {
        ImGui::SameLine(0.0f, gap);
        if (row->layers() > 1) {
            widget::caption("Grid", "Expiries by swap terms by strikes.");
            ImGui::SameLine();
            ImGui::Text("%zu by %zu by %zu", row->rows, row->terms,
                row->columns);
        } else {
            widget::caption("Grid", "Expiries by strikes.");
            ImGui::SameLine();
            ImGui::Text("%zu by %zu", row->rows, row->columns);
        }
        /*
         * A cell the deployment quoted nothing for is a fact about the
         * publish, and counting them over the whole grid, not the sheet on
         * screen, says it once whichever strike level is chosen.
         */
        const auto gaps = static_cast<std::size_t>(std::ranges::count_if(
            row->values, [](double value) { return !std::isfinite(value); }));
        if (gaps > 0) {
            ImGui::SameLine(0.0f, gap);
            ImGui::TextDisabled("%zu unquoted", gaps);
            ImGui::SetItemTooltip("Cells the deployment published no quote "
                                  "for. The grid shows them as none; the "
                                  "surface draws them interpolated from their "
                                  "neighbours.");
        }
    }

    /*
     * A swaption cube is drawn one strike level at a time, so the level is
     * chosen here, in the header, where the grid's shape is stated.
     */
    std::size_t strike_index = 0;
    if (has_grid && row->layers() > 1) {
        const auto& strikes = input.surfaces.axis(row->strike_axis);
        strike_index = strike_level_index(state.surface_strike_level, strikes);
        ImGui::SameLine(0.0f, gap);
        widget::caption("Strike",
            "The strike level whose expiry by term sheet is drawn.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.0f);
        if (ImGui::BeginCombo("##strike-level",
                strikes.labels[strike_index])) {
            for (std::size_t at = 0; at < strikes.pillars.size(); ++at) {
                if (ImGui::Selectable(strikes.labels[at], at == strike_index))
                    state.surface_strike_level = strikes.pillars[at];
            }
            ImGui::EndCombo();
        }
    }
    ImGui::SameLine();
    /*
     * The surface's currency is the pair's *base*: the blueprint states two,
     * and the flag that stands for the instrument is the one it is quoted from.
     */
    draw_series_flags(input, *session, {window->base_currency, window->quote_currency});
    if (has_grid)
        draw_surface_facts(*row);

    const float foot_height = widget::status_foot_height(status, foot);
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const float body_height = std::max(
        available.y - foot_height - ImGui::GetStyle().ItemSpacing.y, 80.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    if (ImGui::BeginChild("##surface-area", ImVec2(available.x, body_height),
            ImGuiChildFlags_None)) {
        if (!has_grid) {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 room = ImGui::GetContentRegionAvail();
            widget::draw_view_state(verdict, at,
                ImVec2(at.x + room.x, at.y + room.y),
                theme::view_state_glyph_size);
        } else {
            const surface_plot_key key{
                .version = found ? input.surfaces.version(*found) : 0,
                .as_of_ns = row->as_of_ns,
                .strike_index = strike_index};
            const bool normal
                = is_ir && is_normal_volatility(window->volatility_type);
            /*
             * Three readings of the one row already held: the picture, the
             * numbers behind it, and one expiry's smile. None asks the
             * deployment again.
             */
            static constexpr std::array<const char*, 3> views{"Surface",
                "Grid", "Smile"};
            const widget::segmented_control chooser{.id = "##surface-view",
                .tooltip = "How the surface is read: as a picture, as numbers, "
                           "or one expiry's smile.",
                .options = views.data(),
                .option_count = static_cast<int>(views.size()),
                .selected = &state.surface_view_mode};
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            static_cast<void>(widget::draw_segmented(chooser, origin));
            ImGui::SetCursorScreenPos(ImVec2(origin.x,
                origin.y + widget::segmented_height()
                    + ImGui::GetStyle().ItemSpacing.y));
            switch (state.surface_view_mode) {
            case 1:
                update_surface_plot(state.surface_view, key, *row,
                    input.surfaces);
                draw_surface_grid(state.surface_view, normal);
                break;
            case 2:
                update_surface_plot(state.surface_view, key, *row,
                    input.surfaces);
                draw_surface_smile(state.surface_view, *row, input.surfaces,
                    state, normal);
                break;
            default:
                draw_surface(state.surface_view, key, *row, input.surfaces,
                    ImGui::GetContentRegionAvail(), normal);
                break;
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    static_cast<void>(
        draw_foot_with_party(input, *session, status, foot, state));
    ImGui::PopID();
}

}

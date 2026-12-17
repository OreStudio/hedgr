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

#include "hedgr.model/command/command.hpp"
#include "hedgr.model/domain/market.hpp"
#include "hedgr.ui/icon/icons.hpp"
#include "hedgr.ui/render/panels.hpp"
#include "hedgr.ui/render/party_foot.hpp"
#include "hedgr.ui/render/series_browser_view.hpp"
#include "hedgr.ui/theme/theme.hpp"
#include "hedgr.ui/widget/cells.hpp"
#include "hedgr.ui/widget/flags.hpp"
#include "hedgr.ui/widget/status_foot.hpp"
#include "hedgr.ui/widget/view_state.hpp"
#include "imgui.h"
#include "ores.logging/logger.hpp"
#include "implot.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace domain = hedgr::model::domain;
namespace icon = hedgr::ui::icon;
namespace theme = hedgr::ui::theme;

using hedgr::model::command::command;
using hedgr::model::command::command_kind;
using hedgr::ui::render::opening_source_of;
using hedgr::ui::render::render_input;
using hedgr::ui::render::window_ui_state;

/** @brief This file's logger: which instrument a row opened, and by what. */
[[nodiscard]] auto& lg() {
    using namespace ores::logging;
    static auto instance = make_logger("hedgr.ui.render.series_browser");
    return instance;
}

/**
 * @brief One row's flags and name, drawn inside the cell the cursor is in.
 *
 * The name used to be drawn on the raw draw list, positioned from the rectangle
 * of a selectable that spans the whole row. That rectangle begins in the first
 * column, so every glyph was placed to the left of the Instrument cell's clip
 * rectangle and clipped away: the column drew nothing at all, and what did show
 * on an earlier frame was the tail of a name that happened to reach past the
 * clip. Drawing through ImGui at the cell's own cursor keeps the text inside the
 * cell - and makes it text the frame's log buffer records, so a test can assert
 * a name was drawn rather than that some pixels moved.
 */
void draw_row_name(std::string_view name, ImTextureID base_texture,
    ImTextureID quote_texture) {
    const float flag_h = ImGui::GetTextLineHeight();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float flags_width = hedgr::ui::widget::draw_flag_pair(
        ImGui::GetWindowDrawList(), at, flag_h, base_texture, quote_texture);
    if (flags_width > 0.0f) {
        ImGui::Dummy(ImVec2(flags_width, flag_h));
        ImGui::SameLine(0.0f, 4.0f);
    }
    ImGui::TextUnformatted(name.data(), name.data() + name.size());
}

/**
 * @brief The currencies an instrument names, for the flags beside its name.
 *
 * The deployment's own fields, not a reading of its name: a pair carries a base
 * and a quote, a rate carries the currency it is quoted in. A quote equal to the
 * base is not a pair and draws one flag rather than the same flag twice.
 */
[[nodiscard]] hedgr::ui::widget::currency_pair currencies_of_instrument(
    const domain::market_instrument& instrument) {
    hedgr::ui::widget::currency_pair pair;
    pair.base = instrument.base_currency.empty() ? instrument.currency
                                                 : instrument.base_currency;
    pair.quote = instrument.quote_currency;
    if (pair.quote == pair.base)
        pair.quote.clear();
    return pair;
}

/**
 * @brief The source an instrument is opened through, or nullptr.
 *
 * The choice itself lives with the browser's other selection rules; this only
 * turns the chosen series back into the source the caller draws.
 */
[[nodiscard]] const domain::instrument_source* opening_source(
    const domain::market_instrument& instrument) {
    const auto series = opening_source_of(instrument);
    if (series.empty())
        return nullptr;
    for (const auto& source : instrument.sources)
        if (source.series_id == series)
            return &source;
    return nullptr;
}

/**
 * @brief The row's flat icon that opens its mini plot, true when pressed.
 *
 * A button with no vertical frame padding. The padding is what a frame adds
 * around its text, and in a table cell it is what sets the row's height: a row
 * of ordinary text was as tall as a button because this icon sat in it. Removing
 * only the vertical padding keeps the button's hit area - which is the whole
 * point of it - and lets the row be as tall as its text.
 */
bool mini_plot_button(std::string_view what) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text,
        ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(3.0f, 0.0f));
    const bool pressed = ImGui::SmallButton(icon::dashboard);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    ImGui::SetItemTooltip("%s", what.data());
    return pressed;
}

/**
 * @brief The kind an instrument is, upper-cased for its badge.
 *
 * A stack buffer rather than a string: a badge is drawn for every visible row
 * on every frame, and a frame that allocates per row is a frame that stutters
 * with the scroll.
 */
[[nodiscard]] const char* kind_badge(std::string_view kind,
    std::array<char, 16>& buffer) {
    const auto count = std::min(kind.size(), buffer.size() - 1);
    for (std::size_t i = 0; i < count; ++i)
        buffer[i] = static_cast<char>(
            std::toupper(static_cast<unsigned char>(kind[i])));
    buffer[count] = '\0';
    return buffer.data();
}

}

namespace hedgr::ui::render {

void request_series_window(const render_input& input,
    const hedgr::model::state::session_handle session,
    const domain::window_kind kind, std::string_view series_id,
    std::string_view label, std::optional<std::int64_t> span_ns) {
    command request;
    request.kind = command_kind::open_window;
    request.instance_id = std::string{input.sessions.instance_id(session)};
    request.account_id = std::string{input.sessions.account_id(session)};
    request.new_window_kind = kind;
    request.series_id = std::string{series_id};
    request.series_label = std::string{label};
    request.series_span_ns = span_ns;
    input.commands.push(std::move(request));
}

void request_published_curve_window(const render_input& input,
    hedgr::model::state::session_handle session,
    const domain::published_curve& curve) {
    command request;
    request.kind = command_kind::open_window;
    request.new_window_kind = domain::window_kind::term_structure;
    request.instance_id = std::string{input.sessions.instance_id(session)};
    request.account_id = std::string{input.sessions.account_id(session)};
    request.series_id = curve.series_id;
    request.series_label = curve.label;
    request.curve_key = curve.series_id;
    request.curve_label = curve.label;
    input.commands.push(std::move(request));
}

namespace {

/**
 * @brief Whether the deployment publishes the curve carried by @p series_id.
 *
 * A published curve is one object the deployment calibrates, with an instant
 * per state, rather than a series per rung. The catalogue carries published
 * curves beside the instruments, so whether a curve instrument is a published
 * one is a lookup rather than a guess.
 */
[[nodiscard]] bool published_under(
    const hedgr::model::state::series_catalogue* catalogue,
    std::string_view series_id) {
    if (catalogue == nullptr)
        return false;
    return std::any_of(catalogue->published_curves.begin(),
        catalogue->published_curves.end(), [&](const auto& curve) {
            return curve.series_id == series_id;
        });
}

/**
 * @brief Opens one published volatility surface, by the blueprint it is under.
 *
 * The blueprint is the window's identity, so requesting the same one twice
 * focuses the window already drawn. The pair travels with the command because
 * the title and the flags need it before any read answers.
 */
void request_vol_surface_window(const render_input& input,
    hedgr::model::state::session_handle session,
    const domain::surface_blueprint& surface) {
    command request;
    request.kind = command_kind::open_window;
    request.new_window_kind = domain::window_kind::vol_surface;
    request.instance_id = std::string{input.sessions.instance_id(session)};
    request.account_id = std::string{input.sessions.account_id(session)};
    request.series_id = surface.id;
    request.series_label = surface.name;
    request.blueprint_id = surface.id;
    request.surface_kind = surface.kind;
    request.surface_volatility_type = surface.volatility_type;
    request.surface_shift = surface.shift;
    request.curve_label = surface.name;
    request.base_currency = surface.base_currency;
    request.quote_currency = surface.quote_currency;
    input.commands.push(std::move(request));
}

/**
 * @brief Opens what one instrument row names, by the kind the deployment gave.
 *
 * The kind is the deployment's, so this is a dispatch and not a guess: a pair
 * opens its chart, a curve opens the curve the deployment publishes for it, and
 * a surface opens the volatility surface published for its pair. Nothing is
 * assembled here: a curve the deployment does not publish is not drawn from its
 * series instead, because that would be a different object under the same
 * name. A row that cannot be opened says why, and nothing opens.
 *
 * @return why the row did not open, written for the operator, or empty when a
 * window was asked for.
 */
[[nodiscard]] std::string open_instrument(const render_input& input,
    hedgr::model::state::session_handle session,
    const domain::market_instrument& instrument) {
    const auto instance_id = std::string{input.sessions.instance_id(session)};
    const auto account_id = std::string{input.sessions.account_id(session)};
    const auto* catalogue = input.market.catalogue(instance_id, account_id);
    const auto refuse = [&](std::string message) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "Instrument '" << instrument.name << "' (" << instrument.kind
            << ", " << instrument.instrument_id << ") not opened: " << message;
        return message;
    };

    if (catalogue == nullptr)
        return refuse("The market catalogue for this connection has not "
                      "loaded yet. Wait for the list to finish reading and "
                      "try again.");

    /*
     * A surface row names the series behind it, and a blueprint names the
     * series every publish of it is written into, so the two meet on that id
     * for FX and IR alike. The names do not meet: a row called "USD swaption
     * SURFACE-USD" is the blueprint USD-SWAPTION. A deployment that names no
     * output series still opens an FX row by its pair.
     */
    if (instrument.kind == "surface") {
        const auto party = input.sessions.party_id(session);
        const auto kind = instrument.instrument_type == "fx_vol_surface"
            ? domain::surface_kind::fx
            : domain::surface_kind::ir;
        const auto by_series = [&](const domain::surface_blueprint& surface) {
            return !surface.series_id.empty()
                && std::ranges::any_of(instrument.sources,
                    [&](const auto& source) {
                        return source.series_id == surface.series_id;
                    });
        };
        const auto pair = currencies_of_instrument(instrument);
        const auto by_pair = [&](const domain::surface_blueprint& surface) {
            return kind == domain::surface_kind::fx
                && surface.kind == domain::surface_kind::fx
                && surface.base_currency == pair.base
                && surface.quote_currency == pair.quote;
        };
        const auto open_first = [&](const auto& meets) {
            for (const auto& surface : catalogue->surfaces) {
                if (!domain::party_may_open(surface, party) || !meets(surface))
                    continue;
                ORES_LOG_SEV(lg(), ores::logging::info)
                    << "Surface instrument '" << instrument.name
                    << "' opens blueprint '" << surface.name << "'";
                request_vol_surface_window(input, session, surface);
                return true;
            }
            return false;
        };
        if (open_first(by_series) || open_first(by_pair))
            return {};
        if (const auto& error = catalogue->surfaces_errors[index_of(kind)];
            !error.empty())
            return refuse(std::format("'{}' cannot be opened: {}.",
                instrument.name, error));
        return refuse(std::format("'{}' cannot be opened: no volatility "
                                  "surface blueprint of this party publishes "
                                  "the series behind it.",
            instrument.name));
    }

    const auto* source = opening_source(instrument);
    if (source == nullptr)
        return refuse(std::format("'{}' cannot be opened: the deployment "
                                  "lists no series behind it.",
            instrument.name));
    /*
     * Which source, out of how many, and why that one. A row whose series the
     * deployment refused or never observed is a question that is answered from
     * this line alone, without a screenshot.
     */
    ORES_LOG_SEV(lg(), ores::logging::info)
        << "Instrument '" << instrument.name << "' (" << instrument.kind
        << ") opens provider '" << source->provider_code << "' ("
        << (domain::is_reference_source(*source) ? "reference" : "priced")
        << (source->stale ? ", stale" : "") << ") series '"
        << source->series_id << "' of " << instrument.sources.size()
        << " sources";

    if (instrument.kind == "pair") {
        request_series_window(input, session, domain::window_kind::chart,
            source->series_id, instrument.name);
        return {};
    }

    if (instrument.kind == "ladder") {
        if (instrument.currency.empty())
            return refuse(std::format("'{}' cannot be opened: the deployment "
                                      "names no currency for this ladder.",
                instrument.name));
        command request;
        request.kind = command_kind::open_window;
        request.new_window_kind = domain::window_kind::rate_ladder;
        request.instance_id = instance_id;
        request.account_id = account_id;
        request.series_label = instrument.name;
        request.curve_label = instrument.name;
        request.currency = instrument.currency;
        request.instrument_type = instrument.instrument_type;
        request.forward_start = instrument.forward_start;
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Ladder instrument '" << instrument.name << "' opens the "
            << instrument.currency << " " << instrument.instrument_type
            << " ladder";
        input.commands.push(std::move(request));
        return {};
    }

    if (instrument.kind != "curve")
        return refuse(std::format("'{}' cannot be opened: Hedgr has no window "
                                  "for instruments of kind '{}'.",
            instrument.name, instrument.kind));

    /*
     * The window asks the deployment for the curve itself rather than this
     * checking the catalogue's list of published curves first: that list is
     * one capped read taken when the catalogue was, so a curve published since,
     * or past the cap, would be refused here as one that does not exist. A
     * curve that has no published state is said by the window, in the
     * deployment's answer.
     */
    ORES_LOG_SEV(lg(), ores::logging::info)
        << "Curve instrument '" << instrument.name
        << "' opens as the published curve under '" << source->series_id
        << "'"
        << (published_under(catalogue, source->series_id)
                   ? ""
                   : " (not among the catalogue's published curves)");
    request_published_curve_window(input, session,
        domain::published_curve{.label = instrument.name,
            .series_id = source->series_id});
    return {};
}

}

void render_series_browser(hedgr::model::state::window_handle handle,
    const render_input& input, window_ui_state& state,
    hedgr::ui::widget::status_bar& status,
    lock_control& lock) {
    static_cast<void>(lock);

    ImGui::PushID("series-browser");
    widget::foot_state foot;
    foot.identity = identity_text(identity_of(input, handle));

    const auto session = signed_in_session(input, handle);
    if (!session) {
        draw_session_state(input, handle, status, foot);
        ImGui::PopID();
        return;
    }

    ImGui::SetNextItemWidth(360.0f);
    ImGui::InputTextWithHint("##filter",
        "search: currency, pair, curve, provider",
        state.filter.data(), state.filter.size());
    ImGui::SameLine();
    if (ImGui::Button(icon::refresh))
        input.commands.push(command{
            .kind = command_kind::refresh_window,
            .window_id = std::string{input.windows.id(handle)}});
    ImGui::SetItemTooltip("Read the instrument catalogue again");
    const auto* catalogue = input.market.catalogue(
        input.sessions.instance_id(*session),
        input.sessions.account_id(*session));
    static const std::vector<domain::market_instrument> none;
    const auto& instruments =
        catalogue != nullptr ? catalogue->instruments : none;

    /*
     * The providers the catalogue read brought with it. A reference provider
     * defines an instrument and never ticks, so hiding it is offered; an
     * instrument is hidden only when no visible provider is left behind it,
     * which the view decides.
     */
    if (catalogue != nullptr
        && state.reference_generation != catalogue->generation) {
        state.reference_generation = catalogue->generation;
        state.reference_providers.clear();
        for (const auto& provider : catalogue->providers)
            if (domain::is_reference_provider(provider))
                state.reference_providers.push_back(provider.code);
    }
    const std::span<const std::string> hidden_providers =
        input.market_view.show_reference_providers
        ? std::span<const std::string>{}
        : std::span<const std::string>{state.reference_providers};

    ImGui::SameLine();
    ImGui::TextDisabled("%zu instruments", instruments.size());

    const auto catalogue_state = catalogue != nullptr
        ? catalogue->state
        : hedgr::model::state::catalogue_state::unread;
    /*
     * The catalogue's state is the whole body's state while it holds no rows.
     * A failed refresh over rows already held keeps the list and says ERROR on
     * the foot.
     */
    namespace cat = hedgr::model::state;
    auto catalogue_facts = session_view_facts(input, handle);
    catalogue_facts.reading = instruments.empty()
        && (catalogue_state == cat::catalogue_state::reading
            || catalogue_state == cat::catalogue_state::unread);
    /*
     * The instruments are a read of their own beside the series, so the
     * catalogue can arrive whole with the instruments refused. Saying the
     * deployment groups no instruments would then be a claim nobody measured:
     * the refusal is what is drawn.
     */
    catalogue_facts.read_failure =
        catalogue_state == cat::catalogue_state::failed
        ? std::string_view{catalogue->error}
        : (catalogue != nullptr && instruments.empty()
                  ? std::string_view{catalogue->instruments_error}
                  : std::string_view{});
    catalogue_facts.has_data = !instruments.empty();
    catalogue_facts.empty_what =
        "This deployment groups no market instruments for this session.";
    const auto catalogue_verdict = widget::view_state_of(catalogue_facts);
    trace_view_state("market data", "instruments", foot.identity, state,
        catalogue_verdict);
    widget::set_view_foot(foot, catalogue_verdict);

    const auto session_party = input.sessions.party_id(*session);
    const std::string_view filter{state.filter.data()};
    const std::uint64_t generation =
        catalogue != nullptr ? catalogue->generation : 0;

    /*
     * The parties this login may act as, from the sign-in answer, and the one
     * it acts as now. A login whose answer carried no list still has the party
     * it is scoped to, so the list is never empty while a party is held.
     *
     * There is one party at a time per session: this window follows it rather
     * than filtering by another, and the control at the foot is what changes
     * it.
     */
    update_party_list(state.parties, input.sessions.parties(*session),
        session_party, input.sessions.party_name(*session));
    state.market_party_id = session_party.empty()
        ? (state.parties.empty()
                  ? std::string{}
                  : std::string{state.parties.id(0)})
        : std::string{session_party};
    const auto draw_foot = [&] {
        static_cast<void>(
            draw_foot_with_party(input, *session, status, foot, state));
    };

    const bool rebuilt = update_series_browser_view(state.series_view,
        {.generation = generation, .filter = filter,
            .kind = state.market_kind,
            .provider = state.market_provider,
            .hidden_providers = hidden_providers},
        instruments);
    /*
     * Said once per rebuild, so the list in the log is the list on the screen:
     * a row that seems to belong to another party, or to be missing, is then a
     * question about this line rather than about the screen.
     */
    if (rebuilt)
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Instruments listed for party '"
            << (state.market_party_id.empty() ? std::string{"any"}
                                              : state.market_party_id)
            << "': " << state.series_view.rows.size() << " of "
            << instruments.size() << ", kind '"
            << (state.market_kind.empty() ? std::string{"any"}
                                          : state.market_kind)
            << "', filter '" << filter << "'";

    /*
     * The kind cut. It narrows and never changes what a row is: a curve stays a
     * curve row under every choice, which is the contradiction the old asset
     * combo created by switching the list from series to curves.
     */
    ImGui::SameLine();
    widget::caption("Kind", "The kind of market instrument to list.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const char* kind_preview =
        state.market_kind.empty() ? "All kinds" : state.market_kind.c_str();
    if (ImGui::BeginCombo("##kind", kind_preview)) {
        if (ImGui::Selectable("All kinds", state.market_kind.empty()))
            state.market_kind.clear();
        for (const auto& kind : state.series_view.kinds) {
            const bool chosen = kind == state.market_kind;
            if (ImGui::Selectable(kind.c_str(), chosen))
                state.market_kind = kind;
            if (chosen)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    /*
     * The provider cut. One instrument may be quoted by several providers, and
     * only some of them tick, so this narrows the list to those with one.
     */
    if (std::find(state.series_view.providers.begin(),
            state.series_view.providers.end(), state.market_provider)
        == state.series_view.providers.end())
        state.market_provider.clear();
    ImGui::SameLine();
    widget::caption("Providers", "The provider whose instruments are listed.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const char* provider_preview = state.market_provider.empty()
        ? "All providers" : state.market_provider.c_str();
    if (ImGui::BeginCombo("##provider", provider_preview)) {
        if (ImGui::Selectable("All providers", state.market_provider.empty()))
            state.market_provider.clear();
        for (const auto& provider : state.series_view.providers) {
            if (std::find(hidden_providers.begin(), hidden_providers.end(),
                    provider)
                != hidden_providers.end())
                continue;
            const bool chosen = provider == state.market_provider;
            if (ImGui::Selectable(provider.c_str(), chosen))
                state.market_provider = provider;
            if (chosen)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("The provider whose instruments this window lists.");

    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * 2.0f);
    if (ImGui::Button("Cross rates")) {
        state.crm_picker_open = true;
        state.crm_picker_requested = false;
    }
    ImGui::SetItemTooltip(
        "Open a cross-rates matrix for this session's party.");

    if (state.crm_picker_open) {
        /* The popup sizes itself to what it holds, so its mark has a box. */
        constexpr ImVec2 popup_mark(220.0f, 90.0f);
        ImGui::OpenPopup("Choose CRM");
        if (ImGui::BeginPopup("Choose CRM")) {
            ImGui::TextUnformatted("Choose a CRM");
            ImGui::Separator();
            const auto* names = input.crm.names(
                input.sessions.instance_id(*session),
                input.sessions.account_id(*session),
                state.market_party_id);
            if (names == nullptr) {
                widget::draw_view_state_inline(
                    {.state = widget::view_state::reading}, popup_mark);
                if (!state.crm_picker_requested) {
                    model::command::command request;
                    request.kind
                        = model::command::command_kind::load_crm_names;
                    request.instance_id
                        = std::string{input.sessions.instance_id(*session)};
                    request.account_id
                        = std::string{input.sessions.account_id(*session)};
                    request.party_id = state.market_party_id;
                    input.commands.push(std::move(request));
                    state.crm_picker_requested = true;
                }
            } else if (names->empty()) {
                widget::draw_view_state_inline(
                    {widget::view_state::no_data, widget::view_words::empty,
                        "No CRMs are configured for this party."},
                    popup_mark);
                if (ImGui::Button("Retry")) {
                    model::command::command request;
                    request.kind
                        = model::command::command_kind::load_crm_names;
                    request.instance_id
                        = std::string{input.sessions.instance_id(*session)};
                    request.account_id
                        = std::string{input.sessions.account_id(*session)};
                    request.party_id = state.market_party_id;
                    input.commands.push(std::move(request));
                    state.crm_picker_requested = true;
                }
            } else {
                for (const auto& name : *names) {
                    if (!ImGui::Selectable(name.c_str()))
                        continue;
                    model::command::command request;
                    request.kind = model::command::command_kind::open_window;
                    request.instance_id
                        = std::string{input.sessions.instance_id(*session)};
                    request.account_id
                        = std::string{input.sessions.account_id(*session)};
                    request.new_window_kind
                        = model::domain::window_kind::crm_matrix;
                    request.party_id = state.market_party_id;
                    request.crm_name = name;
                    input.commands.push(std::move(request));
                    state.crm_picker_open = false;
                    ImGui::CloseCurrentPopup();
                    break;
                }
            }
            ImGui::Separator();
            if (ImGui::Button("Cancel")) {
                state.crm_picker_open = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        } else {
            state.crm_picker_open = false;
        }
    }

    if (catalogue_verdict.state != widget::view_state::none
        && instruments.empty()) {
        widget::draw_view_state_body(status, foot, catalogue_verdict);
        draw_foot();
        ImGui::PopID();
        return;
    }

    /*
     * Filters that match nothing leave the whole body empty. The way out stays
     * a button, and the mark says nothing matched. The caller returns after
     * it, like every other whole-body state here.
     */
    const auto draw_no_match = [&](std::string_view what) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear filters")) {
            std::fill(state.filter.begin(), state.filter.end(), '\0');
            state.market_kind.clear();
            state.market_provider.clear();
        }
        widget::draw_view_state_body(status, foot,
            {widget::view_state::no_data, widget::view_words::empty, what});
        draw_foot();
        ImGui::PopID();
    };

    /*
     * The deployment's volatility surfaces. A surface is published under a
     * blueprint rather than as a series, and the catalogue does not yet report
     * one as an instrument, so the chooser is its own control. It is offered
     * whatever the facets say, because hiding a surface behind one would make
     * it unfindable. Only the session party's blueprints are offered: the list
     * holds every party's copy under the same name, and opening another
     * party's is refused.
     */
    const auto offered = [&](const domain::surface_blueprint& surface) {
        return domain::party_may_open(surface, session_party);
    };
    if (state.market_selected_surface_party != session_party) {
        state.market_selected_surface_id.clear();
        state.market_selected_surface_label.clear();
        state.market_selected_surface_party = std::string{session_party};
    }
    if (catalogue != nullptr
        && std::ranges::any_of(catalogue->surfaces, offered)) {
        ImGui::AlignTextToFramePadding();
        widget::caption("Surface",
            "A volatility surface the deployment publishes.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(360.0f);
        const char* surface_preview = state.market_selected_surface_label.empty()
            ? "Select a volatility surface..."
            : state.market_selected_surface_label.c_str();
        if (ImGui::BeginCombo("##surface", surface_preview)) {
            for (const auto& surface : catalogue->surfaces) {
                if (!offered(surface))
                    continue;
                const bool chosen
                    = surface.id == state.market_selected_surface_id;
                ImGui::PushID(surface.id.c_str());
                if (ImGui::Selectable(surface.name.c_str(), chosen)) {
                    state.market_selected_surface_id = surface.id;
                    state.market_selected_surface_label = surface.name;
                    request_vol_surface_window(input, *session, surface);
                }
                if (chosen)
                    ImGui::SetItemDefaultFocus();
                if (surface.kind == domain::surface_kind::ir)
                    ImGui::SetItemTooltip("IR \u00b7 %s \u00b7 %s \u00b7 %s model",
                        surface.base_currency.c_str(),
                        surface.volatility_type.c_str(),
                        surface.smile_model.c_str());
                else
                    ImGui::SetItemTooltip("FX \u00b7 %s/%s \u00b7 %s model",
                        surface.base_currency.c_str(),
                        surface.quote_currency.c_str(),
                        surface.smile_model.c_str());
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
    /*
     * A kind whose list failed says so whether or not the other kind left
     * anything to choose, so the line is outside the chooser's condition.
     */
    if (catalogue != nullptr) {
        for (const auto& error : catalogue->surfaces_errors) {
            if (!error.empty())
                ImGui::TextDisabled("(%s)", error.c_str());
        }
    }

    if (!state.market_open_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImGui::ColorConvertU32ToFloat4(hedgr::ui::theme::status_colour(
                hedgr::model::domain::session_status::failed)));
        ImGui::TextUnformatted(hedgr::ui::icon::error);
        ImGui::SameLine();
        ImGui::TextWrapped("%s", state.market_open_error.c_str());
        ImGui::PopStyleColor();
    }

    const auto& visible = state.series_view.rows;
    if (visible.empty()) {
        draw_no_match("No instruments match the filters.");
        return;
    }

    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg
        | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp
        | ImGuiTableFlags_ScrollY;

    const float height = std::max(ImGui::GetContentRegionAvail().y
            - widget::status_foot_height(status)
            - ImGui::GetFrameHeightWithSpacing(),
        120.0f);
    if (ImGui::BeginTable("##instruments", 6, flags, ImVec2(0.0f, height))) {
        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed,
            74.0f);
        ImGui::TableSetupColumn("Instrument",
            ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Providers", ImGuiTableColumnFlags_WidthFixed,
            130.0f);
        ImGui::TableSetupColumn("Shape", ImGuiTableColumnFlags_WidthFixed,
            120.0f);
        ImGui::TableSetupColumn("Age", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("##mini", ImGuiTableColumnFlags_WidthFixed
                | ImGuiTableColumnFlags_NoHeaderLabel,
            ImGui::GetFrameHeight());
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(visible.size()));
        while (clipper.Step()) {
            for (int index = clipper.DisplayStart; index < clipper.DisplayEnd;
                ++index) {
                const auto at = visible[static_cast<std::size_t>(index)];
                /*
                 * The view's rows are positions in the catalogue it was built
                 * from. A catalogue that arrived shorter between the rebuild
                 * and this line would make the position point past the end, and
                 * reading there draws a name that is not the instrument's -
                 * which is worse than drawing no row at all.
                 */
                if (at >= instruments.size())
                    continue;
                const auto* instrument = &instruments[at];
                const auto pair = currencies_of_instrument(*instrument);
                const auto* source = opening_source(*instrument);
                /*
                 * The flags are looked up for every visible row, so the pair is
                 * read from the instrument's own fields rather than parsed from
                 * a label: no allocation on the frame path, and no reading of a
                 * name that could disagree with the deployment. Asking for the
                 * image is what makes the next frame able to draw it.
                 */
                request_flags(input, *session, pair);
                const auto base_texture =
                    image_texture(input, *session, pair.base);
                const auto quote_texture =
                    image_texture(input, *session, pair.quote);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(instrument->instrument_id.c_str());
                /*
                 * The row's hit target is one selectable spanning the row, and
                 * it is issued in the first column so its rectangle starts where
                 * the row starts. Everything after it is drawn on top of it.
                 */
                ImGui::Selectable("##instrument", false,
                    ImGuiSelectableFlags_SpanAllColumns
                        | ImGuiSelectableFlags_AllowDoubleClick
                        | ImGuiSelectableFlags_AllowOverlap);
                const bool opened = ImGui::IsItemHovered()
                    && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                if (instrument->stale)
                    ImGui::SetItemTooltip(
                        "%s\n%s \u00b7 %s\nEvery source behind it is stale.",
                        instrument->instrument_id.c_str(),
                        instrument->instrument_type.c_str(),
                        instrument->quote_type.c_str());
                else
                    ImGui::SetItemTooltip("%s\n%s \u00b7 %s",
                        instrument->instrument_id.c_str(),
                        instrument->instrument_type.c_str(),
                        instrument->quote_type.c_str());
                /*
                 * On the selectable's line, not under it: a cell that holds two
                 * items makes every row twice as tall as its text, which turns a
                 * forty-row list into a screenful of five.
                 */
                ImGui::SameLine(0.0f, 0.0f);
                std::array<char, 16> badge{};
                ImGui::TextDisabled("%s", kind_badge(instrument->kind, badge));

                ImGui::TableNextColumn();
                draw_row_name(instrument->name, base_texture, quote_texture);
                if (opened)
                    state.market_open_error
                        = open_instrument(input, *session, *instrument);

                ImGui::TableNextColumn();
                /*
                 * One line, because a column of stacked provider names makes
                 * every row three lines tall and the list unreadable, and
                 * because a provider list is a fact about the row rather than a
                 * paragraph under it. Built in a stack buffer so a steady frame
                 * still allocates nothing per row.
                 */
                std::array<char, 128> provider_text{};
                std::size_t used = 0;
                for (const auto& held : instrument->sources) {
                    const auto code = std::string_view{held.provider_code};
                    const std::size_t lead = used == 0 ? 0 : 2;
                    if (used + lead + code.size() + 1 > provider_text.size())
                        break;
                    if (lead != 0) {
                        provider_text[used++] = ',';
                        provider_text[used++] = ' ';
                    }
                    code.copy(provider_text.data() + used, code.size());
                    used += code.size();
                }
                provider_text[used] = '\0';
                if (used == 0)
                    ImGui::TextDisabled("%s", "-");
                else
                    ImGui::TextDisabled("%s", provider_text.data());

                ImGui::TableNextColumn();
                if (instrument->axes.empty())
                    ImGui::TextDisabled("%s", "-");
                for (std::size_t i = 0; i < instrument->axes.size(); ++i) {
                    const auto& axis = instrument->axes[i];
                    ImGui::TextDisabled("%s%zu %s", i == 0 ? "" : " \u00b7 ",
                        axis.values.size(), axis.field.c_str());
                }

                ImGui::TableNextColumn();
                /*
                 * The age is the deployment's own count for the source the row
                 * opens through, not this client's subtraction of two clocks.
                 */
                if (instrument->stale)
                    ImGui::TextDisabled("stale");
                else if (source != nullptr && source->age_seconds != 0)
                    ImGui::TextDisabled("%llds",
                        static_cast<long long>(source->age_seconds));
                else
                    ImGui::TextDisabled("%s", "-");

                ImGui::TableNextColumn();
                if (source != nullptr && mini_plot_button("Open a mini plot"))
                    request_series_window(input, *session,
                        domain::window_kind::mini_plot, source->series_id,
                        instrument->name,
                        chart_span_ns(input.market_view.chart_span));
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    ImGui::TextDisabled(
        "Double-click an instrument to open it: a curve opens its term "
        "structure, a pair its chart, a surface its volatility.");
    draw_foot();
    ImGui::PopID();
}

}

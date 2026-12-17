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
#include "hedgr.ui/render/series_browser_view.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_set>

namespace hedgr::ui::render {

namespace domain = hedgr::model::domain;

std::string_view opening_source_of(const domain::market_instrument& instrument) {
    const domain::instrument_source* observed = nullptr;
    const domain::instrument_source* priced = nullptr;
    for (const auto& source : instrument.sources) {
        if (domain::is_reference_source(source))
            continue;
        if (priced == nullptr)
            priced = &source;
        if (source.as_of_ns == 0)
            continue;
        if (!source.stale)
            return source.series_id;
        if (observed == nullptr)
            observed = &source;
    }
    if (observed != nullptr)
        return observed->series_id;
    if (priced != nullptr)
        return priced->series_id;
    return instrument.sources.empty() ? std::string_view{}
                                      : instrument.sources.front().series_id;
}

namespace {

namespace domain = hedgr::model::domain;

[[nodiscard]] bool contains_ci(std::string_view haystack,
    std::string_view needle) {
    if (needle.empty())
        return true;
    const auto lower = [](char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    };
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (lower(haystack[i + j]) != lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

/**
 * @brief Whether the text @p filter names something about @p instrument.
 *
 * The deployment's own facts and nothing read off them: the name it gave the
 * instrument, its currencies, its instrument and quote types, and the providers
 * behind it. A person types `aud` expecting both the AUD rates and every pair
 * quoted in AUD from either side, and the name of a pair already carries both
 * sides; the currency fields are consulted beside it so an instrument whose
 * name is a curve id is still found by its currency.
 */
[[nodiscard]] bool names_text(const domain::market_instrument& instrument,
    std::string_view filter) {
    if (contains_ci(instrument.name, filter)
        || contains_ci(instrument.currency, filter)
        || contains_ci(instrument.base_currency, filter)
        || contains_ci(instrument.quote_currency, filter)
        || contains_ci(instrument.instrument_type, filter)
        || contains_ci(instrument.quote_type, filter))
        return true;
    for (const auto& source : instrument.sources)
        if (contains_ci(source.provider_code, filter))
            return true;
    return false;
}

}

bool update_series_browser_view(series_browser_view& view,
    const series_browser_query& query,
    const std::vector<domain::market_instrument>& instruments) {
    const bool hidden_changed =
        view.hidden_providers.size() != query.hidden_providers.size()
        || !std::equal(view.hidden_providers.begin(),
            view.hidden_providers.end(), query.hidden_providers.begin());
    if (view.builds != 0 && view.generation == query.generation
        && view.filter == query.filter && view.kind == query.kind
        && view.provider == query.provider && !hidden_changed)
        return false;
    ++view.builds;
    view.generation = query.generation;
    view.filter = query.filter;
    view.kind = query.kind;
    view.provider = query.provider;
    view.hidden_providers.assign(query.hidden_providers.begin(),
        query.hidden_providers.end());

    const auto hidden = [&](std::string_view code) {
        return std::find(query.hidden_providers.begin(),
                   query.hidden_providers.end(), code)
            != query.hidden_providers.end();
    };
    /*
     * An instrument is listed while it still has a provider to show. Hiding a
     * reference provider must not hide a curve a data vendor also quotes, so
     * the test is whether anything visible is left, not whether anything is
     * hidden. A hidden source that holds current data still counts: a
     * deployment may quote a curve only through a reference provider, and
     * hiding that would hide every curve it has.
     */
    const auto sourced = [&](const domain::market_instrument& instrument) {
        if (instrument.sources.empty())
            return true;
        return std::any_of(instrument.sources.begin(),
            instrument.sources.end(), [&](const auto& source) {
                return !hidden(source.provider_code)
                    || (source.as_of_ns != 0 && !source.stale);
            });
    };
    const auto names_provider = [](const domain::market_instrument& instrument,
                                    std::string_view code) {
        return std::any_of(instrument.sources.begin(),
            instrument.sources.end(), [&](const auto& source) {
                return source.provider_code == code;
            });
    };

    view.rows.clear();
    view.kinds.clear();
    view.providers.clear();
    /*
     * The facets come from every instrument that can be listed, before the
     * kind, provider and text cuts: a kind with no instrument is not offered,
     * yet choosing one kind or typing a filter never takes the others out of
     * the combos, nor drops the provider chosen. The kinds keep the
     * deployment's order, which is why they need no ranking of their own; the
     * providers are sorted so the combo reads alphabetically whatever order
     * the instruments arrived in.
     */
    for (std::size_t i = 0; i < instruments.size(); ++i) {
        const auto& instrument = instruments[i];
        if (!sourced(instrument))
            continue;
        if (std::find(view.kinds.begin(), view.kinds.end(), instrument.kind)
            == view.kinds.end())
            view.kinds.push_back(instrument.kind);
        for (const auto& source : instrument.sources)
            if (std::find(view.providers.begin(), view.providers.end(),
                    source.provider_code)
                == view.providers.end())
                view.providers.push_back(source.provider_code);
        if (!query.kind.empty() && instrument.kind != query.kind)
            continue;
        if (!query.provider.empty()
            && !names_provider(instrument, query.provider))
            continue;
        if (!names_text(instrument, query.filter))
            continue;
        view.rows.push_back(static_cast<std::uint32_t>(i));
    }
    std::sort(view.providers.begin(), view.providers.end());
    return true;
}

bool update_party_list(party_list& list, std::string_view serialised,
    std::string_view session_party, std::string_view session_party_name) {
    if (list.builds != 0 && list.source == serialised
        && list.session_party == session_party
        && list.session_party_name == session_party_name)
        return false;
    ++list.builds;
    list.source = serialised;
    list.session_party = session_party;
    list.session_party_name = session_party_name;

    list.text.clear();
    list.entries.clear();
    while (!serialised.empty()) {
        const auto record_end = serialised.find('\x1e');
        const auto record = serialised.substr(0, record_end);
        const auto unit = record.find('\x1f');
        if (unit != std::string_view::npos) {
            const auto id_at = static_cast<std::uint32_t>(list.text.size());
            list.text.append(record.substr(0, unit));
            list.text.push_back('\0');
            const auto name_at = static_cast<std::uint32_t>(list.text.size());
            list.text.append(record.substr(unit + 1));
            list.text.push_back('\0');
            list.entries.push_back({id_at, name_at});
        }
        if (record_end == std::string_view::npos)
            break;
        serialised.remove_prefix(record_end + 1);
    }
    if (list.entries.empty() && !session_party.empty()) {
        const auto id_at = static_cast<std::uint32_t>(list.text.size());
        list.text.append(session_party);
        list.text.push_back('\0');
        const auto name_at = static_cast<std::uint32_t>(list.text.size());
        list.text.append(session_party_name);
        list.text.push_back('\0');
        list.entries.push_back({id_at, name_at});
    }

    /*
     * The option array a foot control borrows, built once with the parse.
     * text stops growing above, so the pointers it hands out stay valid until
     * the next parse.
     */
    list.names.clear();
    list.names.reserve(list.entries.size());
    for (std::size_t i = 0; i < list.entries.size(); ++i)
        list.names.push_back(list.name(i));
    return true;
}

}

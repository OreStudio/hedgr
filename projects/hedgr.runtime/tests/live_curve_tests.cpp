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
#include "hedgr.runtime/service/read_service.hpp"
#include "hedgr.runtime/worker/curve_worker.hpp"
#include "hedgr.runtime/worker/market_worker.hpp"
#include "hedgr.ui/render/series_browser_view.hpp"
#include "hedgr.session/transport/session_client.hpp"
#include "hedgr.session/transport/session_link.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <format>
#include <algorithm>
#include <map>
#include <set>
#include <set>
#include <string>
#include <vector>

/*
 * The check the window cannot make for itself: Hedgr's own read path, over a
 * real deployment, for the curve a person clicked.
 *
 * Every wrong answer this window has given - "1D", a single point, an empty
 * plot - was a claim about this path that nothing tested end to end. A probe of
 * the protocol proves the deployment answers; this proves the code that the
 * window runs turns that answer into a ladder.
 *
 * Hidden, with the live environment:
 *
 *     HEDGR_LIVE_URL=nats://localhost:20405 \
 *     HEDGR_LIVE_PREFIX=ores.dev.brave_hopper \
 *     HEDGR_LIVE_PRINCIPAL=super_admin HEDGR_LIVE_PASSWORD=... \
 *     HEDGR_LIVE_CA=<checkout>/build/keys/nats/ca.crt \
 *     HEDGR_LIVE_CERT=<checkout>/build/keys/nats/ores.shell.crt \
 *     HEDGR_LIVE_KEY=<checkout>/build/keys/nats/ores.shell.key \
 *     hedgr.runtime.tests "[.live-curve]"
 *
 * `HEDGR_LIVE_CURVE` names the curve by its label, for example
 * `IR AUD IR_SWAP`; without it the first composite IR series is used.
 */
TEST_CASE("live curve: the window's own read of one curve", "[.live-curve]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    namespace transport = hedgr::session::transport;
    transport::session_options options;
    options.nats_url = url;
    if (const auto* prefix = std::getenv("HEDGR_LIVE_PREFIX"))
        options.subject_prefix = prefix;
    options.wire_format = "msgpack";
    if (const auto* ca = std::getenv("HEDGR_LIVE_CA"))
        options.tls_ca = ca;
    if (const auto* cert = std::getenv("HEDGR_LIVE_CERT"))
        options.tls_cert = cert;
    if (const auto* key = std::getenv("HEDGR_LIVE_KEY"))
        options.tls_key = key;

    transport::session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    const auto catalogue = session.market_series(500);
    REQUIRE(catalogue.has_value());
    const auto* wanted = std::getenv("HEDGR_LIVE_CURVE");
    const transport::market_series_summary* chosen = nullptr;
    std::printf("catalogue: %zu rows\n", catalogue->size());
    for (const auto& row : *catalogue) {
        if (row.asset_class != "IR")
            continue;
        if (wanted != nullptr && row.label != wanted) {
            std::printf("  IR '%s' tenor='%s' curve='%s'\n", row.label.c_str(),
                row.tenor.c_str(), row.curve_key.c_str());
            continue;
        }
        if (wanted == nullptr && !row.tenor.empty())
            continue;
        std::printf("curve '%s' id=%s provider='%s' identity='%s' uri=%s\n",
            row.label.c_str(), row.id.c_str(), row.provider_code.c_str(),
            row.identity.empty() ? "(none)" : row.identity.instrument_type.c_str(),
            row.oresmd_uri.c_str());
        chosen = &row;
        break;
    }
    REQUIRE(chosen != nullptr);
    if (chosen == nullptr)
        return;

    /*
     * The request the window builds: the clicked series, no tenor of its own,
     * and the identity the catalogue parsed for it.
     */
    hedgr::runtime::worker::curve_request request{.key = chosen->curve_key.empty()
            ? chosen->id
            : chosen->curve_key,
        .label = chosen->label,
        .published = false,
        .member_ids = {chosen->id},
        .member_tenors = {std::string{}},
        .member_identity = chosen->identity};

    transport::session_client_link link(session);
    hedgr::model::event::event answer;
    answer.curve_key = request.key;
    hedgr::runtime::worker::run_curve_read(link, request, answer);
    std::printf("read: %zu pillars, %zu instants, message '%s'\n",
        answer.curve_pillars.size(), answer.curve_as_of_ns.size(),
        answer.message.c_str());
    for (std::size_t i = 0; i < answer.curve_pillars.size(); ++i)
        std::printf("  %s", answer.curve_pillars[i].c_str());
    std::printf("\n");
    std::fflush(stdout);

    /* The window draws one point when this is short, and that is the bug. */
    REQUIRE(answer.message.empty());
    REQUIRE(answer.curve_pillars.size() >= 2);
    REQUIRE(answer.curve_pillars.size() == answer.curve_values.size()
        / answer.curve_as_of_ns.size());
    session.disconnect();
}

/*
 * What an interest-rate curve actually is, from the catalogue alone.
 *
 * A swap ladder is not series that differ by `tenor`: every rung is a series
 * whose identity differs by `fwd_start`, and the tenor is the same `1D` all the
 * way up. Grouping by "the URI without its tenor" therefore answers with one
 * rung, which is what the window has been drawing. This groups by the identity
 * instead, finds the field that varies inside a group, and prints the ladder
 * that field names - the grouping the window will use.
 *
 *     ... HEDGR_LIVE_* ... hedgr.runtime.tests "[.live-curve-shape]"
 */
TEST_CASE("live curve: the rungs a curve's series name", "[.live-curve-shape]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    namespace transport = hedgr::session::transport;
    transport::session_options options;
    options.nats_url = url;
    if (const auto* prefix = std::getenv("HEDGR_LIVE_PREFIX"))
        options.subject_prefix = prefix;
    options.wire_format = "msgpack";
    if (const auto* ca = std::getenv("HEDGR_LIVE_CA"))
        options.tls_ca = ca;
    if (const auto* cert = std::getenv("HEDGR_LIVE_CERT"))
        options.tls_cert = cert;
    if (const auto* key = std::getenv("HEDGR_LIVE_KEY"))
        options.tls_key = key;

    transport::session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    const auto catalogue = session.market_series(500);
    REQUIRE(catalogue.has_value());

    /*
     * What the chooser lists for one currency, in the shape the browser groups
     * it: the curve label, the party, the provider and the rungs. The point is
     * to see why several rows can carry one name.
     */
    if (const auto* wanted = std::getenv("HEDGR_LIVE_CURVES"); wanted != nullptr) {
        std::map<std::string, std::size_t> rows_per_label;
        for (const auto& row : *catalogue) {
            if (row.curve_label.empty() || row.curve_label.find(wanted)
                    == std::string::npos)
                continue;
            std::printf("curve '%s' series %s tenor='%s' party='%s' "
                        "provider='%s'\n",
                row.curve_label.c_str(), row.id.c_str(), row.tenor.c_str(),
                row.party_id.c_str(), row.provider_code.c_str());
        }
        const auto published = session.published_curves(100);
        if (published) {
            for (const auto& curve : *published) {
                std::printf("published '%s' series=%s points=%u\n",
                    curve.label.c_str(), curve.series_id.c_str(),
                    curve.points);
            }
        } else {
            std::printf("published curves refused: %s\n",
                published.error().message.c_str());
        }
        std::fflush(stdout);
    }

    /*
     * What the browser's IR list would hold for each party the login may act
     * as: the tick curves scoped to that party, and the published curves whose
     * series belong to it. This is the shape the list is built from, so a name
     * that appears several times can be traced to what makes the rows differ.
     */
    if (std::getenv("HEDGR_LIVE_LIST") != nullptr) {
        const auto published = session.published_curves(200);
        for (const auto& party : signed_in->parties) {
            std::set<std::string> curve_keys;
            for (const auto& row : *catalogue) {
                if (row.asset_class != "IR" || row.party_id != party.id
                    || row.curve_key.empty())
                    continue;
                curve_keys.insert(row.curve_key);
            }
            std::size_t own_published = 0;
            std::size_t unknown_party = 0;
            if (published) {
                for (const auto& curve : *published) {
                    const auto found = std::find_if(catalogue->begin(),
                        catalogue->end(), [&](const auto& row) {
                            return row.id == curve.series_id;
                        });
                    if (found == catalogue->end())
                        ++unknown_party;
                    else if (found->party_id == party.id)
                        ++own_published;
                }
            }
            std::printf("party '%s' (%s): %zu tick curves, %zu published, "
                        "%zu published whose series the catalogue does not list\n",
                party.name.c_str(), party.id.c_str(), curve_keys.size(),
                own_published, unknown_party);
            /*
             * The labels a party holds more than one curve under. This is the
             * "four AONIA curves" question: one name, several rows, and the key
             * and provider are what tell them apart.
             */
            std::map<std::string, std::set<std::string>> labels;
            for (const auto& row : *catalogue) {
                if (row.asset_class != "IR" || row.party_id != party.id
                    || row.curve_key.empty())
                    continue;
                labels[row.curve_label].insert(row.curve_key + " by "
                    + row.provider_code);
            }
            for (const auto& [label, keys] : labels) {
                if (keys.size() < 2)
                    continue;
                std::printf("    '%s' holds %zu curves:\n", label.c_str(),
                    keys.size());
                for (const auto& key : keys)
                    std::printf("        %s\n", key.c_str());
            }
        }
        std::printf("published curves in total: %zu\n",
            published ? published->size() : 0);
        std::fflush(stdout);
    }

    /* Group by everything the rung must not vary, then look at what varies. */
    std::map<std::string, std::vector<const transport::market_series_summary*>>
        groups;
    for (const auto& row : *catalogue) {
        if (row.asset_class != "IR" || row.identity.empty())
            continue;
        auto key = std::format("{}|{}|{}|{}|{}|{}|{}", row.identity.asset,
            row.identity.scope, row.identity.instrument_type,
            row.identity.quote_type, row.tenor, row.identity.party_id,
            row.identity.provider_code);
        groups[key].push_back(&row);
    }
    for (const auto& [key, rows] : groups) {
        if (rows.size() < 2)
            continue;
        std::printf("group '%s' holds %zu series\n", key.c_str(), rows.size());
        if (const auto* wanted = std::getenv("HEDGR_LIVE_LABEL");
            wanted != nullptr && key.find(wanted) == std::string::npos)
            continue;
        /* Which identity field differs among the rows of this group? */
        for (std::size_t f = 0; f < rows.front()->identity.fields.size(); ++f) {
            std::set<std::string> texts;
            for (const auto* row : rows) {
                if (f < row->identity.fields.size())
                    texts.insert(row->identity.fields[f].text);
            }
            if (texts.size() < 2)
                continue;
            std::printf("  varies: '%s' ->",
                rows.front()->identity.fields[f].name.c_str());
            for (const auto& text : texts)
                std::printf(" %s", text.c_str());
            std::printf("\n");
        }
    }

    /*
     * A label that names several rows: what tells them apart? If it is a time,
     * the browser has to show the time, because four rows under one name are
     * four curves a person cannot tell apart.
     */
    if (const auto* label = std::getenv("HEDGR_LIVE_ROW")) {
        std::size_t printed = 0;
        for (const auto& row : *catalogue) {
            if (row.label != label)
                continue;
            std::printf("row %s tenor='%s' curve_key='%s' curve_label='%s' "
                        "party='%s' provider='%s'\n",
                row.id.c_str(), row.tenor.c_str(), row.curve_key.c_str(),
                row.curve_label.c_str(), row.party_id.c_str(),
                row.provider_code.c_str());
            /* What a flag is read from: the schema's subject and the type. */
            std::printf("    identity asset='%s' subject='%s' instrument='%s' "
                        "quote='%s'\n",
                row.identity.asset.c_str(), row.identity.scope.c_str(),
                row.identity.instrument_type.c_str(),
                row.identity.quote_type.c_str());
            for (const auto& field : row.identity.fields)
                std::printf("    %s='%s'\n", field.name.c_str(),
                    field.text.c_str());
            if (++printed == 5)
                break;
        }
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * What every curve instrument in the market window opens, read as the window
 * reads it.
 *
 * The browser opens a curve instrument as the deployment's published curve
 * when the catalogue lists its source under the published curves, and
 * otherwise gathers the source's curve from the series catalogue and reads it
 * as a term structure. This replays that choice for each curve instrument -
 * the same catalogue read, the same source choice and the same grouping - and
 * issues the read the window would, so a refusal is seen here before a person
 * opens the row.
 *
 *     ... HEDGR_LIVE_* ... hedgr.runtime.tests "[.live-market-curves]"
 */
TEST_CASE("live market window: what each curve instrument opens",
    "[.live-market-curves]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    namespace transport = hedgr::session::transport;
    namespace domain = hedgr::model::domain;
    namespace worker = hedgr::runtime::worker;
    transport::session_options options;
    options.nats_url = url;
    if (const auto* prefix = std::getenv("HEDGR_LIVE_PREFIX"))
        options.subject_prefix = prefix;
    options.wire_format = "msgpack";
    if (const auto* ca = std::getenv("HEDGR_LIVE_CA"))
        options.tls_ca = ca;
    if (const auto* cert = std::getenv("HEDGR_LIVE_CERT"))
        options.tls_cert = cert;
    if (const auto* key = std::getenv("HEDGR_LIVE_KEY"))
        options.tls_key = key;
    options.request_timeout = std::chrono::seconds{120};

    transport::session_client session(options);
    REQUIRE(session.connect());
    REQUIRE(session.authenticate(principal, password).has_value());
    transport::session_client_link link(session);

    /* The catalogue the browser holds: its series and its published curves. */
    hedgr::model::event::event catalogue;
    worker::run_market_read(link,
        worker::read_request{worker::catalogue_request{}}, catalogue);
    REQUIRE(catalogue.message.empty());
    std::printf("catalogue: %zu series, %zu published curves\n",
        catalogue.series.size(), catalogue.published_curves.size());

    const auto instruments
        = link.list_instruments(domain::instrument_filter{.kinds = {"curve"}});
    REQUIRE(instruments.has_value());

    std::size_t published = 0;
    std::size_t unlisted = 0;
    std::size_t no_source = 0;
    std::size_t opened = 0;
    std::map<std::string, std::vector<std::string>> refused;
    for (const auto& instrument : *instruments) {
        const auto series_id = hedgr::ui::render::opening_source_of(instrument);
        if (series_id.empty()) {
            ++no_source;
            continue;
        }
        if (std::any_of(catalogue.published_curves.begin(),
                catalogue.published_curves.end(), [&](const auto& curve) {
                    return curve.series_id == series_id;
                })) {
            ++published;
            continue;
        }
        const auto row = std::find_if(catalogue.series.begin(),
            catalogue.series.end(),
            [&](const auto& r) { return r.id == series_id; });
        if (row == catalogue.series.end()) {
            /*
             * The browser opens this with no members, which the term-structure
             * read takes as a published curve under the series id: a curve the
             * published list does not name.
             */
            ++unlisted;
            std::printf("  unlisted '%s' source %.*s\n", instrument.name.c_str(),
                static_cast<int>(series_id.size()), series_id.data());
            continue;
        }

        auto group = hedgr::ui::render::curve_of(catalogue.series, *row);
        if (group.members.empty()) {
            group.members.push_back(&*row);
            group.rungs.push_back(row->tenor);
        }
        worker::curve_request request{
            .key = row->curve_key.empty() ? row->id : row->curve_key,
            .label = instrument.name,
            .published = false,
            .member_ids = {},
            .member_tenors = group.rungs};
        for (const auto* member : group.members)
            request.member_ids.push_back(member->id);
        if (request.member_tenors.front().empty())
            request.member_identity = row->identity;

        hedgr::model::event::event answer;
        answer.curve_key = request.key;
        worker::run_curve_read(link, request, answer);
        if (answer.message.empty() && answer.curve_pillars.size() >= 2) {
            ++opened;
            continue;
        }
        const auto reason = answer.message.empty()
            ? std::format("{} pillars", answer.curve_pillars.size())
            : answer.message;
        refused[reason].push_back(std::format("{} ({} members, uri {})",
            instrument.name, group.members.size(), row->uri));
    }

    std::size_t refused_count = 0;
    for (const auto& [reason, names] : refused) {
        refused_count += names.size();
        std::printf("refused x%zu: %s\n", names.size(), reason.c_str());
        for (std::size_t i = 0; i < names.size() && i < 3; ++i)
            std::printf("    %s\n", names[i].c_str());
    }
    std::printf("%zu curve instruments: %zu published, %zu opened, %zu "
                "refused, %zu unlisted, %zu without a source\n",
        instruments->size(), published, opened, refused_count, unlisted,
        no_source);
    std::fflush(stdout);
    session.disconnect();

    CHECK(refused_count == 0);
    CHECK(unlisted == 0);
}

/**
 * @brief What a deployment's tenant holds as currency flags.
 *
 * A flag is an image a currency row names, so an empty map is a tenant whose
 * currency rows name none - a fact about the deployment, not about the drawing
 * code. Run it to tell the two apart:
 *
 *     HEDGR_LIVE_URL=... ... hedgr.runtime.tests "[.live-flags]"
 */
TEST_CASE("live flags: the currency images a tenant holds", "[.live-flags]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    namespace transport = hedgr::session::transport;
    transport::session_options options;
    options.nats_url = url;
    if (const auto* prefix = std::getenv("HEDGR_LIVE_PREFIX"))
        options.subject_prefix = prefix;
    options.wire_format = "msgpack";
    if (const auto* ca = std::getenv("HEDGR_LIVE_CA"))
        options.tls_ca = ca;
    if (const auto* cert = std::getenv("HEDGR_LIVE_CERT"))
        options.tls_cert = cert;
    if (const auto* key = std::getenv("HEDGR_LIVE_KEY"))
        options.tls_key = key;

    transport::session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    std::printf("tenant=%s (%s)\n", signed_in->tenant_name.c_str(),
        signed_in->tenant_id.c_str());

    /*
     * The bytes, not only the map: a currency row that names an image is no use
     * if the tenant may not read that image, and the two failures look the same
     * on screen - no flag.
     */
    const auto aud = session.image_by_id("49ac7e29-76ea-4bdc-a4a6-211b63465db1");
    if (!aud)
        std::printf("AUD image refused: %s (%s)\n", aud.error().message.c_str(),
            aud.error().detail.c_str());
    else
        std::printf("AUD image: %zu bytes, mime '%s'\n", aud->data.size(),
            aud->mime_type.c_str());

    const auto images = session.currency_images();
    if (!images) {
        std::printf("currency images refused: %s (%s)\n",
            images.error().message.c_str(), images.error().detail.c_str());
    } else {
        std::printf("currency images: %zu\n", images->size());
        for (const auto& image : *images)
            std::printf("  %s -> %s\n", image.currency.c_str(),
                image.image_id.c_str());
    }
    std::fflush(stdout);
    session.disconnect();
}

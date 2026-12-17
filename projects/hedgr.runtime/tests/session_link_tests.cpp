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
#include "fake_link.hpp"
#include "hedgr.runtime/worker/crm_names_worker.hpp"
#include "hedgr.runtime/worker/image_map_worker.hpp"
#include "hedgr.runtime/worker/image_worker.hpp"
#include "hedgr.runtime/worker/curve_worker.hpp"
#include "hedgr.runtime/worker/surface_worker.hpp"
#include "hedgr.runtime/worker/market_worker.hpp"
#include "hedgr.session/market/tick_stream.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace model = hedgr::model;
namespace worker = hedgr::runtime::worker;
namespace session = hedgr::session::transport;

using fake_link = hedgr::testing::fake_session_link;

}

TEST_CASE("an image answer fills the event's type and bytes", "[link]") {
    fake_link link;
    link.image.mime_type = "image/png";
    link.image.data = {std::uint8_t{1}, std::uint8_t{2}};

    model::event::event fact;
    worker::run_image_read(link, "img-1", fact);
    CHECK(fact.mime_type == "image/png");
    CHECK(fact.bytes == std::vector<std::uint8_t>{1, 2});
    CHECK(fact.message.empty());
    CHECK(link.image_calls == 1);
}

TEST_CASE("a missing image becomes the event's message", "[link]") {
    fake_link link;
    link.image_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "no such image"};

    model::event::event fact;
    worker::run_image_read(link, "img-1", fact);
    CHECK(fact.bytes.empty());
    CHECK(fact.message == "no such image");
}

TEST_CASE("the currency image map becomes the event's refs", "[link]") {
    fake_link link;
    link.images = {
        session::session_client::currency_image{.currency = "EUR",
            .image_id = "img-eur"},
        session::session_client::currency_image{.currency = "USD",
            .image_id = "img-usd"}};

    model::event::event fact;
    worker::run_image_map_read(link, fact);
    REQUIRE(fact.image_refs.size() == 2);
    CHECK(fact.image_refs[0].currency == "EUR");
    CHECK(fact.image_refs[1].image_id == "img-usd");
}

TEST_CASE("a party's CRM names become the event's list", "[link]") {
    fake_link link;
    link.names = {"majors", "minors"};

    model::event::event fact;
    worker::run_crm_names_read(link, "p", fact);
    CHECK(fact.crm_names == std::vector<std::string>{"majors", "minors"});
    CHECK(fact.message.empty());
    CHECK(link.names_calls == 1);
}

TEST_CASE("a refused CRM names read becomes the event's message", "[link]") {
    fake_link link;
    link.names_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "names refused"};

    model::event::event fact;
    worker::run_crm_names_read(link, "p", fact);
    CHECK(fact.crm_names.empty());
    CHECK(fact.message == "names refused");
}

TEST_CASE("a refused published curve becomes the event's message",
    "[link][term]") {
    /*
     * The refusal is the answer: nothing is assembled from the curve's tenors
     * in its place, so the window shows why the deployment said no.
     */
    fake_link link;
    link.curve_sets_error = session::session_error{
        .code = session::session_errc::timeout, .message = "no answer"};

    model::event::event fact;
    worker::run_curve_read(link,
        worker::curve_request{.key = "c", .label = "IR GBP"}, fact);
    CHECK(fact.curve_pillars.empty());
    CHECK(fact.message == "no answer");
}

TEST_CASE("a published curve is read in one call, not one per tenor",
    "[link][term]") {
    fake_link link;
    link.curve_sets.push_back(session::curve_instant{
        .label = "EUR-ESTR",
        .series_id = "s-curve",
        .as_of_ns = 100,
        .state_code = "published",
        .points = {session::curve_point{.pillar = "2Y",
                       .value = 0.02, .numeric = true},
            session::curve_point{.pillar = "1Y",
                .value = 0.01, .numeric = true}}});

    model::event::event fact;
    worker::run_curve_read(link,
        worker::curve_request{.key = "s-curve", .label = "EUR-ESTR"}, fact);
    CHECK(fact.curve_pillars == std::vector<std::string>{"2Y", "1Y"});
    CHECK(fact.curve_as_of_ns == std::vector<std::int64_t>{100});
    CHECK(fact.curve_values == std::vector<double>{0.02, 0.01});
    CHECK(fact.message.empty());
}

TEST_CASE("a published curve the deployment states empty is a failure",
    "[link][term]") {
    fake_link link;
    link.curve_sets.push_back(session::curve_instant{
        .label = "EUR-ESTR", .series_id = "s-curve", .as_of_ns = 100});

    model::event::event fact;
    worker::run_curve_read(link,
        worker::curve_request{.key = "s-curve"}, fact);
    CHECK(fact.curve_pillars.empty());
    CHECK_FALSE(fact.message.empty());
}

namespace {

model::event::event market_read(fake_link& link, worker::read_request request) {
    auto fact = worker::read_event(request,
        model::domain::session_key{"market-i", "a"}, {});
    worker::run_market_read(link, request, fact);
    return fact;
}

worker::read_request catalogue_request() {
    return worker::catalogue_request{};
}

worker::read_request points_request() {
    return worker::market_points_request{.series_id = "s-1"};
}

}

TEST_CASE("a catalogue read carries its series and providers", "[link][market]") {
    fake_link link;
    link.catalogue.push_back(session::market_series_summary{
        .id = "s-1", .label = "FX EUR/USD", .provider_code = "bloomberg"});
    link.providers.push_back(model::domain::market_provider_row{
        .code = "bloomberg", .name = "Bloomberg", .kind = "data_vendor"});

    const auto fact = market_read(link, catalogue_request());
    CHECK(fact.kind == model::event::event_kind::series_catalogue);
    REQUIRE(fact.series.size() == 1);
    CHECK(fact.series[0].label == "FX EUR/USD");
    REQUIRE(fact.providers.size() == 1);
    CHECK(fact.providers[0].kind == "data_vendor");
    CHECK(fact.message.empty());
}

TEST_CASE("a catalogue read carries the curves the deployment publishes",
    "[link][market][curve]") {
    fake_link link;
    link.curve_heads.push_back(model::domain::published_curve{
        .label = "EUR-ESTR", .series_id = "s-curve", .points = 7});

    const auto fact = market_read(link, catalogue_request());
    REQUIRE(fact.published_curves.size() == 1);
    CHECK(fact.published_curves[0].label == "EUR-ESTR");
    CHECK(fact.published_curves[0].series_id == "s-curve");
    CHECK(fact.published_curves[0].points == 7);
    CHECK(fact.published_curves_error.empty());
    CHECK(fact.message.empty());
}

TEST_CASE("a failed curve read leaves the catalogue standing",
    "[link][market][curve]") {
    fake_link link;
    link.catalogue.push_back(session::market_series_summary{
        .id = "s-1", .label = "FX EUR/USD"});
    link.curves_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "curves refused"};

    const auto fact = market_read(link, catalogue_request());
    CHECK(fact.message.empty());
    REQUIRE(fact.series.size() == 1);
    CHECK(fact.published_curves.empty());
    CHECK(fact.published_curves_error == "curves refused");
}

TEST_CASE("a catalogue read carries the instruments the deployment groups by",
    "[link][market][instrument]") {
    fake_link link;
    link.catalogue.push_back(session::market_series_summary{
        .id = "s-curve", .label = "IR EUR EST R"});
    link.instruments.push_back(model::domain::market_instrument{
        .instrument_id = "i-curve", .kind = "curve", .name = "EUR-ESTR",
        .currency = "EUR", .instrument_type = "discount",
        .quote_type = "rate",
        .axes = {{.field = "term", .values = {"3M", "6M", "12M"}}},
        .sources = {{.provider_code = "ore",
            .provider_kind = "reference", .series_id = "s-curve",
            .as_of_ns = 1}},
        .party_id = "p1"});

    const auto fact = market_read(link, catalogue_request());
    CHECK(fact.kind == model::event::event_kind::series_catalogue);
    CHECK(fact.message.empty());
    /* The series still travel: a chart is interned from them, not from a row. */
    REQUIRE(fact.series.size() == 1);
    REQUIRE(fact.instruments.size() == 1);
    const auto& instrument = fact.instruments.front();
    CHECK(instrument.name == "EUR-ESTR");
    CHECK(instrument.kind == "curve");
    CHECK(instrument.currency == "EUR");
    REQUIRE(instrument.axes.size() == 1);
    CHECK(instrument.axes[0].field == "term");
    CHECK(instrument.axes[0].values.size() == 3);
    CHECK(instrument.sources.size() == 1);
    CHECK(instrument.sources[0].series_id == "s-curve");
    CHECK(fact.instruments_error.empty());
}

TEST_CASE("a failed instrument read leaves the catalogue standing and says why",
    "[link][market][instrument]") {
    fake_link link;
    link.catalogue.push_back(session::market_series_summary{
        .id = "s-1", .label = "FX EUR/USD"});
    link.instruments_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "instruments refused"};

    const auto fact = market_read(link, catalogue_request());
    CHECK(fact.message.empty());
    REQUIRE(fact.series.size() == 1);
    CHECK(fact.instruments.empty());
    CHECK(fact.instruments_error == "instruments refused");
}

TEST_CASE("a ladder read carries the rungs and the conventions they rest on",
    "[link][market][ladder]") {
    fake_link link;
    auto& held = link.ladder;
    held.currency = "AUD";
    held.instrument_type = "discount";
    held.as_of_ns = 1'760'000'000'000'000'000;
    held.provider_count = 1;
    held.tenor_convention = "RATES_SPOT_FORWARD";
    held.day_count_convention = "A365F";
    held.rungs = {
        {.tenor = "3M", .maturity = "2027-02-14", .year_fraction = 0.2521,
            .quotes = {{.provider_code = "ore", .value = 0.043015,
                .as_of_ns = 1'760'000'000'000'000'000, .age_seconds = 401}},
            .consensus = {.value = 0.042931, .method = "median",
                .providers_used = 13}}};

    const auto fact = market_read(link, worker::rate_ladder_request{
        .currency = "AUD", .instrument_type = "discount", .key = "aud|discount|"});
    CHECK(fact.kind == model::event::event_kind::rate_ladder);
    CHECK(fact.ladder_key == "aud|discount|");
    CHECK(fact.message.empty());
    REQUIRE(fact.ladder.rungs.size() == 1);
    const auto& rung = fact.ladder.rungs.front();
    CHECK(rung.tenor == "3M");
    CHECK(rung.maturity == "2027-02-14");
    CHECK(rung.year_fraction == 0.2521);
    CHECK(rung.consensus.method == "median");
    CHECK(rung.consensus.providers_used == 13);
    REQUIRE(rung.quotes.size() == 1);
    CHECK(rung.quotes.front().provider_code == "ore");
    CHECK(fact.ladder.tenor_convention == "RATES_SPOT_FORWARD");
    CHECK(fact.ladder.day_count_convention == "A365F");
}

TEST_CASE("a failed ladder read becomes the event's message",
    "[link][market][ladder]") {
    fake_link link;
    link.ladder_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "no ladder for AUD"};
    const auto fact = market_read(link, worker::rate_ladder_request{
        .currency = "AUD", .instrument_type = "discount", .key = "aud|discount|"});
    CHECK(fact.kind == model::event::event_kind::rate_ladder);
    CHECK(fact.ladder.rungs.empty());
    CHECK(fact.message == "no ladder for AUD");
}

TEST_CASE("a refused surface read says what it means and why",
    "[link][market][surface]") {
    /*
     * The deployment's own sentence is the only one an operator can act on:
     * "nothing is published at or before this instant" is a fact about the
     * desk, while "the read was refused" is not. The event carries both.
     */
    fake_link link;
    link.surface_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "the deployment refused the read",
        .detail = "No surface of EURUSD_SSVI is published at or before this "
                  "instant."};
    const auto request = worker::surface_request{.blueprint_id = "bp-1",
        .label = "EURUSD_SSVI"};
    auto fact = worker::read_event(request,
        model::domain::session_key{"market-i", "a"}, {});
    worker::run_surface_read(link, request, fact);
    CHECK(fact.kind == model::event::event_kind::vol_surface);
    CHECK(fact.message
        == "the deployment refused the read: No surface of EURUSD_SSVI is "
           "published at or before this instant.");
}

TEST_CASE("a points read carries its points", "[link][market]") {
    fake_link link;
    link.points_read.points = {
        session::market_point{.at_ns = 10, .value = 1.5},
        session::market_point{.at_ns = 20, .value = 1.6}};

    const auto fact = market_read(link, points_request());
    CHECK(fact.kind == model::event::event_kind::series_points);
    REQUIRE(fact.points.size() == 2);
    CHECK(fact.points[1].value == 1.6);
}

TEST_CASE("a failed points read becomes the event's message", "[link][market]") {
    fake_link link;
    link.points_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "the read was refused"};

    const auto fact = market_read(link, points_request());
    CHECK(fact.points.empty());
    CHECK(fact.message == "the read was refused");
}

TEST_CASE("the tick stream connects and resumes through the link", "[link][tick]") {
    fake_link link;
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    CHECK_FALSE(stream.connected());

    CHECK(stream.connect());
    CHECK(stream.connected());
    CHECK(link.connects == 1);
    CHECK(link.resumes == 1);

    stream.disconnect();
    CHECK_FALSE(stream.connected());
    CHECK(link.disconnects == 1);
}

TEST_CASE("the tick stream watches one feed per provider, the first ranked",
    "[link][tick]") {
    const auto chosen = hedgr::session::market::feeds_to_watch({
        {.provider_code = "orestudio", .feed_id = "backup", .precedence = 20},
        {.provider_code = "bloomberg", .feed_id = "bbg", .precedence = 1000},
        {.provider_code = "orestudio", .feed_id = "primary", .precedence = 10}});
    REQUIRE(chosen.size() == 2);
    CHECK(chosen[0].feed_id == "primary");
    CHECK(chosen[1].feed_id == "bbg");
}

namespace {

ores::nats::message route_change(std::string tenant) {
    ores::nats::message msg;
    msg.subject = "marketdata.v1.events.routes.updated";
    msg.headers["X-Tenant-Id"] = std::move(tenant);
    return msg;
}

bool watches(const fake_link& link, std::string_view feed_id) {
    return std::ranges::any_of(link.subscribed, [&](const auto& held) {
        return held.first.find(std::format(".{}.", feed_id))
            != std::string::npos;
    });
}

}

TEST_CASE("only the tenant's own route change makes the feeds due",
    "[link][tick]") {
    fake_link link;
    link.watchable_feeds = {{.provider_code = "bloomberg", .feed_id = "bbg"}};
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    int wakes = 0;
    stream.on_feeds_changed([&wakes]() { ++wakes; });
    REQUIRE(stream.connect());
    REQUIRE(stream.subscribe([](const auto&) {}));
    const auto now = std::chrono::steady_clock::now();
    CHECK_FALSE(stream.feeds_due(now));
    CHECK_FALSE(stream.feeds_due_at().has_value());

    link.deliver("marketdata.v1.events.routes.updated", route_change("other"));
    CHECK_FALSE(stream.feeds_due(now));
    CHECK(wakes == 0);

    link.deliver("marketdata.v1.events.subscriptions.created",
        route_change("tenant"));
    CHECK(stream.feeds_due(now));
    CHECK(wakes == 1);
}

TEST_CASE("feeds asked for again are rebuilt only when they changed",
    "[link][tick]") {
    fake_link link;
    link.watchable_feeds = {{.provider_code = "bloomberg", .feed_id = "bbg"}};
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    REQUIRE(stream.connect());
    REQUIRE(stream.subscribe([](const auto&) {}));
    const auto first = link.subscribed.size();
    CHECK(watches(link, "bbg"));

    /* Unchanged: the answer keeps what is watched and subscribes nothing. */
    link.deliver("marketdata.v1.events.routes.updated", route_change("tenant"));
    REQUIRE(stream.subscribe([](const auto&) {}));
    CHECK(link.subscribed.size() == first);
    CHECK(link.feed_reads == 2);
    CHECK_FALSE(stream.feeds_due(std::chrono::steady_clock::now()));

    /* A feed granted since: the stream watches it. */
    link.watchable_feeds.push_back({.provider_code = "ice", .feed_id = "ice-1"});
    link.deliver("marketdata.v1.events.routes.updated", route_change("tenant"));
    REQUIRE(stream.subscribe([](const auto&) {}));
    CHECK(link.subscribed.size() > first);
    CHECK(watches(link, "ice-1"));
}

TEST_CASE("a failed re-read keeps the feeds watched and falls due again",
    "[link][tick]") {
    fake_link link;
    link.watchable_feeds = {{.provider_code = "bloomberg", .feed_id = "bbg"}};
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    REQUIRE(stream.connect());
    REQUIRE(stream.subscribe([](const auto&) {}));

    link.watchable_feeds_error = session::session_error{
        .code = session::session_errc::timeout, .message = "no answer"};
    link.deliver("marketdata.v1.events.routes.updated", route_change("tenant"));
    CHECK_FALSE(stream.subscribe([](const auto&) {}));
    CHECK(stream.subscribed());

    /* Due again once the backoff ends, and not before. */
    const auto due_at = stream.feeds_due_at();
    REQUIRE(due_at.has_value());
    CHECK_FALSE(stream.feeds_due(*due_at - std::chrono::milliseconds{1}));
    CHECK(stream.feeds_due(*due_at));
}

TEST_CASE("ticks are watched even when route changes cannot be heard",
    "[link][tick]") {
    fake_link link;
    link.watchable_feeds = {{.provider_code = "bloomberg", .feed_id = "bbg"}};
    link.refused_subjects = "marketdata.v1.events.";
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    REQUIRE(stream.connect());

    REQUIRE(stream.subscribe([](const auto&) {}));
    CHECK(stream.subscribed());
    CHECK(watches(link, "bbg"));

    /* Owed a retry of the announcements, after a backoff rather than at once. */
    const auto due_at = stream.feeds_due_at();
    REQUIRE(due_at.has_value());
    CHECK_FALSE(stream.feeds_due(*due_at - std::chrono::milliseconds{1}));

    /* Once the subjects are accepted, the retry listens even though the feeds
       are unchanged. */
    link.refused_subjects.clear();
    const auto before = link.subscribed.size();
    std::this_thread::sleep_until(*due_at);
    REQUIRE(stream.subscribe([](const auto&) {}));
    CHECK(link.subscribed.size() == before + 1 + 6);
    CHECK_FALSE(stream.feeds_due_at().has_value());
}

TEST_CASE("a rebuild that fails keeps the old feeds and stays owed",
    "[link][tick]") {
    fake_link link;
    link.watchable_feeds = {{.provider_code = "bloomberg", .feed_id = "bbg"}};
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    REQUIRE(stream.connect());
    REQUIRE(stream.subscribe([](const auto&) {}));

    link.watchable_feeds.push_back({.provider_code = "ice", .feed_id = "ice-1"});
    link.refused_subjects = "marketdata.v1.ops.market_tick";
    link.deliver("marketdata.v1.events.routes.updated", route_change("tenant"));
    CHECK_FALSE(stream.subscribe([](const auto&) {}));
    CHECK(stream.subscribed());
    REQUIRE(stream.feeds_due_at().has_value());
    CHECK(stream.feeds_due(*stream.feeds_due_at()));
}

TEST_CASE("a refused feed read is not asked again until its backoff ends",
    "[link][tick]") {
    fake_link link;
    link.watchable_feeds_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "the deployment refused the read",
        .detail = "no party"};
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    hedgr::session::market::market_tick_stream stream(link, "token",
        "principal", "tenant", "party", codec);
    REQUIRE(stream.connect());

    CHECK_FALSE(stream.subscribe([](const auto&) {}));
    CHECK(stream.last_error() == "the deployment refused the read: no party");
    CHECK(link.feed_reads == 1);

    /* The actor retries every second; inside the backoff that costs nothing. */
    for (int i = 0; i < 5; ++i)
        CHECK_FALSE(stream.subscribe([](const auto&) {}));
    CHECK(link.feed_reads == 1);
    CHECK_FALSE(stream.subscribed());
}

TEST_CASE("an IR surface is read through its own operation, as a cube",
    "[link][market][surface]") {
    fake_link link;
    link.ir_surface.name = "USD-SWAPTION";
    link.ir_surface.expiries = {"1Y", "2Y"};
    link.ir_surface.terms = {"5Y", "10Y"};
    link.ir_surface.strikes = {"-1", "ATM", "+1"};
    link.ir_surface.values.assign(2 * 2 * 3, 0.008);
    link.surface_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "an IR blueprint is not an FX surface"};
    const auto request = worker::surface_request{.blueprint_id = "bp-ir",
        .label = "USD-SWAPTION", .base_currency = "USD",
        .kind = model::domain::surface_kind::ir};
    auto fact = worker::read_event(request,
        model::domain::session_key{"market-i", "a"}, {});
    worker::run_surface_read(link, request, fact);
    CHECK(link.ir_surface_reads == 1);
    CHECK(fact.message.empty());
    CHECK(fact.surface_terms == std::vector<std::string>{"5Y", "10Y"});
    CHECK(fact.surface_values.size() == 12);
}

TEST_CASE("a failed IR blueprint list leaves the FX list and its error alone",
    "[link][market][surface]") {
    /* An older deployment answers the FX list and has no IR operation. */
    fake_link link;
    link.blueprints = {session::surface_blueprint{.id = "bp-fx",
        .name = "EURUSD_SSVI", .base_currency = "EUR", .quote_currency = "USD"}};
    link.ir_blueprints_error = session::session_error{
        .code = session::session_errc::read_refused,
        .message = "no such operation"};
    const auto fact = market_read(link, catalogue_request());
    REQUIRE(fact.surface_blueprints.size() == 1);
    CHECK(fact.surface_blueprints[0].name == "EURUSD_SSVI");
    using model::domain::surface_kind;
    CHECK(fact.surface_blueprints_errors[index_of(surface_kind::fx)].empty());
    CHECK(fact.surface_blueprints_errors[index_of(surface_kind::ir)].find(
              "the IR surfaces could not be read")
        == 0);
}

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

/*
 * One datum URI is republished for every producer that feeds it, so the ticks a
 * party receives for `oresmd://fx/EUR?...` carry the vendor's values and the
 * demo producer's together. Routing on the URI alone plotted both on one chart,
 * which reads as a rate that jumps between two levels every second. These tests
 * hold the join that stops it: a tick names its producer, a series names its
 * provider, and the deployment's feeds say which producer serves which.
 */

#include "hedgr.runtime/worker/tick_sink.hpp"
#include <catch2/catch_all.hpp>
#include <string>
#include <vector>

namespace domain = hedgr::model::domain;
namespace worker = hedgr::runtime::worker;
using hedgr::model::state::series_handle;

namespace {

constexpr std::string_view eur_uri =
    "oresmd://fx/EUR?type=series&instrument=fx_spot&quote=rate&ccy=USD";

/** @brief A feed row: the producer name and the provider it serves. */
domain::market_feed_row feed(std::string name, std::string publisher) {
    return domain::market_feed_row{.name = std::move(name),
        .publisher_code = std::move(publisher),
        .service = "real_time"};
}

/** @brief One tick on the EUR datum, from @p source. */
hedgr::session::market::tick tick_from(std::string source, std::int64_t at_ns,
    double value) {
    return hedgr::session::market::tick{.series_uri = std::string{eur_uri},
        .source = std::move(source),
        .at_ns = at_ns,
        .value = value};
}

/** @brief The two producers bright_faraday names on the EUR datum. */
std::vector<domain::market_feed_row> bright_faraday_feeds() {
    return {feed("bloomberg-a", "bloomberg"), feed("demo-a", "demo")};
}

}

TEST_CASE("a series keeps its own publisher's ticks and no other's",
    "[sink][routing]") {
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "bloomberg");

    sink.on_tick(tick_from("bloomberg-a", 1'000, 1.176124));
    CHECK(sink.ticks() == 1);
    CHECK(sink.unattributed() == 0);

    /*
     * The demo producer's value for the same datum is the one that made the
     * chart saw between two levels: it is not this series'.
     */
    sink.on_tick(tick_from("demo-a", 2'000, 1.358619));
    CHECK(sink.ticks() == 1);
    CHECK(sink.unattributed() == 0);
}

TEST_CASE("two providers' series of one instrument each get their own ticks",
    "[sink][routing]") {
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "bloomberg");
    sink.watch(series_handle{1, 1}, std::string{eur_uri}, "demo");
    CHECK(sink.watched() == 2);

    sink.on_tick(tick_from("bloomberg-a", 1'000, 1.176124));
    sink.on_tick(tick_from("demo-a", 2'000, 1.358619));
    /* Both were placed, and each went to its own series rather than both. */
    CHECK(sink.ticks() == 2);
    CHECK(sink.watched() == 2);
}

TEST_CASE("a producer no feed names is reported and dropped",
    "[sink][routing]") {
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "bloomberg");

    sink.on_tick(tick_from("unknown-producer", 1'000, 1.0));
    CHECK(sink.ticks() == 0);
    CHECK(sink.unattributed() == 1);
}

TEST_CASE("a session with no feeds routes on the URI alone", "[sink][routing]") {
    /*
     * A failed feed read leaves the party's producers unnamed. Dropping every
     * tick would leave the chart empty, so the URI is all such a session has.
     */
    worker::tick_sink sink;
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "bloomberg");

    sink.on_tick(tick_from("bloomberg-a", 1'000, 1.176124));
    CHECK(sink.ticks() == 1);
    CHECK(sink.unattributed() == 0);
}

TEST_CASE("a series watched without a provider takes any producer's tick",
    "[sink][routing]") {
    /* A watch that names no provider cannot narrow, so it does not. */
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());
    sink.watch(series_handle{0, 1}, std::string{eur_uri});

    sink.on_tick(tick_from("demo-a", 1'000, 1.358619));
    CHECK(sink.ticks() == 1);
}

TEST_CASE("a provider's own series takes its ticks before one naming none",
    "[sink][routing]") {
    /*
     * The series naming no provider is watched first, so a first-match walk
     * would hand it every bloomberg tick and leave bloomberg's series empty.
     */
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());
    sink.watch(series_handle{0, 1}, std::string{eur_uri});
    sink.watch(series_handle{1, 1}, std::string{eur_uri}, "bloomberg");

    constexpr std::int64_t hour_ns = 3'600'000'000'000;
    sink.on_tick(tick_from("bloomberg-a", 1'000, 1.17));
    sink.on_tick(tick_from("bloomberg-a", 2 * hour_ns, 1.18));
    std::vector<hedgr::model::state::series_bucket> closed;
    REQUIRE(sink.drain(closed) > 0);
    for (const auto& bucket : closed)
        CHECK(bucket.series == series_handle{1, 1});

    /* A producer no series names still lands on the one naming none. */
    closed.clear();
    sink.on_tick(tick_from("demo-a", 3 * hour_ns, 1.35));
    sink.on_tick(tick_from("demo-a", 5 * hour_ns, 1.36));
    REQUIRE(sink.drain(closed) > 0);
    CHECK(std::ranges::any_of(closed, [](const auto& bucket) {
        return bucket.series == series_handle{0, 1};
    }));
}

TEST_CASE("rewatching the same series and provider keeps its buckets",
    "[sink][routing]") {
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "bloomberg");
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "bloomberg");
    CHECK(sink.watched() == 1);

    /* A different provider under the same URI is a different series of data. */
    sink.watch(series_handle{0, 1}, std::string{eur_uri}, "demo");
    CHECK(sink.watched() == 1);
}

TEST_CASE("a set watch states the whole routed set", "[sink][routing]") {
    worker::tick_sink sink;
    sink.set_feeds(bright_faraday_feeds());

    const std::vector<worker::watch_target> wanted{
        {.series = series_handle{0, 1},
            .canonical_uri = std::string{eur_uri},
            .provider_code = "bloomberg"},
        {.series = series_handle{1, 1},
            .canonical_uri = std::string{eur_uri},
            .provider_code = "demo"}};
    sink.set_watch(wanted);
    CHECK(sink.watched() == 2);

    sink.set_watch(std::span{wanted}.first(1));
    CHECK(sink.watched() == 1);

    /* The dropped series' producer no longer lands anywhere. */
    sink.on_tick(tick_from("demo-a", 1'000, 1.358619));
    CHECK(sink.ticks() == 0);
}

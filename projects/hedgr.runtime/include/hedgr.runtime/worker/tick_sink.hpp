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
#ifndef HEDGR_RUNTIME_WORKER_TICK_SINK_HPP
#define HEDGR_RUNTIME_WORKER_TICK_SINK_HPP

#include "hedgr.model/domain/market.hpp"
#include "hedgr.model/state/bucket_aggregator.hpp"
#include "hedgr.model/state/bucket_ring.hpp"
#include "hedgr.model/state/handle.hpp"
#include "hedgr.model/state/series_bucket.hpp"
#include "hedgr.runtime/export.hpp"
#include "hedgr.session/market/tick_stream.hpp"
#include <atomic>
#include <cstddef>
#include <mutex>
#include <span>
#include <string>
#include <list>
#include <unordered_map>
#include <vector>

namespace hedgr::runtime::worker {

/**
 * @brief One series the frame loop wants watched, and the URI it ticks under.
 *
 * The provider matters as much as the URI: one datum URI is republished for
 * every producer that feeds it, and two providers can hold a series of the same
 * instrument, so the pair is what names one series' ticks.
 */
struct watch_target final {
    model::state::series_handle series;
    std::string canonical_uri;

    /** @brief The provider whose ids the series carries, empty when unknown. */
    std::string provider_code;
};

/**
 * @brief The watched series of one session, bucketed for the frame loop.
 *
 * The party's subscription delivers every tick of the party; this keeps the
 * ones for a watched series and drops the rest. A tick names its series by
 * canonical URI and its producer by name, and a watch names the URI and the
 * provider, so the match needs the deployment's feeds to join the two: without
 * it a chart of the vendor's EUR/USD series plots the demo producer's numbers
 * between the vendor's own, which reads as a rate that jumps every second.
 *
 * A watch also carries the series' handle, which the aggregator stamps on every
 * bucket it closes, so the table can tell a bucket for a released series from
 * one for the series now in its slot.
 *
 * Everything a tick handler reaches lives here, so the handler co-owns it
 * through a shared pointer and a handler that outlives its stream writes into
 * memory that is still alive. The ring is single producer: the one delivery
 * thread of the one subscription. The mutex orders the watch changes from the
 * stream's thread against the ticks, and is the only lock on the tick path.
 */
class HEDGR_RUNTIME_EXPORT tick_sink final {
public:
    tick_sink() = default;

    tick_sink(const tick_sink&) = delete;
    tick_sink& operator=(const tick_sink&) = delete;

    /**
     * @brief States which provider each producer feeds.
     *
     * The deployment's feeds, name to publisher. Half open: a producer it does
     * not list is not attributed to any provider, and while the list is empty
     * the sink falls back to the tick's URI alone, which is all a session whose
     * feed read failed can know.
     */
    void set_feeds(std::span<const model::domain::market_feed_row> feeds);

    /**
     * @brief Keeps the ticks of one series, by its canonical URI and provider.
     *
     * Watching a series that is already watched under the same URI and provider
     * changes nothing, so its open buckets continue. A new URI, or a new
     * provider under the same URI, starts a second aggregator.
     */
    void watch(model::state::series_handle series, std::string canonical_uri,
        std::string provider_code = {});

    /** @brief Drops one series' ticks from here on. */
    void unwatch(model::state::series_handle series);

    /**
     * @brief Makes @p wanted the whole watched set.
     *
     * A series that was and still is wanted keeps its open buckets; one that
     * is no longer wanted is dropped; a new one starts. This is the level a
     * caller states once rather than a pair of add/remove calls whose order
     * matters.
     */
    void set_watch(std::span<const watch_target> wanted);

    /** @brief Buckets one tick, or drops it when its series is not watched. */
    void on_tick(const session::market::tick& tick);

    /** @brief Copies the closed buckets waiting for the frame loop. */
    std::size_t drain(std::vector<model::state::series_bucket>& out) {
        return ring_.drain(out);
    }

    /** @brief Series currently watched. */
    [[nodiscard]] std::size_t watched() const;

    /** @brief Ticks bucketed since construction. */
    [[nodiscard]] std::size_t ticks() const noexcept {
        return ticks_.load(std::memory_order_relaxed);
    }

    /** @brief Buckets dropped because the frame loop was too far behind. */
    [[nodiscard]] std::size_t dropped() const noexcept {
        return ring_.dropped();
    }

    /** @brief Ticks dropped because no feed named their producer. */
    [[nodiscard]] std::size_t unattributed() const noexcept {
        return unattributed_.load(std::memory_order_relaxed);
    }

private:
    /** @brief One watched series: what it is, whose ids it carries, and its buckets. */
    struct watched_series final {
        watched_series(model::state::series_handle series,
            std::string provider_code, model::state::bucket_ring& ring)
            : provider_code(std::move(provider_code))
            , aggregator(series, ring) {}

        std::string provider_code;
        model::state::bucket_aggregator aggregator;
    };

    model::state::bucket_ring ring_;
    mutable std::mutex mu_;

    /** @brief Forgets @p series wherever it is watched; the lock is held. */
    void erase_locked(model::state::series_handle series);

    /** @brief The watch itself, for a caller that already holds the lock. */
    void watch_locked(model::state::series_handle series,
        std::string canonical_uri, std::string provider_code);

    /**
     * @brief The watched series of each canonical URI.
     *
     * A URI can name one series per provider, so the URI is the key and the
     * provider decides which of them a tick belongs to. A watch set is hundreds
     * of entries and changes rarely, so the scan is cheaper than a second map
     * kept in step with this one. A list because an aggregator holds the ring
     * by reference: an entry that is dropped must not be moved over.
     */
    std::unordered_map<std::string, std::list<watched_series>> series_;

    /** @brief The provider each producer feeds, as the deployment lists them. */
    std::unordered_map<std::string, std::string> providers_;

    std::atomic<std::size_t> ticks_{0};
    std::atomic<std::size_t> unattributed_{0};
};

}

#endif

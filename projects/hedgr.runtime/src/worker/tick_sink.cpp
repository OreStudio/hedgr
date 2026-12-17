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
#include "hedgr.runtime/worker/tick_sink.hpp"
#include "ores.logging/logger.hpp"
#include <algorithm>
#include <utility>

namespace {

[[nodiscard]] auto& lg() {
    using namespace ores::logging;
    static auto instance = make_logger("hedgr.runtime.worker.tick_sink");
    return instance;
}

}

namespace hedgr::runtime::worker {

void tick_sink::set_feeds(
    std::span<const model::domain::market_feed_row> feeds) {
    std::lock_guard lock(mu_);
    providers_.clear();
    for (const auto& feed : feeds)
        providers_.try_emplace(feed.name, feed.publisher_code);
    ORES_LOG_SEV(lg(), ores::logging::info)
        << "Tick routing knows " << providers_.size() << " producers";
}

void tick_sink::erase_locked(model::state::series_handle series) {
    for (auto it = series_.begin(); it != series_.end();) {
        auto& watched = it->second;
        std::erase_if(watched, [series](const auto& entry) {
            return entry.aggregator.series() == series;
        });
        it = watched.empty() ? series_.erase(it) : std::next(it);
    }
}

void tick_sink::watch_locked(model::state::series_handle series,
    std::string canonical_uri, std::string provider_code) {
    /*
     * A series watched again under the same URI and provider keeps its open
     * buckets. One whose URI or provider moved is a different series of data,
     * so its aggregator restarts.
     */
    for (const auto& [uri, watched] : series_)
        for (const auto& entry : watched)
            if (entry.aggregator.series() == series
                && uri == canonical_uri
                && entry.provider_code == provider_code)
                return;
    erase_locked(series);
    series_[std::move(canonical_uri)].emplace_back(
        series, std::move(provider_code), ring_);
}

void tick_sink::watch(model::state::series_handle series,
    std::string canonical_uri, std::string provider_code) {
    std::lock_guard lock(mu_);
    watch_locked(series, std::move(canonical_uri), std::move(provider_code));
}

void tick_sink::unwatch(model::state::series_handle series) {
    std::lock_guard lock(mu_);
    erase_locked(series);
}

void tick_sink::on_tick(const session::market::tick& tick) {
    std::lock_guard lock(mu_);
    const auto found = series_.find(tick.series_uri);
    if (found == series_.end())
        return;

    /*
     * Which provider the tick belongs to. A producer the deployment's feeds do
     * not name cannot be placed, and a series of a known provider must not
     * absorb it: that is how two publishers' values became one sawtooth. With
     * no feeds at all - a session whose feed read failed - the URI is all
     * there is, and matching on it alone is the best that session can do.
     */
    const auto producer = providers_.find(tick.source);
    const bool attributed = producer != providers_.end();
    if (!attributed && !providers_.empty()) {
        if (unattributed_.fetch_add(1, std::memory_order_relaxed) == 0) {
            ORES_LOG_SEV(lg(), ores::logging::warn)
                << "Dropping ticks of producer '" << tick.source
                << "' on '" << tick.series_uri
                << "': no feed names it, so no provider owns them";
        }
        return;
    }

    /*
     * The series its provider names comes first; one that names no provider
     * takes the tick only when no series names this one, so a catalogue row
     * watched first cannot take another provider's series' ticks.
     */
    auto& entries = found->second;
    auto target = entries.end();
    if (attributed)
        target = std::ranges::find_if(entries, [&](const auto& entry) {
            return entry.provider_code == producer->second;
        });
    if (target == entries.end())
        target = std::ranges::find_if(entries, [&](const auto& entry) {
            return !attributed || entry.provider_code.empty();
        });
    if (target != entries.end()) {
        auto& entry = *target;
        const bool first = entry.aggregator.ticks() == 0;
        entry.aggregator.on_tick(tick.at_ns, tick.value);
        ticks_.fetch_add(1, std::memory_order_relaxed);
        if (first) {
            ORES_LOG_SEV(lg(), ores::logging::info)
                << "First live tick for series '" << tick.series_uri
                << "' from producer '" << tick.source << "' at '"
                << tick.at_ns << "'";
        }
    }
}

void tick_sink::set_watch(std::span<const watch_target> wanted) {
    std::lock_guard lock(mu_);

    const auto wanted_series = [&](model::state::series_handle series) {
        return std::ranges::any_of(wanted, [series](const watch_target& target) {
            return target.series == series;
        });
    };
    for (auto it = series_.begin(); it != series_.end();) {
        auto& watched = it->second;
        std::erase_if(watched, [&](const auto& entry) {
            return !wanted_series(entry.aggregator.series());
        });
        it = watched.empty() ? series_.erase(it) : std::next(it);
    }

    for (const auto& target : wanted) {
        watch_locked(target.series, target.canonical_uri, target.provider_code);
    }
}

std::size_t tick_sink::watched() const {
    std::lock_guard lock(mu_);
    std::size_t total = 0;
    for (const auto& [uri, watched] : series_) {
        static_cast<void>(uri);
        total += watched.size();
    }
    return total;
}

}

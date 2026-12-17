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
#ifndef HEDGR_SESSION_MARKET_TICK_STREAM_HPP
#define HEDGR_SESSION_MARKET_TICK_STREAM_HPP

#include "hedgr.session/export.hpp"
#include "hedgr.session/transport/session_link.hpp"
#include "hedgr.session/transport/session_options.hpp"
#include "ores.nats/domain/wire_codec.hpp"
#include "ores.nats/service/subscription.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hedgr::session::market {

/**
 * @brief The one URI the codec writes for the series an oresmd URI names.
 *
 * A catalogue row names a series. A tick names a quote, which is the series
 * plus the coordinates of the observation, such as a swap's term. Both reduce
 * to the same series URI here, so a tick can be matched to the catalogue row
 * it belongs to by string equality. Nothing is returned for a URI the codec
 * refuses.
 */
[[nodiscard]] HEDGR_SESSION_EXPORT std::optional<std::string>
canonical_series_uri(std::string_view oresmd_uri);

/** @brief One observation as the live tick stream carries it. */
struct tick final {
    /** @brief The series the observed quote belongs to, canonical. */
    std::string series_uri;

    /**
     * @brief The producer that observed it, as the tick states it.
     *
     * One datum URI is republished for every consumer, and every producer that
     * feeds a series writes to it, so this is what tells one publisher's
     * observations from another's. A series belongs to one provider, and the
     * deployment's feeds say which producer serves which provider, so a reader
     * matches this against that mapping rather than plotting both together.
     */
    std::string source;

    /** @brief The observation time, nanoseconds since the Unix epoch. */
    std::int64_t at_ns = 0;

    /** @brief The observed value. */
    double value = 0.0;
};

/** @brief What to do with each tick, on the NATS dispatch thread. */
using tick_handler = std::function<void(const tick&)>;

/**
 * @brief The feeds to watch out of those the deployment offers: one a provider.
 *
 * The system tenant is offered every feed, and two feeds of one provider carry
 * the same series, so watching both would interleave their values in one line.
 * The feed of lowest precedence is the deployment's first choice. A provider
 * keeps the place of its first feed in the answer.
 */
[[nodiscard]] HEDGR_SESSION_EXPORT std::vector<transport::watchable_feed>
feeds_to_watch(const std::vector<transport::watchable_feed>& offered);

/**
 * @brief Decodes one tick payload, or nothing when it is unusable.
 *
 * Split out from the stream so the decode can be tested without a broker. A
 * value that is not a finite number, a payload that is not a tick, or a quote
 * URI that names no series is refused rather than plotted as zero.
 */
[[nodiscard]] HEDGR_SESSION_EXPORT std::optional<tick>
decode_tick(const std::vector<std::byte>& payload);

/**
 * @brief Decodes one tick payload with @p codec.
 *
 * A stream built for one deployment uses that deployment's format rather than
 * the process-wide default, so two sessions of different formats decode their
 * own ticks correctly.
 */
[[nodiscard]] HEDGR_SESSION_EXPORT std::optional<tick>
decode_tick(const std::vector<std::byte>& payload,
    const ores::nats::wire_codec& codec);

/**
 * @brief The deployment's live prices for one party, on one subscription.
 *
 * One connection per session, resumed with the session's token, and one NATS
 * subscription covering every datum the party reads. A series is not a
 * subject a feed publishes on: its points each travel on a subject of their
 * own, named by the quote's canonical URI, so no wildcard covers exactly one
 * series. The party's whole tick subtree is read and each tick is handed up
 * with the series it belongs to, for the caller to keep or drop.
 *
 * One subscription also means one cnats delivery thread, so the handler runs
 * on one thread at a time.
 *
 * Not thread safe: the connection and the subscription are touched by the
 * thread that owns the stream. The handler runs on the NATS dispatch thread.
 */
class HEDGR_SESSION_EXPORT market_tick_stream final {
public:
    market_tick_stream(transport::session_link& link, std::string token,
        std::string principal, std::string tenant_id, std::string party_id,
        ores::nats::wire_codec codec);
    ~market_tick_stream();

    market_tick_stream(const market_tick_stream&) = delete;
    market_tick_stream& operator=(const market_tick_stream&) = delete;

    /**
     * @brief Opens the connection and resumes the session.
     *
     * Blocking, so it belongs on the stream's own thread and never on the
     * frame loop. A reconnect is the same call after a disconnect.
     */
    bool connect();

    /** @brief Whether the connection is open and authenticated. */
    [[nodiscard]] bool connected() const;

    /**
     * @brief Closes the connection, dropping the subscription.
     *
     * Returns only once a handler that was running has returned, so the
     * caller may free what the handler reaches as soon as this returns.
     */
    void disconnect();

    /**
     * @brief The token the next @c connect resumes with.
     *
     * A refreshed token does not need the connection reopened: the broker
     * does not see the token on a subscribe, only on the resume.
     */
    void set_token(std::string token);

    /**
     * @brief Subscribes to the party's ticks, replacing any subscription.
     *
     * A tick travels once on its feed's subject, which names no party, so this
     * asks the deployment which feeds the party may watch and subscribes to
     * every tick of each. A party that may watch none is subscribed to nothing,
     * and that is still a subscription made. Where the answer offers more than
     * one feed of a provider, which only the system tenant is given, the one
     * of lowest precedence is watched, so one series is not fed by two.
     *
     * It also listens for the deployment's announcements of changes to the
     * tenant's routes and provider subscriptions, which mark the feeds stale
     * (see @c on_feeds_changed). Called again while subscribed, it asks again
     * and rebuilds only when the feeds it would watch differ; a failed read
     * then keeps what is watched.
     *
     * A refused or unanswered feed read is not asked again at once: the next
     * attempts wait two seconds, then twice as long each time, up to five
     * minutes, and return false without a request until then. A caller that
     * retries on a short cadence then costs the deployment nothing.
     *
     * @param handler called on the NATS dispatch thread for every tick.
     * @return whether the subscription was made.
     */
    bool subscribe(tick_handler handler);

    /**
     * @brief Calls @p hook when the deployment announces a change to the
     * tenant's routes or provider subscriptions.
     *
     * Called on the NATS dispatch thread, so the hook only wakes its owner:
     * the owner then calls @c subscribe on its own thread once @c feeds_due
     * says so, which asks again and rebuilds only when the feeds changed.
     */
    void on_feeds_changed(std::function<void()> hook);

    /**
     * @brief Whether the feeds should be asked for again now: a change was
     * announced, or a re-read failed, and no backoff holds it off.
     */
    [[nodiscard]] bool feeds_due(
        std::chrono::steady_clock::time_point now) const noexcept;

    /** @brief When the feeds fall due again, or empty when they are current. */
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    feeds_due_at() const noexcept;

    /** @brief Whether the party's ticks are subscribed. */
    [[nodiscard]] bool subscribed() const noexcept {
        return subscribed_;
    }

    /** @brief Why the last connect or subscribe failed, or empty. */
    [[nodiscard]] const std::string& last_error() const noexcept {
        return last_error_;
    }

private:
    /**
     * @brief The deployment's format, fixed for the stream's life.
     *
     * The connection is the caller's: the stream only names what to do on it,
     * so the actor that owns the link owns the one connection.
     */
    transport::session_link& link_;
    ores::nats::wire_codec codec_;
    std::string token_;
    std::string principal_;
    std::string tenant_id_;
    std::string party_id_;
    std::string last_error_;
    std::vector<transport::subscription_handle> subscriptions_;
    bool subscribed_ = false;

    /** @brief How long the last failed feed read holds off the next one. */
    std::chrono::seconds feed_backoff_{0};

    /** @brief When the feeds may be asked for again. */
    std::chrono::steady_clock::time_point feed_retry_at_{};

    /** @brief The feeds the subscriptions watch, one a provider. */
    std::vector<transport::watchable_feed> watched_;

    /**
     * @brief Set by a change announcement on the dispatch thread, cleared by
     * the read that answers it. Shared with the handlers, which can outlive a
     * member while a subscription drains.
     */
    std::shared_ptr<std::atomic<bool>> feeds_stale_ =
        std::make_shared<std::atomic<bool>>(false);

    /** @brief What wakes the stream's owner when the feeds go stale. */
    std::function<void()> feeds_changed_hook_;

    /** @brief Whether the route and subscription announcements are heard. */
    bool hearing_changes_ = false;

    /** @brief Holds the next feed read off, doubling up to five minutes. */
    void back_off(std::chrono::steady_clock::time_point now);
};

}

#endif

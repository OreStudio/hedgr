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
#include "hedgr.session/market/tick_stream.hpp"
#include "ores.logging/logger.hpp"
#include "ores.marketdata.api/datum/market_datum.hpp"
#include "ores.marketdata.api/domain/tick_subjects.hpp"
#include "ores.marketdata.api/messaging/operations_protocol.hpp"
#include "ores.marketdata.api/messaging/route_protocol.hpp"
#include "ores.marketdata.api/messaging/subscription_protocol.hpp"
#include "ores.marketdata.api/datum/oresmd_uri_codec.hpp"
#include "ores.nats/domain/wire_codec.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <iterator>
#include <cstdlib>
#include <memory>
#include <utility>

namespace {

[[nodiscard]] auto& lg() {
    using namespace ores::logging;
    static auto instance =
        make_logger("hedgr.session.market.tick_stream");
    return instance;
}

/**
 * @brief Every tick of one feed: its subject prefix with a wildcard after it.
 *
 * The prefix is spelled the way the deployment's feed_series_subject() spells
 * it, so the wildcard covers every instrument type, series and coordinate the
 * feed carries.
 */
[[nodiscard]] std::string feed_watch_subject(
    const hedgr::session::transport::watchable_feed& feed) {
    std::string subject(ores::marketdata::messaging::market_tick::nats_subject);
    subject.append(".").append(
        ores::marketdata::domain::subject_token(feed.provider_code));
    subject.append(".").append(feed.feed_id);
    return subject.append(".>");
}

}

namespace hedgr::session::market {

std::optional<std::string> canonical_series_uri(std::string_view oresmd_uri) {
    using ores::marketdata::datum::oresmd_uri_codec;
    const auto datum = oresmd_uri_codec::read(oresmd_uri);
    if (!datum)
        return std::nullopt;
    const auto written = oresmd_uri_codec::write(datum->is_series()
            ? *datum
            : ores::marketdata::datum::series_of(*datum));
    if (!written)
        return std::nullopt;
    return *written;
}

std::optional<tick> decode_tick(const std::vector<std::byte>& payload,
    const ores::nats::wire_codec& codec) {
    const auto decoded =
        codec.decode<ores::marketdata::messaging::market_tick>(payload);
    if (!decoded)
        return std::nullopt;

    char* end = nullptr;
    const auto value = std::strtod(decoded->value.c_str(), &end);
    if (end == decoded->value.c_str() || !std::isfinite(value))
        return std::nullopt;

    const auto at_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        decoded->observation_time.time_since_epoch())
                           .count();
    if (at_ns <= 0)
        return std::nullopt;

    auto series_uri = canonical_series_uri(decoded->oresmd_uri);
    if (!series_uri)
        return std::nullopt;
    return tick{.series_uri = std::move(*series_uri),
        .source = decoded->source,
        .at_ns = at_ns,
        .value = value};
}

std::optional<tick> decode_tick(const std::vector<std::byte>& payload) {
    return decode_tick(payload, ores::nats::default_wire_codec());
}

market_tick_stream::market_tick_stream(transport::session_link& link,
    std::string token, std::string principal, std::string tenant_id,
    std::string party_id, ores::nats::wire_codec codec)
    : link_(link)
    , codec_(codec)
    , token_(std::move(token))
    , principal_(std::move(principal))
    , tenant_id_(std::move(tenant_id))
    , party_id_(std::move(party_id)) {
}

market_tick_stream::~market_tick_stream() {
    disconnect();
}

bool market_tick_stream::connect() {
    if (connected())
        return true;

    last_error_.clear();
    if (auto opened = link_.connect(); !opened) {
        last_error_ = opened.error().message;
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "Tick stream could not connect: " << last_error_;
        return false;
    }
    if (auto resumed = link_.resume(token_, principal_); !resumed) {
        last_error_ = resumed.error().message;
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "Tick stream could not resume the session: " << last_error_;
        link_.disconnect();
        return false;
    }
    ORES_LOG_SEV(lg(), ores::logging::info)
        << "Tick stream connected for party '" << party_id_ << "'";
    return true;
}

bool market_tick_stream::connected() const {
    return link_.is_connected() && link_.is_authenticated();
}

void market_tick_stream::disconnect() {
    /*
     * The subscription handle's destructor drains and waits for a handler
     * that is running, so the connection closes under no handler and the
     * caller's state is free to go once this returns.
     */
    subscriptions_.clear();
    watched_.clear();
    subscribed_ = false;
    hearing_changes_ = false;
    feeds_stale_->store(false);
    link_.disconnect();
}

void market_tick_stream::on_feeds_changed(std::function<void()> hook) {
    feeds_changed_hook_ = std::move(hook);
}

bool market_tick_stream::feeds_due(
    std::chrono::steady_clock::time_point now) const noexcept {
    return subscribed_ && feeds_stale_->load() && now >= feed_retry_at_;
}

std::optional<std::chrono::steady_clock::time_point>
market_tick_stream::feeds_due_at() const noexcept {
    if (!subscribed_ || !feeds_stale_->load())
        return std::nullopt;
    return feed_retry_at_;
}

void market_tick_stream::set_token(std::string token) {
    token_ = std::move(token);
}

std::vector<transport::watchable_feed>
feeds_to_watch(const std::vector<transport::watchable_feed>& offered) {
    std::vector<transport::watchable_feed> chosen;
    for (const auto& feed : offered) {
        const auto held = std::find_if(chosen.begin(), chosen.end(),
            [&](const auto& c) { return c.provider_code == feed.provider_code; });
        if (held == chosen.end())
            chosen.push_back(feed);
        else if (feed.precedence < held->precedence)
            *held = feed;
    }
    return chosen;
}

bool market_tick_stream::subscribe(tick_handler handler) {
    if (!connected()) {
        last_error_ = "the tick stream is not connected";
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now < feed_retry_at_)
        return false;

    /*
     * Cleared before the read, not after it: a change announced while the
     * read is in flight may not be in its answer, and must ask again.
     */
    feeds_stale_->store(false);
    const auto feeds = link_.list_watchable_feeds();
    if (!feeds) {
        last_error_ = transport::describe(feeds.error());
        back_off(now);
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "Could not ask which feeds party '" << party_id_
            << "' may watch: " << last_error_ << "; asking again in "
            << feed_backoff_.count() << " s";
        /*
         * A stream already watching keeps what it watches: the old feeds are
         * a better answer than none while the new list cannot be read.
         */
        if (subscribed_)
            feeds_stale_->store(true);
        return false;
    }
    auto chosen = feeds_to_watch(*feeds);

    const auto same_feed = [](const transport::watchable_feed& left,
                               const transport::watchable_feed& right) {
        return left.provider_code == right.provider_code
            && left.feed_id == right.feed_id;
    };
    if (subscribed_ && hearing_changes_
        && std::ranges::equal(chosen, watched_, same_feed)) {
        ORES_LOG_SEV(lg(), ores::logging::debug)
            << "The feeds party '" << party_id_ << "' may watch are unchanged";
        feed_backoff_ = std::chrono::seconds{0};
        return true;
    }

    try {
        /*
         * The handler is shared by every feed's subscription: a tick is
         * decoded the same whichever feed carried it, and the first one that
         * cannot be decoded is reported once for the stream, not once a feed.
         */
        auto warned = std::make_shared<std::atomic<bool>>(false);
        auto shared_handler = std::make_shared<tick_handler>(std::move(handler));
        std::vector<transport::subscription_handle> subscriptions;
        subscriptions.reserve(chosen.size());
        for (const auto& feed : chosen) {
            auto subject = feed_watch_subject(feed);
            subscriptions.push_back(link_.subscribe(subject,
                [shared_handler, warned, subject,
                    codec = codec_](ores::nats::message msg) {
                    if (auto tick = decode_tick(msg.data, codec)) {
                        (*shared_handler)(*tick);
                    } else if (!warned->exchange(true)) {
                        ORES_LOG_SEV(lg(), ores::logging::warn)
                            << "Could not decode a market tick on '" << subject
                            << "' (" << msg.data.size() << " bytes)";
                    }
                }));
        }

        /*
         * Which feeds a party may watch follows its routes and its provider
         * subscriptions, so a change to either is a reason to ask again. The
         * deployment announces every tenant's changes on one subject and names
         * the tenant in a header; another tenant's change is not ours. The
         * read happens on the caller's thread, never on this handler's.
         */
        const auto stale = feeds_stale_;
        const auto hook = feeds_changed_hook_;
        const auto tenant = tenant_id_;
        const auto on_change = [stale, hook, tenant](ores::nats::message msg) {
            const auto header = msg.headers.find("X-Tenant-Id");
            if (header != msg.headers.end() && header->second != tenant)
                return;
            stale->store(true);
            if (hook)
                hook();
        };
        /*
         * The ticks do not depend on hearing the announcements: a stream that
         * cannot listen for them still watches its feeds, says so, and falls
         * due again after a backoff so the next pass tries the announcements
         * once more.
         */
        hearing_changes_ = false;
        try {
            namespace md = ores::marketdata::messaging;
            std::vector<transport::subscription_handle> announcements;
            for (const auto subject : {md::route_event_subjects::created,
                     md::route_event_subjects::updated,
                     md::route_event_subjects::deleted,
                     md::subscription_event_subjects::created,
                     md::subscription_event_subjects::updated,
                     md::subscription_event_subjects::deleted})
                announcements.push_back(link_.subscribe(subject, on_change));
            std::ranges::move(announcements, std::back_inserter(subscriptions));
            hearing_changes_ = true;
        } catch (const std::exception& e) {
            ORES_LOG_SEV(lg(), ores::logging::warn)
                << "The tick stream cannot listen for route changes, so a feed "
                   "granted or withdrawn now is not seen until it asks again: "
                << e.what();
        }

        const auto watching = chosen.size();
        subscriptions_ = std::move(subscriptions);
        watched_ = std::move(chosen);
        subscribed_ = true;
        if (hearing_changes_) {
            feed_backoff_ = std::chrono::seconds{0};
        } else {
            back_off(now);
            feeds_stale_->store(true);
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Tick stream watches " << watching << " feeds for party '"
            << party_id_ << "' of tenant '" << tenant_id_ << "'";
        return true;
    } catch (const std::exception& e) {
        last_error_ = e.what();
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "Tick subscription failed: " << last_error_;
        /*
         * A stream already watching keeps its old subscriptions, and the
         * change that brought it here stays owed: it falls due again after
         * the backoff instead of waiting for another announcement.
         */
        if (subscribed_) {
            back_off(now);
            feeds_stale_->store(true);
        }
        return false;
    }
}

void market_tick_stream::back_off(std::chrono::steady_clock::time_point now) {
    feed_backoff_ = std::min(std::max(feed_backoff_ * 2,
                                 std::chrono::seconds{2}),
        std::chrono::seconds{300});
    feed_retry_at_ = now + feed_backoff_;
}

}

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
#ifndef HEDGR_RUNTIME_TESTS_FAKE_LINK_HPP
#define HEDGR_RUNTIME_TESTS_FAKE_LINK_HPP

#include "hedgr.session/transport/session_link.hpp"
#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace hedgr::testing {

/**
 * @brief A session link that answers from prepared values.
 *
 * Every call has a value and an optional failure, and the calls a worker is
 * expected to make are counted, so a test says what the deployment answered
 * without a broker.
 */
struct fake_session_link final : session::transport::session_link {
    using client = session::transport::session_client;

    std::vector<client::crm_rate> rates;
    std::vector<client::pair_convention> conventions;
    std::vector<std::string> names;
    std::vector<client::currency_image> images;
    client::image_content image;
    session::transport::deployment_read deployment_read;
    std::vector<session::transport::market_series_summary> catalogue;
    session::transport::market_series_read points_read;
    std::vector<hedgr::model::domain::market_provider_row> providers;
    std::vector<hedgr::model::domain::market_feed_row> feeds;
    std::vector<session::transport::watchable_feed> watchable_feeds;
    std::optional<session::transport::session_error> watchable_feeds_error;
    mutable std::atomic<int> feed_reads{0};
    mutable std::atomic<int> list_feeds_calls{0};
    /** @brief Subjects starting with this are refused; empty refuses none. */
    std::string refused_subjects;
    std::optional<session::transport::session_error> feeds_error;
    mutable std::vector<std::pair<std::string, ores::nats::message_handler>>
        subscribed;
    std::vector<hedgr::model::domain::market_instrument> instruments;
    hedgr::model::domain::rate_ladder ladder;
    hedgr::model::domain::fx_montage montage;
    std::vector<hedgr::model::domain::published_curve> curve_heads;
    std::vector<session::transport::curve_instant> curve_sets;
    std::vector<session::transport::surface_blueprint> blueprints;
    session::transport::surface_grid surface;
    std::vector<session::transport::surface_blueprint> ir_blueprints;
    session::transport::surface_grid ir_surface;
    mutable int ir_surface_reads = 0;
    std::vector<session::transport::market_point> observations;

    std::optional<session::transport::session_error> connect_error;
    std::optional<session::transport::session_error> resume_error;
    std::optional<session::transport::session_error> rates_error;
    std::optional<session::transport::session_error> names_error;
    std::optional<session::transport::session_error> images_error;
    std::optional<session::transport::session_error> catalogue_error;
    std::optional<session::transport::session_error> points_error;
    std::optional<session::transport::session_error> providers_error;
    std::optional<session::transport::session_error> instruments_error;
    std::optional<session::transport::session_error> ladder_error;
    std::optional<session::transport::session_error> montage_error;
    std::optional<session::transport::session_error> curves_error;
    std::optional<session::transport::session_error> curve_sets_error;
    std::optional<session::transport::session_error> blueprints_error;
    std::optional<session::transport::session_error> ir_blueprints_error;
    std::optional<session::transport::session_error> surface_error;
    std::optional<session::transport::session_error> observations_error;
    std::optional<session::transport::session_error> image_error;
    std::optional<session::transport::session_error> deployment_error;
    std::optional<session::transport::session_error> authenticate_error;
    std::optional<session::transport::session_error> refresh_error;
    std::optional<session::transport::session_error> logout_error;
    std::optional<session::transport::session_error> party_error;

    /** @brief What a sign-in answers, and what every later call reads. */
    session::transport::session_account account_value;

    /** @brief The principal and secret the last sign-in presented. */
    std::string last_principal;
    std::string last_password;

    mutable int authentications = 0;
    mutable int selections = 0;
    mutable int switches = 0;
    mutable int refreshes = 0;
    mutable int logouts = 0;

    mutable int connects = 0;
    mutable int resumes = 0;
    mutable int disconnects = 0;
    mutable int crm_calls = 0;
    mutable int names_calls = 0;
    mutable int image_calls = 0;
    mutable std::atomic<int> pings{0};
    bool connected = false;
    bool authenticated = false;

    /**
     * @brief Whether a liveness request answers.
     *
     * Atomic because the actor asks on its own thread while the test flips it,
     * which is how an outage and its recovery are scripted.
     */
    std::atomic<bool> ping_answers{true};

    /** @brief How long a liveness request takes, to stand in for a slow one. */
    std::chrono::milliseconds ping_delay{};

    [[nodiscard]] session::transport::result<void> connect() override {
        ++connects;
        if (connect_error)
            return std::unexpected(*connect_error);
        connected = true;
        return {};
    }

    [[nodiscard]] session::transport::result<void> resume(std::string_view,
        std::string_view) override {
        ++resumes;
        if (resume_error)
            return std::unexpected(*resume_error);
        authenticated = true;
        return {};
    }

    void disconnect() override {
        ++disconnects;
        connected = false;
        authenticated = false;
    }

    [[nodiscard]] bool is_connected() const noexcept override {
        return connected;
    }

    [[nodiscard]] bool is_authenticated() const noexcept override {
        return authenticated;
    }

    [[nodiscard]] session::transport::result<void> ping() const override {
        ++pings;
        if (ping_delay.count() > 0)
            std::this_thread::sleep_for(ping_delay);
        if (!ping_answers)
            return std::unexpected(session::transport::session_error{
                .code = session::transport::session_errc::timeout,
                .message = "the liveness request timed out"});
        return {};
    }

    /*
     * A subscription here is a handler kept by subject, so a test delivers a
     * message by calling it. The handle releases nothing.
     */
    [[nodiscard]] session::transport::subscription_handle subscribe(
        std::string_view subject,
        ores::nats::message_handler handler) const override {
        if (!refused_subjects.empty() && subject.starts_with(refused_subjects))
            throw std::runtime_error("the broker refused the subject");
        subscribed.emplace_back(std::string{subject}, std::move(handler));
        return std::make_shared<int>(0);
    }

    /** @brief Delivers @p msg to every subscription on @p subject. */
    void deliver(std::string_view subject, ores::nats::message msg) const {
        for (const auto& [held, handler] : subscribed)
            if (held == subject)
                handler(msg);
    }

    [[nodiscard]] session::transport::result<
        std::vector<session::transport::watchable_feed>>
    list_watchable_feeds() const override {
        ++feed_reads;
        if (watchable_feeds_error)
            return std::unexpected(*watchable_feeds_error);
        return watchable_feeds;
    }

    [[nodiscard]] session::transport::result<
        session::transport::session_account>
    authenticate(std::string_view principal, std::string_view password) override {
        ++authentications;
        last_principal = std::string{principal};
        last_password = std::string{password};
        if (authenticate_error)
            return std::unexpected(*authenticate_error);
        authenticated = true;
        account_value.principal = std::string{principal};
        return account_value;
    }

    [[nodiscard]] session::transport::result<void> select_party(
        std::string_view party_id) override {
        ++selections;
        if (party_error)
            return std::unexpected(*party_error);
        account_value.party_id = std::string{party_id};
        return {};
    }

    [[nodiscard]] session::transport::result<void> switch_party(
        std::string_view party_id) override {
        ++switches;
        if (party_error)
            return std::unexpected(*party_error);
        account_value.party_id = std::string{party_id};
        account_value.token = "switched-token";
        return {};
    }

    [[nodiscard]] session::transport::result<int> refresh() override {
        ++refreshes;
        if (refresh_error)
            return std::unexpected(*refresh_error);
        account_value.token = "refreshed-token";
        return account_value.access_lifetime_s;
    }

    [[nodiscard]] session::transport::result<void> logout() override {
        ++logouts;
        if (logout_error)
            return std::unexpected(*logout_error);
        authenticated = false;
        return {};
    }

    [[nodiscard]] const session::transport::session_account& account()
        const override {
        return account_value;
    }

    [[nodiscard]] session::transport::result<std::vector<client::crm_rate>>
    crm_rates(std::string_view, std::string_view, bool) const override {
        ++crm_calls;
        if (rates_error)
            return std::unexpected(*rates_error);
        return rates;
    }

    [[nodiscard]] session::transport::result<
        std::vector<client::pair_convention>>
    currency_pair_conventions() const override {
        return conventions;
    }

    [[nodiscard]] session::transport::result<std::vector<std::string>>
    crm_names(std::string_view) const override {
        ++names_calls;
        if (names_error)
            return std::unexpected(*names_error);
        return names;
    }

    [[nodiscard]] session::transport::result<std::vector<client::currency_image>>
    currency_images() const override {
        if (images_error)
            return std::unexpected(*images_error);
        return images;
    }

    [[nodiscard]] session::transport::result<client::image_content> image_by_id(
        std::string_view) const override {
        ++image_calls;
        if (image_error)
            return std::unexpected(*image_error);
        return image;
    }

    [[nodiscard]] session::transport::result<
        session::transport::deployment_read>
    deployment() const override {
        if (deployment_error)
            return std::unexpected(*deployment_error);
        return deployment_read;
    }

    [[nodiscard]] session::transport::result<
        std::vector<session::transport::market_series_summary>>
    market_series() const override {
        if (catalogue_error)
            return std::unexpected(*catalogue_error);
        return catalogue;
    }

    [[nodiscard]] session::transport::result<
        session::transport::market_series_read>
    market_series_points(std::string_view,
        const hedgr::model::domain::market_series_identity&,
        std::chrono::milliseconds) const override {
        if (points_error)
            return std::unexpected(*points_error);
        return points_read;
    }

    [[nodiscard]] session::transport::result<
        session::transport::market_series_read>
    market_series_history(std::string_view, std::int64_t, std::int64_t,
        const hedgr::model::domain::market_series_identity&,
        std::chrono::milliseconds) const override {
        if (points_error)
            return std::unexpected(*points_error);
        return points_read;
    }

    [[nodiscard]] session::transport::result<
        std::vector<hedgr::model::domain::market_provider_row>>
    list_providers() const override {
        if (providers_error)
            return std::unexpected(*providers_error);
        return providers;
    }

    [[nodiscard]] session::transport::result<
        std::vector<hedgr::model::domain::market_feed_row>>
    list_feeds() const override {
        ++list_feeds_calls;
        if (feeds_error)
            return std::unexpected(*feeds_error);
        return feeds;
    }

    [[nodiscard]] session::transport::result<
        std::vector<hedgr::model::domain::market_instrument>>
    list_instruments(
        const hedgr::model::domain::instrument_filter&) const override {
        if (instruments_error)
            return std::unexpected(*instruments_error);
        return instruments;
    }

    [[nodiscard]] session::transport::result<hedgr::model::domain::rate_ladder>
    rate_ladder(std::string_view, std::string_view, std::string_view,
        const std::vector<std::string>&, std::int64_t) const override {
        if (ladder_error)
            return std::unexpected(*ladder_error);
        return ladder;
    }

    [[nodiscard]] session::transport::result<hedgr::model::domain::fx_montage>
    fx_montage(std::string_view, const std::vector<std::string>&,
        std::int64_t) const override {
        if (montage_error)
            return std::unexpected(*montage_error);
        return montage;
    }

    [[nodiscard]] session::transport::result<
        std::vector<hedgr::model::domain::published_curve>>
    published_curves(std::uint32_t) const override {
        if (curves_error)
            return std::unexpected(*curves_error);
        return curve_heads;
    }

    [[nodiscard]] session::transport::result<
        std::vector<session::transport::curve_instant>>
    published_curve_sets(std::string_view, std::uint32_t) const override {
        if (curve_sets_error)
            return std::unexpected(*curve_sets_error);
        return curve_sets;
    }

    [[nodiscard]] session::transport::result<
        std::vector<session::transport::surface_blueprint>>
    fx_vol_surface_blueprints(std::uint32_t) const override {
        if (blueprints_error)
            return std::unexpected(*blueprints_error);
        return blueprints;
    }

    [[nodiscard]] session::transport::result<session::transport::surface_grid>
    published_fx_vol_surface(std::string_view,
        std::int64_t) const override {
        if (surface_error)
            return std::unexpected(*surface_error);
        return surface;
    }

    [[nodiscard]] session::transport::result<
        std::vector<session::transport::surface_blueprint>>
    ir_vol_surface_blueprints(std::uint32_t) const override {
        if (ir_blueprints_error)
            return std::unexpected(*ir_blueprints_error);
        return ir_blueprints;
    }

    [[nodiscard]] session::transport::result<session::transport::surface_grid>
    published_ir_vol_surface(std::string_view,
        std::int64_t) const override {
        ++ir_surface_reads;
        return ir_surface;
    }
};

}

#endif

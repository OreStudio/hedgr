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
#include "hedgr.session/transport/session_client.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include "ores.iam.api/messaging/account_operations_protocol.hpp"
#include "ores.iam.api/messaging/bootstrap_protocol.hpp"
#include "ores.iam.api/messaging/login_protocol.hpp"
#include "ores.iam.api/messaging/password_policy_protocol.hpp"
#include "ores.iam.api/messaging/tenant_protocol.hpp"
#include "ores.iam.api/messaging/tenant_type_protocol.hpp"
#include "ores.marketdata.api/messaging/market_series_protocol.hpp"
#include "ores.marketdata.api/messaging/fx_vol_surface_operation_protocol.hpp"
#include "ores.marketdata.api/messaging/ir_vol_surface_operation_protocol.hpp"
#include "ores.marketdata.api/messaging/observation_read_operations_protocol.hpp"
#include "ores.marketdata.api/messaging/published_curves_operations_protocol.hpp"
#include "ores.marketdata.api/messaging/operations_protocol.hpp"
#include "ores.marketdata.api/messaging/provider_protocol.hpp"
#include "ores.marketdata.api/messaging/feed_protocol.hpp"
#include "ores.refdata.api/messaging/crm_topology_config_protocol.hpp"
#include "ores.refdata.api/messaging/currency_pair_convention_protocol.hpp"
#include "ores.refdata.api/messaging/fx_vol_surface_blueprint_protocol.hpp"
#include "ores.refdata.api/messaging/ir_vol_surface_blueprint_protocol.hpp"
#include "ores.assets.api/messaging/image_protocol.hpp"
#include "ores.refdata.api/messaging/currency_protocol.hpp"
#include "ores.nats/domain/wire_codec.hpp"
#include "ores.nats/domain/wire_format.hpp"
#include "ores.nats/service/nats_connect_error.hpp"
#include "hedgr.session/market/series_label.hpp"
#include "hedgr.session/market/series_summary.hpp"
#include "hedgr.model/domain/market.hpp"
#include "hedgr.session/transport/tick_span.hpp"
#include "ores.logging/logger.hpp"
#include "ores.nats/service/request_helpers.hpp"
#include <boost/lexical_cast.hpp>
#include <boost/uuid/uuid_io.hpp>

namespace {

using hedgr::session::transport::fail;

/**
 * @brief This client's logger.
 *
 * The transport is where a sign-in either works or does not, so this is the
 * place a failure has to leave a trace. Nothing secret is ever written: a
 * principal is named, a password and a token are not.
 */
[[nodiscard]] auto& lg() {
    using namespace ores::logging;
    static auto instance = make_logger("hedgr.session.transport.session_client");
    return instance;
}
using hedgr::session::transport::session_errc;
using hedgr::session::transport::session_error;
using hedgr::session::transport::session_options;
using hedgr::session::transport::translate_connect_error;

/**
 * @brief The failure to report for an exception the transport threw.
 *
 * Every public method funnels its transport call through this, so no exception
 * reaches a caller. The text is kept: it is the only clue the wrapped client
 * leaves behind when it fails for a reason none of the codes above describes.
 */
[[nodiscard]] std::unexpected<session_error> transport_failure(const std::exception& error) {
    return std::unexpected<session_error>(translate_connect_error(error));
}

/**
 * @brief The failure to report for something that is not a std::exception.
 */
[[nodiscard]] std::unexpected<session_error> transport_failure() {
    return fail(session_errc::protocol_error,
        "the transport failed for a reason it did not name");
}

/**
 * @brief The two tenant types the deployment keeps for itself.
 *
 * The system tenant is the deployment's own administrator tenant and the
 * automation tenant is its test machinery. Neither is a tenant a person set up,
 * so the counts leave both out. The codes are the deployment's seed data, which
 * is why they are named here rather than derived: the rule is "not these two",
 * and the set of everything else is read from the deployment.
 */
constexpr std::string_view system_tenant_type = "system";
constexpr std::string_view automation_tenant_type = "automation";

/**
 * @brief Asks one deployment-relative subject and decodes its answer.
 *
 * The two reads that come before a sign-in differ only in which pair of
 * messages they name, so the encoding, the unauthenticated request and the
 * decoding are written once. The body is encoded here rather than by the
 * transport's own helper, because that helper encodes with the process-wide
 * codec while this session's format is the one the deployment is listening in:
 * a session holds one connection to one instance, so the format on its options
 * is the only answer that is right for it.
 *
 * @tparam Request the generated request type, which names its own subject.
 * @tparam Response the generated response type the deployment answers with.
 * @pre the session is connected.
 */
template <typename Request, typename Response>
[[nodiscard]] hedgr::session::transport::result<Response>
anonymous_read(const hedgr::session::transport::session_client& session,
    const hedgr::session::transport::session_options& options) {
    const auto format = ores::nats::parse_wire_format(options.wire_format);
    if (!format) {
        return fail(session_errc::protocol_error,
            std::format("the wire format '{}' is not one this client understands",
                options.wire_format));
    }

    const ores::nats::wire_codec codec(*format);
    const auto encoded = codec.encode(Request{});
    const std::string body(reinterpret_cast<const char*>(encoded.data()),
        encoded.size());

    /*
     * The unauthenticated request path and nothing else: a caller reaches
     * either of these before it has a credential, so neither can require one.
     */
    const auto reply = session.request(Request::nats_subject, body);
    if (!reply)
        return std::unexpected(reply.error());

    const auto bytes = std::as_bytes(
        std::span<const char>(reply->data(), reply->size()));
    const auto decoded = codec.decode<Response>(bytes);
    if (!decoded) {
        return fail(session_errc::protocol_error,
            std::format("the answer to {} could not be decoded: {}",
                Request::nats_subject, decoded.error().what()));
    }
    return *decoded;
}

/**
 * @brief The failure to report when a TLS file the options name cannot be read.
 *
 * A mistyped path and an unreachable broker both end as a connection that never
 * opened, and the wrapped client reports them the same way, so neither the
 * reader nor this component could tell which of the two had happened -- and the
 * two need very different fixes. Opening each file here, before the client is
 * handed it, turns one of them into a sentence that names the file.
 *
 * Only the files the options actually name are checked, and only when TLS is
 * on: a certificate beside no CA is ignored by @c uses_tls, and reporting it as
 * missing would be complaining about a file that would not have been read.
 */
[[nodiscard]] std::optional<session_error>
unreadable_tls_file(const session_options& options) {
    if (!options.uses_tls())
        return std::nullopt;

    const std::array<std::pair<std::string_view, std::string_view>, 3> files{{
        {"CA certificate", options.tls_ca},
        {"client certificate", options.tls_cert},
        {"client key", options.tls_key},
    }};

    for (const auto& [role, path] : files) {
        if (path.empty())
            continue;
        std::ifstream input{std::filesystem::path{path}};
        if (input)
            continue;

        return session_error{
            .code = session_errc::tls_failed,
            .message = std::format("the {} {} cannot be opened",
                role, path),
            .detail = std::format(
                "the path named for the {} does not name a file that can be "
                "opened for reading",
                role),
        };
    }
    return std::nullopt;
}

/**
 * @brief The failure to report when opening a connection fails.
 *
 * A connection that never opened is reported as unreachable when the wrapped
 * client does not say why: whatever the cause -- a missing certificate, a
 * broker that refuses -- nothing answered, and a protocol error would tell the
 * reader the instance replied, which it did not.
 */
[[nodiscard]] std::unexpected<session_error>
connect_failure(const std::exception& error) {
    if (dynamic_cast<const ores::nats::service::nats_connect_error*>(&error) != nullptr)
        return std::unexpected<session_error>(translate_connect_error(error));

    return fail(session_errc::unreachable, error.what());
}

/**
 * @brief The failure to report for something that is not a std::exception.
 */
[[nodiscard]] std::unexpected<session_error> connect_failure() {
    return fail(session_errc::unreachable,
        "the connection failed for a reason it did not name");
}

}

namespace hedgr::session::transport {

session_client::session_client(session_options options)
    : options_(std::move(options)) {
}

session_client::~session_client() {
    disconnect();
}

ores::nats::service::nats_client& session_client::client() const {
    return const_cast<ores::nats::service::nats_client&>(nats_);
}

result<void> session_client::connect() {
    /*
     * Already open is the state the caller asked for, so a retry converges
     * rather than opening a second connection on top of the first.
     */
    if (is_connected())
        return {};

    const auto format = ores::nats::parse_wire_format(options_.wire_format);
    if (!format) {
        /*
         * Refused rather than defaulted: a session that encodes msgpack while
         * the deployment decodes json answers every request with a decode
         * failure, which reads as the instance being broken.
         */
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "Refusing to connect: wire format '" << options_.wire_format
            << "' is not understood";
        return fail(session_errc::protocol_error,
            std::format("the wire format '{}' is not one this client understands",
                options_.wire_format));
    }

    ores::nats::config::nats_options opts;
    opts.url = options_.nats_url;
    opts.subject_prefix = options_.subject_prefix;
    opts.format = *format;
    if (options_.uses_tls()) {
        /*
         * Checked before the client is given them, so that a path which names
         * nothing is reported as the path it is rather than as a broker that
         * did not answer.
         */
        if (auto unreadable = unreadable_tls_file(options_)) {
            ORES_LOG_SEV(lg(), ores::logging::warn)
                << "Refusing to connect to " << options_.nats_url
                << ": " << unreadable->message;
            return std::unexpected(std::move(*unreadable));
        }

        opts.tls_ca_cert = options_.tls_ca;
        opts.tls_client_cert = options_.tls_cert;
        opts.tls_client_key = options_.tls_key;
    }

    /*
     * connect_timeout has no counterpart in the wrapped client's options, so
     * it is recorded for the caller and not yet honoured on the wire.
     */
    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Connecting to " << options_.nats_url << " (prefix '"
        << options_.subject_prefix << "', wire " << options_.wire_format
        << ", tls " << (options_.uses_tls() ? "yes" : "no") << ")";

    try {
        nats_.connect(std::move(opts));
    } catch (const std::exception& e) {
        connected_ = false;
        auto failure = connect_failure(e);
        ORES_LOG_SEV(lg(), ores::logging::error)
            << "Could not connect to " << options_.nats_url << ": "
            << failure.error().message << " ["
            << to_string(failure.error().code) << "]";
        return failure;
    } catch (...) {
        connected_ = false;
        auto failure = connect_failure();
        ORES_LOG_SEV(lg(), ores::logging::error)
            << "Could not connect to " << options_.nats_url
            << " for an unnamed reason";
        return failure;
    }

    connected_ = true;
    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Connected to " << options_.nats_url;
    return {};
}

void session_client::disconnect() {
    /*
     * The credential goes first: a connection dropped while a token is still
     * held is a session that could be resumed by accident.
     */
    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Disconnecting from " << options_.nats_url;
    try {
        nats_.clear_auth();
        nats_.disconnect();
    } catch (const std::exception&) {
        /* Teardown reports nothing: the caller asked for the session to be
         * gone, and it is gone from here either way. */
    } catch (...) {
    }

    connected_ = false;
    account_ = session_account{};
}

bool session_client::is_connected() const noexcept {
    return connected_ && nats_.is_connected();
}

bool session_client::is_authenticated() const noexcept {
    return !account_.token.empty();
}

result<session_account> session_client::authenticate(std::string_view principal,
    std::string_view password) {

    if (!is_connected()) {
        return fail(session_errc::closed,
            "the session must be connected before signing in");
    }

    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Signing in as '" << principal << "' on '"
        << options_.subject_prefix << "'";

    using ores::iam::messaging::login_request;
    using ores::iam::messaging::login_response;

    try {
        const login_request request{
            .principal = std::string(principal),
            .password = std::string(password)};

        const auto reply = ores::nats::service::request_and_decode<login_response>(
            nats_, login_request::nats_subject, request);
        if (!reply) {
            return fail(session_errc::protocol_error,
                std::format("the sign-in answer could not be decoded: {}",
                    reply.error().what()));
        }

        const auto& answer = *reply;
        if (!answer.success) {
            /*
             * The instance's own words, because it is the only party that
             * knows why it refused -- a locked account and a wrong password
             * are not the same thing to the person reading this.
             */
            const std::string message = answer.message.empty()
                ? answer.error_message : answer.message;
            ORES_LOG_SEV(lg(), ores::logging::warn)
                << "Sign-in refused for '" << principal << "' on '"
                << options_.subject_prefix << "': "
                << (message.empty() ? std::string{"no reason given"} : message)
                << " [" << (answer.error_code.empty()
                        ? std::string{"no code"} : answer.error_code)
                << "]";
            return std::unexpected(session_error{
                .code = session_errc::authentication_rejected,
                .message = message.empty()
                    ? std::string("the instance rejected these credentials")
                    : message,
                .detail = answer.error_code.empty()
                    ? answer.error_message
                    : std::format("{}: {}", answer.error_code,
                        answer.error_message)});
        }

        ores::nats::service::nats_client::login_info info;
        info.jwt = answer.token;
        info.username = answer.username;
        info.account_id = answer.account_id;
        info.tenant_id = answer.tenant_id;
        info.tenant_name = answer.tenant_name;
        info.default_party_id = answer.default_party_id.empty()
            ? answer.selected_party_id : answer.default_party_id;
        nats_.set_auth(std::move(info));

        /*
         * The party the answer scoped the token to, by name. The list the
         * answer carries is the only place the name is stated, so it is read
         * here rather than looked up later.
         */
        std::string party_name;
        std::vector<transport::party_choice> party_choices;
        for (const auto& party : answer.available_parties) {
            if (party.id == answer.selected_party_id)
                party_name = party.name;
            party_choices.push_back(transport::party_choice{
                .id = party.id, .name = party.name});
        }

        account_ = session_account{
            .token = answer.token,
            .tenant_id = answer.tenant_id,
            .tenant_name = answer.tenant_name,
            .party_id = answer.selected_party_id,
            .party_name = party_name,
            .principal = answer.username.empty()
                ? std::string(principal) : answer.username,
            .access_lifetime_s = answer.access_lifetime_s > 0
                ? answer.access_lifetime_s : 1800};

        /*
         * A session with no party and parties to choose from has to choose one
         * before it can act: the deployment's later reads are scoped by the
         * party, and a single-use token that only select_party may present
         * would refuse them. The account's default is the account's own
         * preference, so it wins; otherwise the first party is the only
         * deterministic choice left.
         */
        if (account_.party_id.empty() && !answer.available_parties.empty()) {
            const std::string chosen = !answer.default_party_id.empty()
                ? answer.default_party_id
                : answer.available_parties.front().id;
            ORES_LOG_SEV(lg(), ores::logging::info)
                << "Session has no party; selecting '" << chosen << "'";
            if (auto selected = select_party(chosen); !selected)
                return std::unexpected(selected.error());
        }

        /*
         * The parties this login may act as, read every time rather than only
         * when the answer left the name out. The sign-in answer names the party
         * it scoped the token to, but the picker in the series browser needs
         * every party the account may choose, and IAM's own list is the only
         * authority for that. A failed read leaves the answer's list in place.
         */
        {
            using ores::iam::messaging::get_my_parties_request;
            using ores::iam::messaging::get_my_parties_response;

            try {
                const auto parties =
                    ores::nats::service::authenticated_request_and_decode<
                        get_my_parties_response>(client(),
                        get_my_parties_request::nats_subject,
                        get_my_parties_request{}, options_.request_timeout);
                if (!parties) {
                    ORES_LOG_SEV(lg(), ores::logging::warn)
                        << "The parties of this session's account could not be "
                           "decoded";
                } else if (parties->result.outcome
                    != ores::utility::domain::outcome::ok) {
                    ORES_LOG_SEV(lg(), ores::logging::warn)
                        << "The deployment refused the parties read: "
                        << parties->result.message;
                } else if (account_.party_id.empty()
                    && parties->parties.size() == 1) {
                    /*
                     * One party and no selection is not a choice: the session
                     * has exactly one place it can act, and leaving it
                     * unscoped would make every later read refuse.
                     */
                    if (auto selected = select_party(
                            parties->parties.front().party_id);
                        !selected) {
                        ORES_LOG_SEV(lg(), ores::logging::warn)
                            << "Could not select the only party of this "
                               "account: " << selected.error().message;
                    }
                } else {
                    for (const auto& party : parties->parties) {
                        if (party.party_id == account_.party_id)
                            account_.party_name = party.name;
                        const bool known = std::any_of(party_choices.begin(),
                            party_choices.end(), [&party](const auto& choice) {
                                return choice.id == party.party_id;
                            });
                        if (!known) {
                            party_choices.push_back(transport::party_choice{
                                .id = party.party_id, .name = party.name});
                        }
                    }
                }
            } catch (const std::exception& e) {
                ORES_LOG_SEV(lg(), ores::logging::warn)
                    << "The parties of this session could not be read: "
                    << e.what();
            } catch (...) {
                ORES_LOG_SEV(lg(), ores::logging::warn)
                    << "The parties of this session could not be read";
            }
        }

        account_.parties = std::move(party_choices);

        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Signed in as '" << account_.principal << "' on '"
            << options_.subject_prefix << "' as tenant '"
            << account_.tenant_name << "' (" << account_.tenant_id << ")"
            << (account_.party_name.empty()
                    ? std::string{" with no party"}
                    : std::format(" in party '{}'", account_.party_name));
        return account_;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::error)
            << "Sign-in for '" << principal << "' failed in the transport: "
            << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::error)
            << "Sign-in for '" << principal << "' failed for an unnamed reason";
        return transport_failure();
    }
}

ores::nats::service::subscription session_client::subscribe(
    std::string_view subject,
    ores::nats::message_handler handler) const {
    return client().transport().subscribe(subject, std::move(handler));
}

result<std::vector<session_client::crm_rate>>
session_client::crm_rates(std::string_view party_id,
    std::string_view crm_name, bool reciprocal) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a CRM read needs a signed-in session");

    using ores::marketdata::messaging::get_crm_rates_request;
    using ores::marketdata::messaging::get_crm_rates_response;
    try {
        get_crm_rates_request request{};
        request.party_id = std::string{party_id};
        request.crm_name = std::string{crm_name};
        request.reciprocal = reciprocal;
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_crm_rates_response>(client(),
                get_crm_rates_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the CRM answer could not be decoded: {}",
                    answer.error().what()));
        if (!answer->success)
            return fail(session_errc::protocol_error,
                answer->message.empty()
                    ? std::string("the deployment refused the CRM read")
                    : answer->message);

        std::vector<crm_rate> result;
        result.reserve(answer->rates.size());
        for (const auto& item : answer->rates) {
            result.push_back(crm_rate{
                .crm_name = item.crm_name,
                .base_currency_code = item.base_currency_code,
                .quote_currency_code = item.quote_currency_code,
                .rate = item.rate,
                .status = item.status,
                .as_of = item.as_of,
                .reciprocal = item.reciprocal,
                .delta_pct = item.delta_pct});
        }
        return result;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<std::string>>
session_client::crm_names(std::string_view party_id) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a CRM name read needs a signed-in session");

    using ores::refdata::messaging::list_crm_topology_configs_request;
    using ores::refdata::messaging::list_crm_topology_configs_response;
    try {
        std::vector<std::string> result;
        std::uint32_t offset = 0;
        while (true) {
            list_crm_topology_configs_request request{};
            request.offset = offset;
            request.limit = 500;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_crm_topology_configs_response>(client(),
                    list_crm_topology_configs_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer)
                return fail(session_errc::protocol_error,
                    std::format("the CRM name answer could not be decoded: {}",
                        answer.error().what()));
            if (answer->result.outcome != ores::utility::domain::outcome::ok)
                return fail(session_errc::protocol_error,
                    answer->result.message);
            for (const auto& config : answer->crm_topology_configs) {
                if (!config.enabled
                    || boost::uuids::to_string(config.party_id)
                        != party_id)
                    continue;
                result.push_back(config.name);
            }
            offset += static_cast<std::uint32_t>(
                answer->crm_topology_configs.size());
            if (answer->crm_topology_configs.empty() || offset >= answer->total)
                break;
        }
        return result;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<session_client::pair_convention>>
session_client::currency_pair_conventions() const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a pair convention read needs a signed-in session");

    using ores::refdata::messaging::list_currency_pair_conventions_request;
    using ores::refdata::messaging::list_currency_pair_conventions_response;
    try {
        std::vector<pair_convention> result;
        std::uint32_t offset = 0;
        while (true) {
            list_currency_pair_conventions_request request{};
            request.offset = offset;
            request.limit = 500;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_currency_pair_conventions_response>(client(),
                    list_currency_pair_conventions_request::nats_subject,
                    request, options_.request_timeout);
            if (!answer)
                return fail(session_errc::protocol_error,
                    std::format("the pair convention answer could not be decoded: {}",
                        answer.error().what()));
            if (answer->result.outcome != ores::utility::domain::outcome::ok)
                return fail(session_errc::protocol_error,
                    answer->result.message);
            for (const auto& convention : answer->conventions) {
                result.push_back(pair_convention{
                    .pair_code = convention.pair_code,
                    .decimal_places = convention.decimal_places,
                    .pip_factor = convention.pip_factor,
                    .tick_size = convention.tick_size});
            }
            offset += static_cast<std::uint32_t>(answer->conventions.size());
            if (answer->conventions.empty() || offset >= answer->total)
                break;
        }
        return result;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<session_client::currency_image>>
session_client::currency_images() const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a currency image read needs a signed-in session");

    using ores::refdata::messaging::list_currencies_request;
    using ores::refdata::messaging::list_currencies_response;
    try {
        std::vector<currency_image> result;
        std::uint32_t offset = 0;
        while (true) {
            list_currencies_request request{};
            request.offset = offset;
            request.limit = 500;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_currencies_response>(client(),
                    list_currencies_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer)
                return fail(session_errc::protocol_error,
                    std::format("the currencies answer could not be decoded: {}",
                        answer.error().what()));
            if (answer->result.outcome != ores::utility::domain::outcome::ok)
                return fail(session_errc::protocol_error,
                    answer->result.message);

            for (const auto& currency : answer->currencies) {
                if (!currency.image_id)
                    continue;
                result.push_back(currency_image{
                    .currency = currency.iso_code,
                    .image_id = boost::uuids::to_string(*currency.image_id)});
            }
            offset += static_cast<std::uint32_t>(answer->currencies.size());
            if (answer->currencies.empty() || offset >= answer->total)
                break;
        }
        return result;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<session_client::image_content>
session_client::image_by_id(std::string_view image_id) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "an image read needs a signed-in session");

    using ores::assets::messaging::images_filter;
    using ores::assets::messaging::list_images_request;
    using ores::assets::messaging::list_images_response;
    try {
        list_images_request request{};
        request.limit = 1;
        request.filter = images_filter{};
        request.filter->id_one_of = std::vector<boost::uuids::uuid>{
            boost::lexical_cast<boost::uuids::uuid>(image_id)};
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                list_images_response>(client(),
                list_images_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the image answer could not be decoded: {}",
                    answer.error().what()));
        if (answer->result.outcome != ores::utility::domain::outcome::ok)
            return fail(session_errc::protocol_error, answer->result.message);
        if (answer->images.empty())
            return fail(session_errc::protocol_error,
                "the deployment holds no image with that identifier");
        return image_content{.mime_type = answer->images.front().mime_type,
            .data = answer->images.front().data};
    } catch (const boost::bad_lexical_cast&) {
        return fail(session_errc::protocol_error,
            "the image identifier is not a UUID");
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

namespace {

/**
 * @brief The deployment's decimal text as a number, when it is one.
 *
 * A curve's values arrive as text. Parsing them where the wire format is
 * decoded keeps the decimal spelling out of every layer above, and a value
 * that is not a finite number is reported as missing rather than as a zero
 * the deployment never published.
 */
[[nodiscard]] bool parse_curve_value(std::string_view text, double& value) {
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
        return false;
    return std::isfinite(value);
}

[[nodiscard]] std::vector<hedgr::session::transport::curve_instant>
to_curve_instants(
    std::vector<ores::marketdata::messaging::published_curve_set> sets) {
    using hedgr::session::transport::curve_instant;
    using hedgr::session::transport::curve_point;

    std::vector<curve_instant> curves;
    curves.reserve(sets.size());
    for (auto& set : sets) {
        curve_instant curve;
        curve.label = std::move(set.curve);
        curve.series_id = set.series_id;
        curve.as_of_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            set.as_of.time_since_epoch())
                             .count();
        curve.state_code = set.state_code;
        curve.points.reserve(set.points.size());
        for (auto& point : set.points) {
            curve_point parsed;
            parsed.pillar = std::move(point.pillar);
            parsed.value_kind = std::move(point.value_kind);
            parsed.numeric = parse_curve_value(point.value, parsed.value);
            curve.points.push_back(std::move(parsed));
        }
        curves.push_back(std::move(curve));
    }
    return curves;
}

}

result<std::vector<hedgr::model::domain::published_curve>>
session_client::published_curves(std::uint32_t limit) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a curve read needs a signed-in session");

    using ores::marketdata::messaging::list_published_curves_request;
    using ores::marketdata::messaging::list_published_curves_response;
    try {
        list_published_curves_request request;
        request.party_id = account_.party_id;
        request.limit = limit;
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                list_published_curves_response>(client(),
                list_published_curves_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the published curves answer could not be decoded: {}",
                    answer.error().what()));
        if (!answer->success)
            return fail(session_errc::read_refused,
                answer->message.empty() ? "the deployment refused the curves"
                                        : answer->message);
        std::vector<hedgr::model::domain::published_curve> heads;
        heads.reserve(answer->sets.size());
        for (auto& set : answer->sets) {
            heads.push_back(hedgr::model::domain::published_curve{
                .label = std::move(set.curve),
                .series_id = std::move(set.series_id),
                .points = set.point_count});
        }
        return heads;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<hedgr::session::transport::curve_instant>>
session_client::published_curve_sets(std::string_view series_id,
    std::uint32_t limit) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a curve read needs a signed-in session");

    using ores::marketdata::messaging::get_published_curve_sets_request;
    using ores::marketdata::messaging::get_published_curve_sets_response;
    try {
        get_published_curve_sets_request request;
        request.series_id = std::string{series_id};
        request.limit = limit;
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_published_curve_sets_response>(client(),
                get_published_curve_sets_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the curve sets answer could not be decoded: {}",
                    answer.error().what()));
        if (!answer->success)
            return fail(session_errc::read_refused,
                answer->message.empty() ? "the deployment refused the curve"
                                        : answer->message);
        return to_curve_instants(std::move(answer->sets));
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<surface_blueprint>>
session_client::fx_vol_surface_blueprints(std::uint32_t limit) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a surface read needs a signed-in session");

    using ores::refdata::messaging::list_fx_vol_surface_blueprints_request;
    using ores::refdata::messaging::list_fx_vol_surface_blueprints_response;
    try {
        std::vector<surface_blueprint> blueprints;
        std::uint32_t offset = 0;
        for (;;) {
            list_fx_vol_surface_blueprints_request request;
            request.offset = offset;
            request.limit = limit;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_fx_vol_surface_blueprints_response>(client(),
                    list_fx_vol_surface_blueprints_request::nats_subject,
                    request, options_.request_timeout);
            if (!answer)
                return fail(session_errc::protocol_error,
                    std::format("the surface blueprint answer could not be decoded: {}",
                        answer.error().what()));
            if (answer->result.outcome != ores::utility::domain::outcome::ok)
                return fail(session_errc::read_refused,
                    answer->result.message.empty()
                        ? std::string("the deployment refused the surfaces")
                        : answer->result.message);
            for (const auto& blueprint : answer->blueprints) {
                blueprints.push_back(surface_blueprint{
                    .id = boost::uuids::to_string(blueprint.id),
                    .name = blueprint.name,
                    .base_currency = blueprint.base_currency_code,
                    .quote_currency = blueprint.quote_currency_code,
                    .smile_model = blueprint.smile_model,
                    .expiries = blueprint.output_expiries,
                    .strikes = blueprint.output_strikes,
                    .party_id = blueprint.party_id.is_nil()
                        ? std::string{}
                        : boost::uuids::to_string(blueprint.party_id),
                    .series_id = blueprint.output_series_id.is_nil()
                        ? std::string{}
                        : boost::uuids::to_string(blueprint.output_series_id)});
            }
            offset += static_cast<std::uint32_t>(answer->blueprints.size());
            if (answer->blueprints.empty() || blueprints.size() >= answer->total)
                break;
        }
        return blueprints;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<surface_grid> session_client::published_fx_vol_surface(
    std::string_view blueprint_id, std::int64_t as_of_ns) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a surface read needs a signed-in session");

    using ores::marketdata::messaging::get_published_fx_vol_surface_request;
    using ores::marketdata::messaging::get_published_fx_vol_surface_response;
    try {
        get_published_fx_vol_surface_request request;
        request.blueprint_id = std::string{blueprint_id};
        request.as_of = std::chrono::system_clock::time_point{
            std::chrono::nanoseconds{as_of_ns}};
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_published_fx_vol_surface_response>(client(),
                get_published_fx_vol_surface_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the surface answer could not be decoded: {}",
                    answer.error().what()));
        if (!answer->success)
            return fail(session_errc::read_refused,
                answer->message.empty() ? "the deployment refused the surface"
                                        : answer->message);

        surface_grid grid;
        grid.blueprint_id = std::string{blueprint_id};
        grid.name = answer->blueprint_name;
        grid.as_of_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            answer->as_of.time_since_epoch())
                            .count();
        grid.publish_id = answer->publish_request_id;
        grid.facts = hedgr::model::domain::surface_facts{
            .model = answer->model,
            .strike_convention = answer->strike_convention,
            .delta_type = answer->delta_type,
            .stale_stated = true,
            .stale = answer->stale,
            .published_at_ns = answer->published_at
                ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                      answer->published_at->time_since_epoch())
                      .count()
                : 0,
            .published_by = answer->published_by};
        grid.expiries = answer->grid.expiries;
        grid.strikes = answer->grid.strikes;
        grid.values.reserve(answer->grid.points.size());
        for (const auto& point : answer->grid.points)
            grid.values.push_back(point.volatility);
        return grid;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<surface_blueprint>>
session_client::ir_vol_surface_blueprints(std::uint32_t limit) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a surface read needs a signed-in session");

    using ores::refdata::messaging::list_ir_vol_surface_blueprints_request;
    using ores::refdata::messaging::list_ir_vol_surface_blueprints_response;
    try {
        std::vector<surface_blueprint> blueprints;
        std::uint32_t offset = 0;
        for (;;) {
            list_ir_vol_surface_blueprints_request request;
            request.offset = offset;
            request.limit = limit;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_ir_vol_surface_blueprints_response>(client(),
                    list_ir_vol_surface_blueprints_request::nats_subject,
                    request, options_.request_timeout);
            if (!answer)
                return fail(session_errc::protocol_error,
                    std::format("the IR surface blueprint answer could not be "
                                "decoded: {}",
                        answer.error().what()));
            if (answer->result.outcome != ores::utility::domain::outcome::ok)
                return fail(session_errc::read_refused,
                    answer->result.message.empty()
                        ? std::string("the deployment refused the IR surfaces")
                        : answer->result.message);
            for (const auto& blueprint : answer->blueprints) {
                blueprints.push_back(surface_blueprint{
                    .id = boost::uuids::to_string(blueprint.id),
                    .name = blueprint.name,
                    .base_currency = blueprint.currency_code,
                    .smile_model = blueprint.smile_model,
                    .expiries = blueprint.output_expiries,
                    .strikes = blueprint.output_strike_levels,
                    .party_id = blueprint.party_id.is_nil()
                        ? std::string{}
                        : boost::uuids::to_string(blueprint.party_id),
                    .kind = hedgr::model::domain::surface_kind::ir,
                    .terms = blueprint.output_terms,
                    .volatility_type = blueprint.volatility_type,
                    .shift = blueprint.shift,
                    .series_id = blueprint.output_series_id.is_nil()
                        ? std::string{}
                        : boost::uuids::to_string(blueprint.output_series_id)});
            }
            offset += static_cast<std::uint32_t>(answer->blueprints.size());
            if (answer->blueprints.empty() || blueprints.size() >= answer->total)
                break;
        }
        return blueprints;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<surface_grid> session_client::published_ir_vol_surface(
    std::string_view blueprint_id, std::int64_t as_of_ns) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "a surface read needs a signed-in session");

    using ores::marketdata::messaging::get_published_ir_vol_surface_request;
    using ores::marketdata::messaging::get_published_ir_vol_surface_response;
    try {
        get_published_ir_vol_surface_request request;
        request.blueprint_id = std::string{blueprint_id};
        request.as_of = std::chrono::system_clock::time_point{
            std::chrono::nanoseconds{as_of_ns}};
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_published_ir_vol_surface_response>(client(),
                get_published_ir_vol_surface_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the IR surface answer could not be decoded: {}",
                    answer.error().what()));
        if (!answer->success)
            return fail(session_errc::read_refused,
                answer->message.empty()
                    ? "the deployment refused the IR surface"
                    : answer->message);

        surface_grid grid;
        grid.blueprint_id = std::string{blueprint_id};
        grid.name = answer->blueprint_name;
        grid.as_of_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            answer->as_of.time_since_epoch())
                            .count();
        grid.publish_id = answer->publish_request_id;
        grid.facts = hedgr::model::domain::surface_facts{
            .model = answer->model,
            .published_at_ns = answer->published_at
                ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                      answer->published_at->time_since_epoch())
                      .count()
                : 0,
            .published_by = answer->published_by};
        grid.expiries = answer->expiries;
        grid.terms = answer->terms;
        grid.strikes = answer->strike_levels;

        /*
         * Each point names its own expiry, term and strike level, so it is
         * placed by those names rather than by its position in the answer. A
         * cell no point names stays NaN, which the plot leaves out.
         */
        const auto index_of = [](const std::vector<std::string>& axis,
                                  const std::string& name) {
            const auto found = std::ranges::find(axis, name);
            return static_cast<std::size_t>(found - axis.begin());
        };
        /*
         * An answer that names no terms is one layer, as the surface table
         * reads it, and each point goes to that layer whatever term it names.
         */
        const auto terms = std::max<std::size_t>(grid.terms.size(), 1);
        const auto strikes = grid.strikes.size();
        grid.values.assign(grid.expiries.size() * terms * strikes,
            std::numeric_limits<double>::quiet_NaN());
        for (const auto& point : answer->points) {
            const auto e = index_of(grid.expiries, point.expiry);
            const auto t = grid.terms.empty()
                ? std::size_t{0}
                : index_of(grid.terms, point.term);
            const auto s = index_of(grid.strikes, point.strike_level);
            if (e < grid.expiries.size() && t < terms && s < strikes)
                grid.values[(e * terms + t) * strikes + s] = point.volatility;
            else
                ORES_LOG_SEV(lg(), ores::logging::warn)
                    << "IR surface '" << grid.name << "' holds a point at "
                    << point.expiry << "/" << point.term << "/"
                    << point.strike_level << " its axes do not name";
        }
        ORES_LOG_SEV(lg(), ores::logging::debug)
            << "IR surface '" << grid.name << "': " << answer->points.size()
            << " points for " << grid.expiries.size() << " expiries by "
            << terms << " terms by " << strikes << " strike levels";
        return grid;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::vector<hedgr::session::transport::market_point>>
session_client::market_series_observations(std::string_view uri,
    std::string_view provider_code, std::string_view party_id,
    int days) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "an observation read needs a signed-in session");

    using ores::marketdata::messaging::get_observation_window_request;
    using ores::marketdata::messaging::get_observation_window_response;
    try {
        const auto today = std::chrono::floor<std::chrono::days>(
            std::chrono::system_clock::now());
        get_observation_window_request request;
        request.item = std::string{uri};
        request.provider_code = std::string{provider_code};
        request.party_id = std::string{party_id};
        request.to = std::chrono::year_month_day{today};
        request.days = days < 1 ? 1 : days;
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_observation_window_response>(client(),
                get_observation_window_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the observation answer could not be decoded: {}",
                    answer.error().what()));
        if (answer->result.outcome != ores::utility::domain::outcome::ok)
            return fail(session_errc::read_refused,
                answer->result.message.empty()
                    ? std::string("the deployment refused the observations")
                    : answer->result.message);
        if (answer->coordinates.size() != answer->values.size()
            || answer->observed_at.size() != answer->values.size())
            return fail(session_errc::protocol_error,
                std::format("the observation answer holds {} values, {} "
                            "coordinates and {} instants",
                    answer->values.size(), answer->coordinates.size(),
                    answer->observed_at.size()));

        std::vector<hedgr::session::transport::market_point> points;
        points.reserve(answer->values.size());
        for (std::size_t i = 0; i < answer->values.size(); ++i) {
            double value = 0.0;
            if (!parse_curve_value(answer->values[i], value))
                continue;
            points.push_back(hedgr::session::transport::market_point{
                .at_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    answer->observed_at[i].time_since_epoch())
                             .count(),
                .value = value,
                .term = hedgr::session::market::series_term(
                    answer->coordinates[i])});
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read " << points.size() << " observations of '"
            << answer->provider_code << "' over " << answer->days
            << " day(s) for " << uri;
        return points;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

namespace {

/*
 * The two help the evolution read below and are written further down, beside
 * the tick reads that use them: an identity resolved by listing the
 * deployment's own, and the wall clock the range's open end is taken from.
 */
[[nodiscard]] result<ores::marketdata::messaging::resolve_series_identity_request>
series_identity(ores::nats::service::nats_client& nats,
    std::string_view series_id, std::chrono::milliseconds timeout);
[[nodiscard]] std::int64_t clock_now_ns();

}

result<hedgr::session::transport::series_evolution>
session_client::market_series_evolution(std::string_view series_id,
    const hedgr::model::domain::market_series_identity& identity,
    std::int64_t from_ns, std::int64_t to_ns) const {
    if (!is_connected() || !is_authenticated())
        return fail(session_errc::not_authenticated,
            "an evolution read needs a signed-in session");

    using ores::marketdata::messaging::get_series_evolution_request;
    using ores::marketdata::messaging::get_series_evolution_response;
    try {
        get_series_evolution_request request;
        if (!identity.empty()) {
            request.series_identity.asset = identity.asset;
            request.series_identity.scope = identity.scope;
            request.series_identity.instrument_type = identity.instrument_type;
            request.series_identity.quote_type = identity.quote_type;
            request.series_identity.party_id = identity.party_id;
            request.series_identity.provider_code = identity.provider_code;
            request.series_identity.fields.reserve(identity.fields.size());
            for (const auto& field : identity.fields) {
                request.series_identity.fields.push_back(
                    {.name = field.name, .text = field.text});
            }
        } else {
            auto listed = series_identity(client(), series_id,
                options_.request_timeout);
            if (!listed)
                return std::unexpected(std::move(listed.error()));
            request.series_identity = std::move(*listed);
        }
        request.from_instant = std::chrono::system_clock::time_point{
            std::chrono::nanoseconds{from_ns}};
        request.to_instant = std::chrono::system_clock::time_point{
            std::chrono::nanoseconds{to_ns == 0 ? clock_now_ns() : to_ns}};
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_series_evolution_response>(client(),
                get_series_evolution_request::nats_subject, request,
                options_.request_timeout);
        if (!answer)
            return fail(session_errc::protocol_error,
                std::format("the evolution answer could not be decoded: {}",
                    answer.error().what()));
        if (!answer->success)
            return fail(session_errc::read_refused,
                answer->message.empty()
                    ? std::string("the deployment refused the evolution")
                    : answer->message);

        hedgr::session::transport::series_evolution evolution;
        evolution.fields = answer->coordinate_fields;
        evolution.nodes.reserve(answer->nodes.size());
        for (const auto& node : answer->nodes)
            evolution.nodes.push_back(node.coordinates);
        evolution.instants.reserve(answer->instants.size());
        for (const auto& held : answer->instants) {
            hedgr::session::transport::series_evolution::instant instant;
            instant.as_of_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    held.as_of.time_since_epoch())
                    .count();
            instant.values.assign(evolution.nodes.size(),
                std::numeric_limits<double>::quiet_NaN());
            for (std::size_t i = 0;
                i < held.values.size() && i < evolution.nodes.size(); ++i) {
                double value = 0.0;
                if (parse_curve_value(held.values[i], value))
                    instant.values[i] = value;
            }
            evolution.instants.push_back(std::move(instant));
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Evolution of series '" << series_id << "': "
            << evolution.fields.size() << " axis field(s), "
            << evolution.nodes.size() << " nodes, "
            << evolution.instants.size() << " instants";
        return evolution;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<int> session_client::refresh() {
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a token can only be refreshed by a signed-in session");
    }

    using ores::iam::messaging::refresh_request;
    using ores::iam::messaging::refresh_response;

    try {
        const auto reply =
            ores::nats::service::authenticated_request_and_decode<
                refresh_response>(client(), refresh_request::nats_subject,
                refresh_request{}, options_.request_timeout);
        if (!reply) {
            return fail(session_errc::protocol_error,
                std::format("the token refresh answer could not be decoded: {}",
                    reply.error().what()));
        }

        const auto& answer = *reply;
        if (!answer.success) {
            return std::unexpected(session_error{
                .code = session_errc::authentication_rejected,
                .message = answer.message.empty()
                    ? std::string("the instance refused to refresh the session")
                    : answer.message,
                .detail = std::format("{} answered success=false",
                    refresh_request::nats_subject)});
        }

        auto info = nats_.auth();
        info.jwt = answer.token;
        nats_.set_auth(std::move(info));
        account_.token = answer.token;
        if (answer.access_lifetime_s > 0)
            account_.access_lifetime_s = answer.access_lifetime_s;

        return account_.access_lifetime_s;
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

template <typename Request>
result<void> session_client::choose_party(std::string_view party_id) {
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a party can only be chosen by a signed-in session");
    }

    using response_type = typename Request::response_type;

    try {
        const Request request{.party_id = std::string(party_id)};

        const auto reply =
            ores::nats::service::authenticated_request_and_decode<response_type>(
                nats_, Request::nats_subject, request,
                options_.request_timeout);
        if (!reply) {
            return fail(session_errc::protocol_error,
                std::format("the party selection answer could not be decoded: {}",
                    reply.error().what()));
        }

        const auto& answer = *reply;
        if (!answer.success) {
            return std::unexpected(session_error{
                .code = session_errc::authentication_rejected,
                .message = answer.message.empty()
                    ? std::string("the instance refused this party")
                    : answer.message,
                .detail = std::format("{} answered success=false",
                    Request::nats_subject)});
        }

        /*
         * The selection hands back a fresh token scoped to the party, so the
         * credential the session holds is replaced rather than kept.
         */
        auto info = nats_.auth();
        info.jwt = answer.token;
        info.default_party_id = std::string(party_id);
        nats_.set_auth(std::move(info));

        account_.token = answer.token;
        account_.party_id = std::string(party_id);
        account_.party_name = answer.party_name;
        account_.access_lifetime_s = answer.access_lifetime_s > 0
            ? answer.access_lifetime_s : account_.access_lifetime_s;
        if (!answer.tenant_name.empty())
            account_.tenant_name = answer.tenant_name;
        if (!answer.username.empty())
            account_.principal = answer.username;

        return {};
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<void> session_client::select_party(std::string_view party_id) {
    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Selecting party '" << party_id << "' on '"
        << options_.subject_prefix << "'";
    return choose_party<ores::iam::messaging::select_party_request>(party_id);
}

result<void> session_client::switch_party(std::string_view party_id) {
    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Switching to party '" << party_id << "' on '"
        << options_.subject_prefix << "'";
    return choose_party<ores::iam::messaging::switch_party_request>(party_id);
}

result<void> session_client::logout() {
    if (!is_authenticated()) {
        /*
         * Nothing to sign out of. The state the caller asked for already
         * holds, so this is a success rather than an error: a sign-out is a
         * state, and repeating it must not fail.
         */
        nats_.clear_auth();
        account_ = session_account{};
        return {};
    }

    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Signing out of '" << options_.subject_prefix << "'";

    using ores::iam::messaging::logout_request;
    using ores::iam::messaging::logout_response;

    const auto outcome = [&]() -> result<void> {
        try {
            const auto reply =
                ores::nats::service::authenticated_request_and_decode<logout_response>(
                    nats_, logout_request::nats_subject, logout_request{},
                    options_.request_timeout);
            if (!reply) {
                return fail(session_errc::protocol_error,
                    std::format("the sign-out answer could not be decoded: {}",
                        reply.error().what()));
            }
            if (!reply->success) {
                return std::unexpected(session_error{
                    .code = session_errc::authentication_rejected,
                    .message = reply->message.empty()
                        ? std::string("the instance refused the sign-out")
                        : reply->message,
                    .detail = std::format("{} answered success=false",
                        logout_request::nats_subject)});
            }
            return {};
        } catch (const std::exception& e) {
            return transport_failure(e);
        } catch (...) {
            return transport_failure();
        }
    }();

    /*
     * The credential is dropped whatever the instance answered: a caller
     * that asked to sign out must not still be holding a token afterwards,
     * and a call that could not be delivered must not leave the session
     * looking signed in.
     */
    nats_.clear_auth();
    account_ = session_account{};

    return outcome;
}

result<std::string> session_client::request(std::string_view relative_subject,
    std::string_view json) const {

    if (!is_connected()) {
        return fail(session_errc::closed,
            "a request needs an open connection to the instance");
    }

    try {
        const auto reply = client().request(relative_subject, json);
        return std::string(reinterpret_cast<const char*>(reply.data.data()),
            reply.data.size());
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<std::string>
session_client::authenticated_request(std::string_view relative_subject,
    std::string_view json) const {

    if (!is_connected()) {
        return fail(session_errc::closed,
            "a request needs an open connection to the instance");
    }

    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "an authenticated request needs a signed-in session");
    }

    try {
        const auto reply = client().authenticated_request(relative_subject, json,
            options_.request_timeout);
        return std::string(reinterpret_cast<const char*>(reply.data.data()),
            reply.data.size());
    } catch (const std::exception& e) {
        return transport_failure(e);
    } catch (...) {
        return transport_failure();
    }
}

result<bootstrap_status> session_client::bootstrap_status() const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a request needs an open connection to the instance");
    }

    /*
     * Asking whether a deployment has been set up cannot require having been
     * set up, so this is one of the two reads that go out without a token.
     */
    using ores::iam::messaging::bootstrap_status_request;
    using ores::iam::messaging::bootstrap_status_response;

    const auto answer = anonymous_read<bootstrap_status_request,
        bootstrap_status_response>(*this, options_);
    if (!answer)
        return std::unexpected(answer.error());

    /*
     * Qualified because the method shares its name with the type it returns,
     * and an unqualified use inside the method finds the method.
     */
    return transport::bootstrap_status{
        .is_in_bootstrap_mode = answer->is_in_bootstrap_mode,
        .has_tenant = answer->has_tenant,
        .message = answer->message,
        .version = answer->version};
}

result<password_policy> session_client::password_policy() const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a request needs an open connection to the instance");
    }

    /*
     * The second read that needs no credential, and for the same reason as the
     * bootstrap one: the screen that shows the rules is the one a person signs
     * in on, so there is no session to present when it is drawn.
     */
    using ores::iam::messaging::get_password_policy_request;
    using ores::iam::messaging::get_password_policy_response;

    const auto answer = anonymous_read<get_password_policy_request,
        get_password_policy_response>(*this, options_);
    if (!answer)
        return std::unexpected(answer.error());

    return transport::password_policy{
        .success = answer->success,
        .message = answer->message,
        .min_length = answer->min_length,
        .require_uppercase = answer->require_uppercase,
        .require_lowercase = answer->require_lowercase,
        .require_digit = answer->require_digit,
        .require_special = answer->require_special,
        .special_chars = answer->special_chars};
}

result<void> session_client::resume(std::string_view token,
    std::string_view principal) {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a token needs an open connection to the instance");
    }
    if (token.empty()) {
        return fail(session_errc::not_authenticated,
            "a session cannot resume with an empty token");
    }

    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Resuming a session on '" << options_.subject_prefix
        << "' as '" << principal << "'";

    ores::nats::service::nats_client::login_info info;
    info.jwt = std::string(token);
    info.username = std::string(principal);
    nats_.set_auth(std::move(info));

    account_ = session_account{.token = std::string(token),
        .principal = std::string(principal)};
    return {};
}

result<deployment_read> session_client::deployment() const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a deployment read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a deployment read needs a signed-in session");
    }

    using ores::iam::messaging::list_tenant_types_request;
    using ores::iam::messaging::list_tenant_types_response;
    using ores::iam::messaging::list_tenants_request;
    using ores::iam::messaging::list_tenants_response;
    using ores::iam::messaging::tenants_filter;

    ORES_LOG_SEV(lg(), ores::logging::debug)
        << "Reading the deployment on '" << options_.subject_prefix << "'";

    try {
        /*
         * The set of types a person's tenants may have, read rather than
         * assumed. A deployment that adds a type gets it counted without a
         * change here, and the two machinery types stay excluded by name.
         */
        list_tenant_types_request types_request{};
        types_request.limit = 100;
        const auto types_answer =
            ores::nats::service::authenticated_request_and_decode<
                list_tenant_types_response>(client(),
                list_tenant_types_request::nats_subject, types_request,
                options_.request_timeout);
        if (!types_answer) {
            return fail(session_errc::protocol_error,
                std::format("the tenant types answer could not be decoded: {}",
                    types_answer.error().what()));
        }
        if (types_answer->result.outcome != ores::utility::domain::outcome::ok) {
            return fail(session_errc::protocol_error,
                types_answer->result.message.empty()
                    ? std::string("the deployment refused the tenant types read")
                    : types_answer->result.message);
        }

        std::vector<std::string> shown;
        shown.reserve(types_answer->types.size());
        for (const auto& type : types_answer->types) {
            if (type.type == system_tenant_type
                || type.type == automation_tenant_type) {
                continue;
            }
            shown.push_back(type.type);
        }

        /*
         * One count is one list read that asks for its total and one row, so
         * the deployment answers from its own index rather than from a page
         * nobody reads. The status and the type are both filters rather than
         * fields on the rows, because the total is the deployment's answer and
         * filtering it here would count what this client happened to fetch.
         */
        const auto count = [&](std::string status,
                               std::string type) -> result<std::uint64_t> {
            list_tenants_request request{};
            request.limit = 1;
            tenants_filter filter{};
            if (!type.empty())
                filter.type = std::move(type);
            if (!status.empty())
                filter.status = std::move(status);
            filter.type_one_of = shown;
            request.filter = std::move(filter);

            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_tenants_response>(client(),
                    list_tenants_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer) {
                return fail(session_errc::protocol_error,
                    std::format("the tenant count answer could not be decoded: {}",
                        answer.error().what()));
            }
            if (answer->result.outcome
                != ores::utility::domain::outcome::ok) {
                return fail(session_errc::protocol_error,
                    answer->result.message.empty()
                        ? std::string("the deployment refused a tenant count")
                        : answer->result.message);
            }
            return answer->total;
        };

        const auto total = count({}, {});
        if (!total)
            return std::unexpected(total.error());
        const auto in_service = count("active", {});
        if (!in_service)
            return std::unexpected(in_service.error());
        const auto on_evaluation = count({}, "evaluation");
        if (!on_evaluation)
            return std::unexpected(on_evaluation.error());
        const auto setting_up = count("bootstrapping", {});
        if (!setting_up)
            return std::unexpected(setting_up.error());
        const auto attention = count("suspended", {});
        if (!attention)
            return std::unexpected(attention.error());

        /*
         * The roster is the same filter with rows asked for. Fifty is a screen,
         * not a page: the command centre's tenant list is the first fifty and
         * says so, and a full paged roster is a later screen with its own
         * controls.
         */
        list_tenants_request page_request{};
        page_request.limit = 50;
        tenants_filter page_filter{};
        page_filter.type_one_of = shown;
        page_request.filter = std::move(page_filter);
        const auto page =
            ores::nats::service::authenticated_request_and_decode<
                list_tenants_response>(client(),
                list_tenants_request::nats_subject, page_request,
                options_.request_timeout);
        if (!page) {
            return fail(session_errc::protocol_error,
                std::format("the tenant roster answer could not be decoded: {}",
                    page.error().what()));
        }
        if (page->result.outcome != ores::utility::domain::outcome::ok) {
            return fail(session_errc::protocol_error,
                page->result.message.empty()
                    ? std::string("the deployment refused the tenant roster")
                    : page->result.message);
        }

        deployment_read read;
        read.tenant_total = *total;
        read.in_service = *in_service;
        read.on_evaluation = *on_evaluation;
        read.setting_up = *setting_up;
        read.needing_attention = *attention;
        read.tenants.reserve(page->tenants.size());
        for (const auto& row : page->tenants) {
            read.tenants.push_back(tenant_summary{.id =
                                                      boost::uuids::to_string(row.id),
                .name = row.name,
                .status = row.status,
                .type = row.type});
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Deployment '" << options_.subject_prefix
            << "': " << read.tenant_total << " tenants (" << read.in_service
            << " in service, " << read.on_evaluation << " on evaluation, "
            << read.setting_up << " setting up, " << read.needing_attention
            << " needing attention)";
        return read;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::error)
            << "Reading the deployment on '" << options_.subject_prefix
            << "' failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::error)
            << "Reading the deployment on '" << options_.subject_prefix
            << "' failed for an unnamed reason";
        return transport_failure();
    }
}

result<std::vector<market_series_summary>>
session_client::market_series(std::uint32_t page_size) const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a market series read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a market series read needs a signed-in session");
    }

    using ores::marketdata::messaging::list_market_series_request;
    using ores::marketdata::messaging::list_market_series_response;

    try {
        /*
         * The deployment holds more series than one answer carries, so the
         * list is paged until its own total is reached. A single read of every
         * row is slow enough to time out, which is why the page is a few
         * hundred rather than everything: a truncated catalogue is a chart
         * that never finds its series and a curve that holds one tenor, and
         * both read as an empty deployment.
         */
        constexpr std::uint32_t default_page = 250;
        const auto limit_rows = page_size == 0 ? default_page : page_size;
        std::vector<market_series_summary> rows;
        std::uint32_t offset = 0;
        for (;;) {
            list_market_series_request request{};
            request.offset = offset;
            request.limit = limit_rows;
            /*
             * The deployment states which fields a list may be ordered by, and
             * the series URI is not one of them. The read is sorted here
             * instead, so the order a screen shows does not depend on the
             * wire's vocabulary.
             */
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_market_series_response>(client(),
                    list_market_series_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer) {
                ORES_LOG_SEV(lg(), ores::logging::warn)
                    << "The market series answer could not be decoded: "
                    << answer.error().what();
                return fail(session_errc::protocol_error,
                    std::format("the market series answer could not be "
                                "decoded: {}",
                        answer.error().what()));
            }
            if (answer->result.outcome != ores::utility::domain::outcome::ok) {
                return fail(session_errc::protocol_error,
                    answer->result.message.empty()
                        ? std::string("the deployment refused the market series")
                        : answer->result.message);
            }

            for (const auto& row : answer->market_series) {
                rows.push_back(market::summarise_series(row));
            }
            offset += static_cast<std::uint32_t>(answer->market_series.size());
            if (answer->market_series.empty() || rows.size() >= answer->total)
                break;
        }
        std::sort(rows.begin(), rows.end(),
            [](const market_series_summary& a, const market_series_summary& b) {
                return std::tie(a.asset_class, a.label, a.provider_code)
                    < std::tie(b.asset_class, b.label, b.provider_code);
            });

        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read " << rows.size() << " market series on '"
            << options_.subject_prefix << "'";
        return rows;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The market series read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The market series read failed for an unnamed reason";
        return transport_failure();
    }
}

namespace {

/**
 * @brief One wire instrument, read into the domain's own terms.
 *
 * The two instants are converted here, where the deployment's clock spelling is
 * still in hand, so nothing above this layer handles a time_point for a market
 * fact.
 */
[[nodiscard]] hedgr::model::domain::market_instrument
to_instrument(const ores::marketdata::messaging::market_instrument& wire) {
    using hedgr::model::domain::instrument_axis;
    using hedgr::model::domain::instrument_source;
    using hedgr::model::domain::market_instrument;

    const auto epoch_ns = [](std::chrono::system_clock::time_point when) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            when.time_since_epoch())
            .count();
    };

    market_instrument out;
    out.instrument_id = wire.instrument_id;
    out.kind = wire.kind;
    out.name = wire.name;
    out.currency = wire.currency;
    out.base_currency = wire.base_currency;
    out.quote_currency = wire.quote_currency;
    out.instrument_type = wire.instrument_type;
    out.quote_type = wire.quote_type;
    out.forward_start = wire.forward_start;
    out.party_id = wire.party_id;
    out.stale = wire.stale;
    out.as_of_ns = epoch_ns(wire.as_of);
    for (const auto& axis : wire.axes)
        out.axes.push_back(instrument_axis{
            .field = axis.field, .values = axis.values});
    for (const auto& source : wire.sources) {
        out.sources.push_back(instrument_source{
            .provider_code = source.provider_code,
            .provider_kind = source.provider_kind,
            .series_id = source.series_id,
            .as_of_ns = epoch_ns(source.as_of),
            .age_seconds = source.age_seconds,
            .stale = source.stale});
    }
    return out;
}

}

result<hedgr::model::domain::fx_montage> session_client::fx_montage(
    std::string_view base_currency, const std::vector<std::string>& providers,
    std::int64_t as_of_ns) const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "an FX montage read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "an FX montage read needs a signed-in session");
    }
    if (base_currency.empty()) {
        return fail(session_errc::read_refused,
            "an FX montage read needs a base currency");
    }

    using ores::marketdata::messaging::get_fx_montage_request;
    using ores::marketdata::messaging::get_fx_montage_response;

    try {
        get_fx_montage_request request;
        request.base_currency = base_currency;
        request.providers = providers;
        if (as_of_ns != 0) {
            request.as_of = std::chrono::system_clock::time_point{
                std::chrono::nanoseconds{as_of_ns}};
        }
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_fx_montage_response>(client(),
                get_fx_montage_request::nats_subject, request,
                options_.request_timeout);
        if (!answer) {
            return fail(session_errc::protocol_error,
                std::format("the FX montage answer could not be decoded: {}",
                    answer.error().what()));
        }
        if (!answer->success) {
            return fail(session_errc::read_refused,
                answer->message.empty()
                    ? std::format("the deployment refused the {} montage",
                          base_currency)
                    : answer->message);
        }

        const auto epoch_ns = [](std::chrono::system_clock::time_point when) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                when.time_since_epoch())
                .count();
        };

        hedgr::model::domain::fx_montage montage;
        montage.base_currency = answer->base_currency.empty()
            ? std::string{base_currency} : answer->base_currency;
        montage.as_of_ns = epoch_ns(answer->as_of);
        montage.change_since_ns = epoch_ns(answer->change_since);
        montage.pairs.reserve(answer->pairs.size());
        for (const auto& pair : answer->pairs) {
            hedgr::model::domain::montage_pair out;
            out.pair_name = pair.pair_name;
            out.base_currency = pair.base_currency;
            out.quote_currency = pair.quote_currency;
            out.consensus = pair.consensus;
            out.change_pct = pair.change_pct;
            out.day_high = pair.day_high;
            out.day_low = pair.day_low;
            out.spots.reserve(pair.spot_by_provider.size());
            for (const auto& spot : pair.spot_by_provider) {
                out.spots.push_back(hedgr::model::domain::montage_spot{
                    .provider_code = spot.provider_code,
                    .value = spot.value,
                    .as_of_ns = epoch_ns(spot.as_of),
                    .age_seconds = spot.age_seconds,
                    .stale = spot.stale,
                    .series_id = spot.series_id});
            }
            montage.pairs.push_back(std::move(out));
        }

        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read an FX montage for " << montage.base_currency << " of "
            << montage.pairs.size() << " pairs on '"
            << options_.subject_prefix << "'";
        return montage;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The FX montage read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The FX montage read failed for an unnamed reason";
        return transport_failure();
    }
}

result<hedgr::model::domain::rate_ladder> session_client::rate_ladder(
    std::string_view currency, std::string_view instrument_type,
    std::string_view forward_start, const std::vector<std::string>& providers,
    std::int64_t as_of_ns) const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a rate ladder read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a rate ladder read needs a signed-in session");
    }
    if (currency.empty()) {
        return fail(session_errc::read_refused,
            "a rate ladder read needs a currency");
    }

    using ores::marketdata::messaging::get_rate_ladder_request;
    using ores::marketdata::messaging::get_rate_ladder_response;

    try {
        get_rate_ladder_request request;
        request.currency = currency;
        request.instrument_type = instrument_type;
        request.forward_start = forward_start;
        request.providers = providers;
        if (as_of_ns != 0) {
            request.as_of = std::chrono::system_clock::time_point{
                std::chrono::nanoseconds{as_of_ns}};
        }
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                get_rate_ladder_response>(client(),
                get_rate_ladder_request::nats_subject, request,
                options_.request_timeout);
        if (!answer) {
            return fail(session_errc::protocol_error,
                std::format("the rate ladder answer could not be decoded: {}",
                    answer.error().what()));
        }
        if (!answer->success) {
            return fail(session_errc::read_refused,
                answer->message.empty()
                    ? std::format("the deployment refused the {} ladder",
                          currency)
                    : answer->message);
        }

        hedgr::model::domain::rate_ladder ladder;
        ladder.currency = answer->currency.empty()
            ? std::string{currency} : answer->currency;
        ladder.instrument_type = answer->instrument_type;
        ladder.forward_start = answer->forward_start;
        ladder.as_of_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            answer->as_of.time_since_epoch())
                              .count();
        ladder.provider_count = answer->provider_count;
        ladder.tenor_convention = answer->tenor_convention;
        ladder.day_count_convention = answer->day_count_convention;
        ladder.rungs.reserve(answer->rungs.size());
        for (const auto& rung : answer->rungs) {
            hedgr::model::domain::ladder_rung out;
            out.tenor = rung.tenor;
            /* The date is the deployment's; formatting it is not computing it. */
            out.maturity = rung.maturity_date.ok()
                ? std::format("{:%Y-%m-%d}", rung.maturity_date)
                : std::string{};
            out.year_fraction = rung.year_fraction;
            out.consensus = hedgr::model::domain::ladder_consensus{
                .value = rung.consensus.value,
                .method = rung.consensus.method,
                .providers_used = rung.consensus.providers_used};
            out.quotes.reserve(rung.quotes.size());
            for (const auto& quote : rung.quotes) {
                out.quotes.push_back(hedgr::model::domain::ladder_quote{
                    .provider_code = quote.provider_code,
                    .value = quote.value,
                    .as_of_ns = std::chrono::duration_cast<
                        std::chrono::nanoseconds>(quote.as_of.time_since_epoch())
                                    .count(),
                    .age_seconds = quote.age_seconds,
                    .stale = quote.stale,
                    .series_id = quote.series_id});
            }
            ladder.rungs.push_back(std::move(out));
        }

        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read a " << ladder.currency << " rate ladder of "
            << ladder.rungs.size() << " rungs from " << ladder.provider_count
            << " providers on '" << options_.subject_prefix << "'";
        return ladder;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The rate ladder read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The rate ladder read failed for an unnamed reason";
        return transport_failure();
    }
}

result<std::vector<hedgr::model::domain::market_instrument>>
session_client::list_instruments(
    const hedgr::model::domain::instrument_filter& filter,
    std::uint32_t page_size) const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "an instrument read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "an instrument read needs a signed-in session");
    }

    using ores::marketdata::messaging::list_instruments_request;
    using ores::marketdata::messaging::list_instruments_response;

    try {
        std::vector<hedgr::model::domain::market_instrument> rows;
        std::int64_t offset = 0;
        const auto page = static_cast<std::int64_t>(page_size == 0 ? 1 : page_size);
        for (;;) {
            list_instruments_request request{};
            request.query = filter.query;
            request.kinds = filter.kinds;
            request.provider_code = filter.provider_code;
            request.offset = offset;
            request.limit = page;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_instruments_response>(client(),
                    list_instruments_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer) {
                return fail(session_errc::protocol_error,
                    std::format("the instrument answer could not be decoded: {}",
                        answer.error().what()));
            }
            if (!answer->success) {
                return fail(session_errc::read_refused,
                    answer->message.empty()
                        ? std::string("the deployment refused the instruments")
                        : answer->message);
            }
            for (const auto& wire : answer->instruments)
                rows.push_back(to_instrument(wire));
            offset += static_cast<std::int64_t>(answer->instruments.size());
            if (answer->instruments.empty() || offset >= answer->total)
                break;
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read " << rows.size() << " market instruments on '"
            << options_.subject_prefix << "'"
            << (filter.query.empty()
                    ? std::string()
                    : std::format(" for query '{}'", filter.query));
        return rows;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The instrument read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The instrument read failed for an unnamed reason";
        return transport_failure();
    }
}

result<std::vector<hedgr::model::domain::market_provider_row>>
session_client::list_providers() const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a provider read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a provider read needs a signed-in session");
    }

    using ores::marketdata::messaging::list_providers_request;
    using ores::marketdata::messaging::list_providers_response;

    try {
        std::vector<hedgr::model::domain::market_provider_row> rows;
        std::uint32_t offset = 0;
        for (;;) {
            list_providers_request request{};
            request.offset = offset;
            request.limit = 100;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_providers_response>(client(),
                    list_providers_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer) {
                return fail(session_errc::protocol_error,
                    std::format("the provider answer could not be decoded: {}",
                        answer.error().what()));
            }
            if (answer->result.outcome != ores::utility::domain::outcome::ok) {
                return fail(session_errc::read_refused,
                    answer->result.message.empty()
                        ? std::string("the deployment refused the providers")
                        : answer->result.message);
            }
            for (const auto& provider : answer->providers) {
                rows.push_back(hedgr::model::domain::market_provider_row{
                    .code = provider.code,
                    .name = provider.name,
                    .kind = provider.kind});
            }
            offset += static_cast<std::uint32_t>(answer->providers.size());
            if (answer->providers.empty() || rows.size() >= answer->total)
                break;
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read " << rows.size() << " market providers on '"
            << options_.subject_prefix << "'";
        return rows;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The market provider read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The market provider read failed for an unnamed reason";
        return transport_failure();
    }
}

result<std::vector<hedgr::model::domain::market_feed_row>>
session_client::list_feeds() const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a feed read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a feed read needs a signed-in session");
    }

    using ores::marketdata::messaging::list_feeds_request;
    using ores::marketdata::messaging::list_feeds_response;

    try {
        std::vector<hedgr::model::domain::market_feed_row> rows;
        std::uint32_t offset = 0;
        for (;;) {
            list_feeds_request request{};
            request.offset = offset;
            request.limit = 100;
            const auto answer =
                ores::nats::service::authenticated_request_and_decode<
                    list_feeds_response>(client(),
                    list_feeds_request::nats_subject, request,
                    options_.request_timeout);
            if (!answer) {
                return fail(session_errc::protocol_error,
                    std::format("the feed answer could not be decoded: {}",
                        answer.error().what()));
            }
            if (answer->result.outcome != ores::utility::domain::outcome::ok) {
                return fail(session_errc::read_refused,
                    answer->result.message.empty()
                        ? std::string("the deployment refused the feeds")
                        : answer->result.message);
            }
            for (const auto& feed : answer->feeds) {
                rows.push_back(hedgr::model::domain::market_feed_row{
                    .name = feed.name,
                    .publisher_code = feed.publisher_code,
                    .service = feed.service,
                    .is_default = feed.is_default});
            }
            offset += static_cast<std::uint32_t>(answer->feeds.size());
            if (answer->feeds.empty() || rows.size() >= answer->total)
                break;
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Read " << rows.size() << " market feeds on '"
            << options_.subject_prefix << "'";
        return rows;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The market feed read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The market feed read failed for an unnamed reason";
        return transport_failure();
    }
}

result<std::vector<watchable_feed>>
session_client::list_watchable_feeds() const {
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a watchable feed read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a watchable feed read needs a signed-in session");
    }

    using ores::marketdata::messaging::list_watchable_feeds_request;
    using ores::marketdata::messaging::list_watchable_feeds_response;

    try {
        list_watchable_feeds_request request{};
        request.for_display = true;
        const auto answer =
            ores::nats::service::authenticated_request_and_decode<
                list_watchable_feeds_response>(client(),
                list_watchable_feeds_request::nats_subject, request,
                options_.request_timeout);
        if (!answer) {
            return fail(session_errc::protocol_error,
                std::format("the watchable feed answer could not be decoded: {}",
                    answer.error().what()));
        }
        if (answer->result.outcome != ores::utility::domain::outcome::ok) {
            return fail(session_errc::read_refused,
                answer->result.message.empty()
                    ? std::string("the deployment refused the watchable feeds")
                    : answer->result.message);
        }
        std::vector<watchable_feed> feeds;
        feeds.reserve(answer->feeds.size());
        for (const auto& feed : answer->feeds) {
            feeds.push_back(watchable_feed{
                .provider_code = feed.provider_code,
                .feed_id = feed.feed_id,
                .precedence = feed.precedence});
        }
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "The party may watch " << feeds.size() << " feeds on '"
            << options_.subject_prefix << "'";
        return feeds;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The watchable feed read failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The watchable feed read failed for an unnamed reason";
        return transport_failure();
    }
}

namespace {

/**
 * @brief The typed identity the service lists for one series.
 *
 * Asks for every series identity the session can see and picks the entry whose
 * key is @p series_id. A series the list does not carry cannot be read for
 * ticks by identity, and the failure says so, naming a truncated list as a
 * possible reason.
 */
[[nodiscard]] result<ores::marketdata::messaging::resolve_series_identity_request>
series_identity(ores::nats::service::nats_client& nats,
    std::string_view series_id, std::chrono::milliseconds timeout) {
    using ores::marketdata::messaging::list_series_identities_request;
    using ores::marketdata::messaging::list_series_identities_response;

    const auto reply = ores::nats::service::authenticated_request_and_decode<
        list_series_identities_response>(nats,
        list_series_identities_request::nats_subject,
        list_series_identities_request{}, timeout);
    if (!reply) {
        return fail(session_errc::protocol_error,
            std::format("the series identities could not be decoded: {}",
                reply.error().what()));
    }
    if (!reply->success) {
        return fail(session_errc::read_refused,
            reply->message.empty()
                ? std::string{"the series identities were refused"}
                : reply->message);
    }
    for (const auto& listed : reply->series) {
        if (listed.series_id == series_id)
            return listed.series_identity;
    }
    return fail(session_errc::read_refused,
        std::format("series '{}' is not among the {} identities the service "
                    "lists{}", series_id, reply->series.size(),
            reply->truncated ? " (the list was truncated)" : ""));
}

}

result<market_series_read>
session_client::market_series_ticks(std::string_view series_id,
    std::int64_t from_ns, std::int64_t to_ns,
    const hedgr::model::domain::market_series_identity& identity,
    std::chrono::milliseconds requested_timeout) const {
    /*
     * A chart's read is bounded by the caller's timeout and not by the
     * session's, because a service that is not answering must not hold the
     * session's connection for the whole request timeout. Zero means the
     * session's own, which is what a read of the tail asks for.
     */
    const auto request_timeout = requested_timeout.count() > 0
        ? requested_timeout
        : options_.request_timeout;
    if (!is_connected()) {
        return fail(session_errc::closed,
            "a tick read needs an open connection to the instance");
    }
    if (!is_authenticated()) {
        return fail(session_errc::not_authenticated,
            "a tick read needs a signed-in session");
    }

    using ores::marketdata::messaging::get_series_ticks_request;
    using ores::marketdata::messaging::get_series_ticks_response;

    const auto instant = [](std::int64_t ns) {
        return std::chrono::system_clock::time_point{
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::nanoseconds(ns))};
    };
    get_series_ticks_request request;
    request.from_instant = instant(from_ns);
    if (to_ns != 0)
        request.to_instant = instant(to_ns);

    try {
        /*
         * The call names a series by its typed identity, not by its key. The
         * catalogue parsed that identity from the series URI when it arrived,
         * so it is used directly. A series whose catalogue row predates that
         * parse falls back to the list the service publishes.
         */
        ores::marketdata::messaging::resolve_series_identity_request
            request_identity;
        if (!identity.empty()) {
            request_identity.asset = identity.asset;
            request_identity.scope = identity.scope;
            request_identity.instrument_type = identity.instrument_type;
            request_identity.quote_type = identity.quote_type;
            request_identity.party_id = identity.party_id;
            request_identity.provider_code = identity.provider_code;
            request_identity.fields.reserve(identity.fields.size());
            for (const auto& field : identity.fields) {
                request_identity.fields.push_back(
                    {.name = field.name, .text = field.text});
            }
        } else {
            auto listed =
                series_identity(client(), series_id, request_timeout);
            if (!listed)
                return std::unexpected(std::move(listed.error()));
            request_identity = std::move(*listed);
        }
        request.series_identity = std::move(request_identity);
        const auto& named = request.series_identity;
        ORES_LOG_SEV(lg(), ores::logging::info)
            << "Tick read of series '" << series_id << "' names identity "
            << "asset '" << named.asset << "' scope '"
            << named.scope << "' instrument '"
            << named.instrument_type << "' quote '"
            << named.quote_type << "' party '"
            << named.party_id << "' provider '"
            << named.provider_code << "' with "
            << named.fields.size() << " fields ("
            << (identity.empty() ? "listed" : "from the catalogue")
            << "; from_ns " << from_ns << ", to_ns " << to_ns << ")";

        const auto reply = ores::nats::service::authenticated_request_and_decode<
            get_series_ticks_response>(client(),
            get_series_ticks_request::nats_subject, request, request_timeout);
        if (!reply) {
            ORES_LOG_SEV(lg(), ores::logging::warn)
                << "The tick answer for series '" << series_id
                << "' could not be decoded (from_ns " << from_ns << ", to_ns "
                << to_ns << "): " << reply.error().what();
            return fail(session_errc::protocol_error,
                std::format("the tick answer could not be decoded: {}",
                    reply.error().what()));
        }
        auto read = series_read_from_ticks(*reply);
        if (!read) {
            ORES_LOG_SEV(lg(), ores::logging::warn)
                << "The tick read of series '" << series_id << "' (from_ns "
                << from_ns << ", to_ns " << to_ns << ") failed: "
                << read.error().message;
            return read;
        }
        if (read->coordinates > 1) {
            ORES_LOG_SEV(lg(), ores::logging::info)
                << "Series '" << series_id << "' has " << read->coordinates
                << " coordinates; plotting the first, '" << read->coordinate
                << "'";
        }
        ORES_LOG_SEV(lg(), ores::logging::debug)
            << "Read " << read->ticks << " ticks, " << read->points.size()
            << " of '" << read->coordinate << "', for series '" << series_id
            << "'";
        return read;
    } catch (const std::exception& e) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The tick read for series '" << series_id
            << "' failed: " << e.what();
        return transport_failure(e);
    } catch (...) {
        ORES_LOG_SEV(lg(), ores::logging::warn)
            << "The tick read for series '" << series_id
            << "' failed for an unnamed reason";
        return transport_failure();
    }
}

namespace {

[[nodiscard]] std::int64_t clock_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

}

result<market_series_read>
session_client::market_series_points(std::string_view series_id,
    const hedgr::model::domain::market_series_identity& identity,
    std::chrono::milliseconds timeout) const {
    const tick_fetch fetch
        = [this, series_id, &identity, timeout](const tick_span& span) {
              return market_series_ticks(series_id, span.from_ns, span.to_ns,
                  identity, timeout);
          };
    return read_first_load(fetch, clock_now_ns());
}

result<market_series_read>
session_client::market_series_history(std::string_view series_id,
    std::int64_t from_ns, std::int64_t to_ns,
    const hedgr::model::domain::market_series_identity& identity,
    std::chrono::milliseconds timeout) const {
    const tick_fetch fetch
        = [this, series_id, &identity, timeout](const tick_span& span) {
              return market_series_ticks(series_id, span.from_ns, span.to_ns,
                  identity, timeout);
          };
    return read_tick_span(fetch, tick_span{from_ns, to_ns}, to_ns, 1);
}

std::string session_client::subject(std::string_view suffix) const {
    return make_subject(options_, suffix);
}

const session_account& session_client::account() const noexcept {
    return account_;
}

const session_options& session_client::options() const noexcept {
    return options_;
}

}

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
 * There is deliberately no test here that talks to a live NATS server. These
 * tests must pass on a machine with no broker, no certificates and no IAM
 * service, because that is the machine a developer runs them on and a green
 * suite that quietly depends on a daemon is worse than no suite. What is
 * testable without a server is the part that is worth pinning down anyway: the
 * subject arithmetic, the TLS switch, the state a fresh session reports, the
 * sentence a person reads when a certificate cannot be opened, and the
 * translation of a transport failure into the sentence a person reads.
 * The round trips themselves are covered by the running application against a
 * real deployment.
 */

#include "hedgr.session/market/tick_stream.hpp"
#include "hedgr.session/transport/session_client.hpp"
#include "hedgr.session/transport/session_error.hpp"
#include "hedgr.session/transport/session_options.hpp"
#include <catch2/catch_all.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <string_view>
#include "ores.nats/service/nats_connect_error.hpp"
#include "ores.nats/service/session_expired_error.hpp"
#include "ores.iam.api/messaging/tenant_protocol.hpp"
#include "ores.marketdata.api/messaging/operations_protocol.hpp"
#include "ores.marketdata.api/messaging/fx_forward_operation_protocol.hpp"
#include "ores.marketdata.api/messaging/fx_vol_surface_operation_protocol.hpp"
#include "ores.nats/domain/wire_codec.hpp"
#include "ores.nats/domain/wire_format.hpp"

using hedgr::session::transport::make_subject;
using hedgr::session::transport::session_client;
using hedgr::session::transport::session_errc;
using hedgr::session::transport::session_options;
using hedgr::session::transport::translate_connect_error;

namespace {

/**
 * @brief Options for one instance, so each test states only what it is about.
 */
[[nodiscard]] session_options options_for(const std::string& prefix) {
    return session_options{
        .nats_url = "nats://localhost:20405",
        .subject_prefix = prefix};
}

/**
 * @brief A file that exists for the length of one case and then removes itself.
 *
 * The TLS check only asks whether a path can be opened, so a test that needs a
 * readable CA needs a real file and nothing in it. The name carries a per-run
 * token, so a file left behind by a killed run can never be picked up by the
 * next one.
 */
class scratch_file final {
public:
    scratch_file(std::string name, std::string_view contents)
        : path_(std::filesystem::temp_directory_path() /
              std::format("hedgr.session.{}.{}", unique_token(), name)) {
        std::ofstream file(path_);
        file << contents;
    }

    ~scratch_file() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    scratch_file(const scratch_file&) = delete;
    scratch_file& operator=(const scratch_file&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    static std::string unique_token() {
        std::random_device source;
        return std::format("{:08x}", source());
    }

    std::filesystem::path path_;
};

}

TEST_CASE("a subject is the instance prefix joined to the suffix", "[transport]") {
    const auto options = options_for("ores.dev.brave_hopper");

    REQUIRE(make_subject(options, "iam.v1.ops.login") ==
        "ores.dev.brave_hopper.iam.v1.ops.login");
}

TEST_CASE("a prefix that already ends in a dot is not doubled", "[transport]") {
    const auto options = options_for("ores.dev.brave_hopper.");

    REQUIRE(make_subject(options, "iam.v1.ops.login") ==
        "ores.dev.brave_hopper.iam.v1.ops.login");
}

TEST_CASE("an instance with no prefix leaves the suffix alone", "[transport]") {
    const auto options = options_for("");

    REQUIRE(make_subject(options, "iam.v1.ops.login") == "iam.v1.ops.login");
}

TEST_CASE("TLS is off until a CA to trust is given", "[transport]") {
    const auto plain = options_for("ores.dev.brave_hopper");
    REQUIRE_FALSE(plain.uses_tls());

    auto secure = plain;
    secure.tls_ca = "build/keys/nats/ca.crt";
    secure.tls_cert = "build/keys/nats/ores.shell.crt";
    secure.tls_key = "build/keys/nats/ores.shell.key";
    REQUIRE(secure.uses_tls());

    /* A cert and key without a CA would connect in the clear, so they do not
     * turn TLS on by themselves. */
    auto half = plain;
    half.tls_cert = "build/keys/nats/ores.shell.crt";
    half.tls_key = "build/keys/nats/ores.shell.key";
    REQUIRE_FALSE(half.uses_tls());
}

TEST_CASE("a session that was never connected reports itself so", "[transport]") {
    const session_client session(options_for("ores.dev.brave_hopper"));

    REQUIRE_FALSE(session.is_connected());
    REQUIRE_FALSE(session.is_authenticated());
    REQUIRE(session.account().token.empty());
    REQUIRE(session.options().subject_prefix == "ores.dev.brave_hopper");
}

TEST_CASE("a request on an unconnected session fails instead of throwing",
    "[transport]") {
    const session_client session(options_for("ores.dev.brave_hopper"));

    const auto reply = session.authenticated_request("iam.v1.ops.logout", "{}");

    REQUIRE_FALSE(reply.has_value());
    REQUIRE_FALSE(reply.error().message.empty());
}

TEST_CASE("disconnecting a session that was never connected is safe",
    "[transport]") {
    session_client session(options_for("ores.dev.brave_hopper"));

    session.disconnect();
    session.disconnect();

    REQUIRE_FALSE(session.is_connected());
    REQUIRE_FALSE(session.is_authenticated());
}

TEST_CASE("a broken service behind the broker reads as the instance being down",
    "[transport]") {
    const ores::nats::service::nats_connect_error refused(
        ores::nats::service::nats_error_kind::services_unavailable,
        "NATS request failed: no service is handling subject "
        "'ores.dev.brave_hopper.iam.v1.ops.login'");

    const auto error = translate_connect_error(refused);

    REQUIRE(error.code == session_errc::services_unavailable);
    REQUIRE(error.message ==
        "the instance is not responding; contact your system administrator");
    REQUIRE(error.detail == refused.what());
}

TEST_CASE("a certificate that cannot be opened is named in the failure",
    "[transport]") {
    /*
     * A mistyped path and an unreachable broker both end as a connect that
     * never opened, and the two need different fixes. The failure therefore
     * names the file, and it is produced without a broker on the machine
     * because the file is read before the client is handed it.
     */
    const std::string missing = "/nonexistent/hedgr-tls/ca.crt";

    auto secured = options_for("ores.dev.brave_hopper");
    secured.tls_ca = missing;

    session_client session(secured);
    const auto connected = session.connect();

    REQUIRE_FALSE(connected.has_value());
    REQUIRE(connected.error().code == session_errc::tls_failed);
    REQUIRE(connected.error().message.contains(missing));
    REQUIRE_FALSE(session.is_connected());
}

TEST_CASE("a client key that cannot be opened is named in the failure",
    "[transport]") {
    /*
     * The three files are checked in turn, so the key is only reached when the
     * CA it sits beside is readable. A trust anchor that exists and names no
     * certificate is enough for that: nothing here completes a handshake.
     */
    const scratch_file present("ca.crt", "not a real certificate\n");
    const std::string missing = "/nonexistent/hedgr-tls/client.key";

    auto secured = options_for("ores.dev.brave_hopper");
    secured.tls_ca = present.path().string();
    secured.tls_key = missing;

    session_client session(secured);
    const auto connected = session.connect();

    REQUIRE_FALSE(connected.has_value());
    REQUIRE(connected.error().message.contains(missing));
    REQUIRE(connected.error().message.contains("key"));
}

TEST_CASE("an unreachable broker reads as the instance being unreachable",
    "[transport]") {
    const ores::nats::service::nats_connect_error refused(
        ores::nats::service::nats_error_kind::server_unreachable,
        "NATS connect failed: No servers available");

    const auto error = translate_connect_error(refused);

    REQUIRE(error.code == session_errc::unreachable);
    REQUIRE(error.detail == "NATS connect failed: No servers available");
}

TEST_CASE("an expired session is named as a session expiry", "[transport]") {
    const ores::nats::service::session_expired_error expired(
        "Session has expired. Please log in again.");

    const auto error = translate_connect_error(expired);

    REQUIRE(error.code == session_errc::session_expired);
    REQUIRE(error.message == "the session has expired; sign in again");
    REQUIRE(error.detail == "Session has expired. Please log in again.");
}

TEST_CASE("a failure the transport cannot name is a protocol error",
    "[transport]") {
    const std::runtime_error other("NATS publish failed: Connection closed");

    const auto error = translate_connect_error(other);

    REQUIRE(error.code == session_errc::protocol_error);
    REQUIRE(error.detail == "NATS publish failed: Connection closed");
}

TEST_CASE("a failure says what it means and why, and drops neither",
    "[transport][errors]") {
    using hedgr::session::transport::describe;
    using hedgr::session::transport::make_error;

    /*
     * The deployment's own sentence is the one an operator acts on, and the
     * code's sentence is what a person reads when there is no other. A worker
     * that reported one and dropped the other turned "No surface of EURUSD_SSVI
     * is published at or before this instant" into "the deployment refused the
     * read", which is what this test exists to prevent.
     */
    const auto refused = make_error(session_errc::read_refused,
        "No surface of EURUSD_SSVI is published at or before this instant.");
    CHECK(describe(refused)
        == "the deployment refused the read: No surface of EURUSD_SSVI is "
           "published at or before this instant.");

    /* A code with no cause worth adding is its own sentence. */
    const auto bare = make_error(session_errc::timeout, "");
    CHECK(describe(bare) == "the instance did not answer in time");

    /* A cause that repeats the sentence is not said twice. */
    auto echo = make_error(session_errc::read_refused, "");
    echo.detail = echo.message;
    CHECK(describe(echo) == echo.message);
}

/**
 * @brief What a real deployment hands a chart and a flag, printed as it is.
 *
 * Hidden (`[.]`) and diagnostic on purpose: it asserts only that the reads
 * answered, and prints the shape of what came back, so a chart that draws a
 * sliver and a header with no flags can be told apart from a read that failed.
 * Run it by name, with the deployment's own values:
 *
 *     HEDGR_LIVE_URL=nats://localhost:20405 ... hedgr.session.tests "[.live-shape]"
 */
TEST_CASE("live shape: what a deployment says about a chart and its flags",
    "[.live-shape]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    std::printf("party=%s tenant=%s\n", signed_in->party_id.c_str(),
        signed_in->tenant_id.c_str());
    /* What a party picker at sign-in would offer, and what it starts on. */
    std::printf("parties=%zu\n", signed_in->parties.size());
    for (const auto& party : signed_in->parties)
        std::printf("  party %s name='%s'%s\n", party.id.c_str(),
            party.name.c_str(),
            party.id == signed_in->party_id ? " (acting)" : "");

    const auto series = session.market_series(5);
    if (!series) {
        std::printf("catalogue failed: %s (%s)\n",
            series.error().message.c_str(), series.error().detail.c_str());
    } else {
        std::printf("catalogue: %zu rows\n", series->size());
        for (const auto& row : *series)
            std::printf("  series %s label=%s asset=%s\n", row.id.c_str(),
                row.label.c_str(), row.asset_class.c_str());
    }

    if (series && !series->empty()) {
        const auto& first = series->front();
        std::printf("first series uri=%s party=%s provider=%s\n",
            first.oresmd_uri.c_str(), first.party_id.c_str(),
            first.provider_code.c_str());
        std::printf("  identity asset=%s scope=%s instrument=%s quote=%s "
                    "fields=%zu empty=%d\n",
            first.identity.asset.c_str(), first.identity.scope.c_str(),
            first.identity.instrument_type.c_str(),
            first.identity.quote_type.c_str(), first.identity.fields.size(),
            first.identity.empty() ? 1 : 0);
        for (const auto& field : first.identity.fields)
            std::printf("  field %s=%s\n", field.name.c_str(),
                field.text.c_str());

        const auto read = session.market_series_points(first.id);
        /*
         * The identity the catalogue carries names the party that owns the
         * series. The tick service scopes its reads by the session's own party,
         * so the two are tried apart as well as together: which of them the
         * service matches on is the question a refusal leaves open.
         */
        {
            auto no_party = first.identity;
            no_party.party_id.clear();
            const auto anon = session.market_series_points(first.id, no_party);
            std::printf("points with no party: %s\n",
                anon ? std::format("{} points", anon->points.size()).c_str()
                     : anon.error().message.c_str());

            auto session_party = first.identity;
            session_party.party_id = signed_in->party_id;
            const auto scoped =
                session.market_series_points(first.id, session_party);
            std::printf("points as the session's party: %s\n",
                scoped
                    ? std::format("{} points", scoped->points.size()).c_str()
                    : scoped.error().message.c_str());
        }
        if (!read) {
            std::printf("points failed: %s (%s)\n",
                read.error().message.c_str(), read.error().detail.c_str());
        } else {
            std::printf("points: %zu of %zu ticks, coordinates=%zu, "
                        "truncated=%d shortened=%d from=%lld to=%lld\n",
                read->points.size(), read->ticks, read->coordinates,
                read->truncated ? 1 : 0, read->shortened ? 1 : 0,
                static_cast<long long>(read->from_ns),
                static_cast<long long>(read->to_ns));
            if (!read->points.empty()) {
                const auto& oldest = read->points.front();
                const auto& newest = read->points.back();
                std::printf("  oldest=%lld value=%f newest=%lld value=%f\n",
                    static_cast<long long>(oldest.at_ns), oldest.value,
                    static_cast<long long>(newest.at_ns), newest.value);
                std::size_t zero = 0;
                std::size_t backwards = 0;
                for (std::size_t i = 1; i < read->points.size(); ++i) {
                    if (read->points[i].at_ns == 0)
                        ++zero;
                    if (read->points[i].at_ns < read->points[i - 1].at_ns)
                        ++backwards;
                }
                if (read->points.front().at_ns == 0)
                    ++zero;
                std::printf("  points at epoch zero=%zu out of order=%zu\n",
                    zero, backwards);
            }
        }
    }

    const auto images = session.currency_images();
    if (!images) {
        std::printf("currency images failed: %s (%s)\n",
            images.error().message.c_str(), images.error().detail.c_str());
    } else {
        std::printf("currency images: %zu\n", images->size());
        for (const auto& image : *images)
            std::printf("  currency=%s image=%s\n", image.currency.c_str(),
                image.image_id.c_str());
        for (std::size_t i = 0; i < images->size() && i < 4; ++i) {
            const auto& image = (*images)[i];
            const auto content = session.image_by_id(image.image_id);
            if (!content) {
                std::printf("  image %s failed: %s (%s)\n",
                    image.image_id.c_str(), content.error().message.c_str(),
                    content.error().detail.c_str());
                continue;
            }
            const auto text = std::string_view{
                reinterpret_cast<const char*>(content->data.data()),
                content->data.size()};
            std::printf("  %s %s %zu bytes closed=%d tail-hex",
                image.currency.c_str(), content->mime_type.c_str(),
                content->data.size(),
                text.ends_with("</svg>\n") ? 1 : 0);
            const auto first = content->data.size() > 12
                ? content->data.size() - 12 : content->data.size();
            for (std::size_t at = first; at < content->data.size(); ++at)
                std::printf(" %02x", static_cast<unsigned>(content->data[at]));
            std::printf("\n");
        }
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief The live check the plan cannot make from a short probe: a refresh.
 *
 * The actor arms its refresh at four fifths of the token's lifetime, so the
 * check that the *refresh itself* works needs either half an hour of waiting or
 * a call made the moment the sign-in lands. This is the second: the instance
 * issues a replacement whenever it is asked, so asking at once is the same code
 * path as asking at 1440 s, and it takes nine seconds rather than twenty-four
 * minutes.
 *
 * Hidden (`[.]`) for the same reason the runtime's probes are: it needs a
 * deployment, mTLS material and a credential. Run it by name:
 *
 *     HEDGR_LIVE_URL=nats://localhost:20005 \
 *     HEDGR_LIVE_PREFIX=ores.dev.prime_origin \
 *     HEDGR_LIVE_CA=<checkout>/build/keys/nats/ca.crt \
 *     HEDGR_LIVE_CERT=<checkout>/build/keys/nats/ores.shell.crt \
 *     HEDGR_LIVE_KEY=<checkout>/build/keys/nats/ores.shell.key \
 *     HEDGR_LIVE_PRINCIPAL=super_admin \
 *     HEDGR_LIVE_PASSWORD=... \
 *     hedgr.session.tests "[.live-refresh-now]"
 */
TEST_CASE("live refresh: a signed-in session renews its token at once",
    "[.live-refresh-now]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    if (!signed_in)
        std::printf("sign-in failed: %s [%s] (%s)\n",
            signed_in.error().message.c_str(),
            std::string{hedgr::session::transport::to_string(
                signed_in.error().code)}.c_str(),
            signed_in.error().detail.c_str());
    REQUIRE(signed_in.has_value());
    std::printf("signed in as '%s' with a token of %d s\n",
        signed_in->principal.c_str(), signed_in->access_lifetime_s);

    const auto refreshed = session.refresh();
    if (!refreshed)
        std::printf("refresh failed: %s [%s] (%s)\n",
            refreshed.error().message.c_str(),
            std::string{hedgr::session::transport::to_string(
                refreshed.error().code)}.c_str(),
            refreshed.error().detail.c_str());
    std::printf("refresh lifetime=%d\n", refreshed ? *refreshed : -1);
    std::fflush(stdout);

    CHECK(refreshed.has_value());
    session.disconnect();
}

/**
 * @brief Whether history reads the same for every provider of a series.
 *
 * Every FX spot is catalogued twice, once by the reference provider and once by
 * a data vendor, and only the vendor ticks. This reads a few series through the
 * catalogue's own identity, then the same identity with the provider dropped,
 * so the pair of answers says whether the provider is what makes a read name
 * one series instead of four.
 *
 * Hidden, with the live environment:
 *
 *     ... HEDGR_LIVE_* ... hedgr.session.tests "[.live-providers]"
 */
TEST_CASE("live providers: history names one series per provider",
    "[.live-providers]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    /*
     * A deployment that has just been reseeded answers the catalogue slowly
     * enough to time out the default, so this probe waits like an operator
     * would rather than declaring the read broken.
     */
    options.request_timeout = std::chrono::seconds{120};

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    /*
     * A handful is enough and all the deployment answers in time: the whole
     * catalogue is nearly five hundred rows and a single read of two hundred
     * times out. What the check needs is one row per provider, not every row.
     */
    const auto catalogue = session.market_series(6);
    if (!catalogue)
        std::printf("catalogue failed: %s (%s)\n",
            catalogue.error().message.c_str(),
            catalogue.error().detail.c_str());
    REQUIRE(catalogue.has_value());

    for (const auto& row : *catalogue) {
        std::printf("%s provider='%s' asset=%s\n", row.label.c_str(),
            row.provider_code.c_str(), row.asset_class.c_str());
        auto identity = row.identity;
        identity.party_id = signed_in->party_id;
        const auto named = session.market_series_points(row.id, identity);
        std::printf("  as catalogued -> %s\n",
            named ? std::format("{} points", named->points.size()).c_str()
                  : std::format("{} ({})", named.error().message,
                        named.error().detail).c_str());

        auto unspecified = identity;
        unspecified.provider_code.clear();
        const auto loose = session.market_series_points(row.id, unspecified);
        std::printf("  provider dropped -> %s\n",
            loose ? std::format("{} points", loose->points.size()).c_str()
                  : std::format("{} ({})", loose.error().message,
                        loose.error().detail).c_str());
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief What a curve whose ladder lives in its observations reads as.
 *
 * An interest-rate series can carry its whole ladder as observations of one
 * series, each naming its term. That is the source the term structure window
 * uses for such a series, because a tick reply names the coordinate rather than
 * the term and would answer with the index tenor alone. This asks for the
 * observations of every IR series the catalogue lists and prints the terms each
 * one names.
 *
 * Hidden, with the live environment:
 *
 *     ... HEDGR_LIVE_* ... hedgr.session.tests "[.live-ir-ladder]"
 */
TEST_CASE("live IR: the terms a curve's observations name",
    "[.live-ir-ladder]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    const auto series = session.market_series(500);
    REQUIRE(series.has_value());
    std::size_t seen = 0;
    for (const auto& row : *series) {
        if (row.asset_class.empty() || row.asset_class != "IR")
            continue;
        /*
         * The same series through both reads that could carry a ladder: the
         * observations, whose coordinates name the term, and the evolution,
         * whose shape declares its axes. Printing both is how the choice is
         * made from what the deployment states rather than from a guess.
         */
        const auto evolution = session.market_series_evolution(row.id,
            row.identity, 0, 0);
        if (!evolution) {
            std::printf("'%s' evolution failed: %s\n", row.label.c_str(),
                evolution.error().message.c_str());
            continue;
        }
        std::printf("'%s' evolution: fields ", row.label.c_str());
        for (const auto& field : evolution->fields)
            std::printf("'%s' ", field.c_str());
        std::printf("%zu nodes, %zu instants\n", evolution->nodes.size(),
            evolution->instants.size());
        for (std::size_t i = 0;
            i < evolution->nodes.size() && i < 12; ++i) {
            std::printf("  node:");
            for (const auto& label : evolution->nodes[i])
                std::printf(" %s", label.c_str());
            if (!evolution->instants.empty()
                && i < evolution->instants.back().values.size())
                std::printf(" = %.6f", evolution->instants.back().values[i]);
            std::printf("\n");
        }
        if (++seen == 3)
            break;
    }
    std::printf("read %zu IR series\n", seen);
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief What a deployment publishes as curves, printed as it is.
 *
 * A curve is an object the deployment calibrates and publishes, not a set of
 * series a client assembles, so this asks for the party's published curves and
 * then for one curve's instants, and prints what came back: the name, the
 * instant, how many pillars, and the first few pillars with their values.
 *
 * Hidden, with the live environment:
 *
 *     ... HEDGR_LIVE_* ... hedgr.session.tests "[.live-curves]"
 */
TEST_CASE("live curves: what a deployment publishes for a party",
    "[.live-curves]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    std::printf("party=%s\n", signed_in->party_id.c_str());

    const auto sets = session.published_curves(20);
    if (!sets) {
        std::printf("published curves failed: %s (%s)\n",
            sets.error().message.c_str(), sets.error().detail.c_str());
        std::fflush(stdout);
        return;
    }
    std::printf("published curves: %zu\n", sets->size());
    for (std::size_t i = 0; i < sets->size() && i < 5; ++i) {
        const auto& set = (*sets)[i];
        std::printf("  curve='%s' series='%s' points=%u\n",
            set.label.c_str(), set.series_id.c_str(), set.points);
    }

    const hedgr::model::domain::published_curve* with_points = nullptr;
    for (const auto& set : *sets)
        if (!set.series_id.empty()) {
            with_points = &set;
            break;
        }
    if (with_points == nullptr) {
        std::printf("no curve names a series\n");
        std::fflush(stdout);
        return;
    }

    const auto instants =
        session.published_curve_sets(with_points->series_id, 5);
    if (!instants) {
        std::printf("curve sets failed: %s (%s)\n",
            instants.error().message.c_str(),
            instants.error().detail.c_str());
        std::fflush(stdout);
        return;
    }
    std::printf("curve sets for '%s': %zu\n", with_points->label.c_str(),
        instants->size());
    for (const auto& set : *instants) {
        std::printf("  as_of=%lld state='%s' points=%zu\n",
            static_cast<long long>(set.as_of_ns), set.state_code.c_str(),
            set.points.size());
        for (std::size_t i = 0; i < set.points.size() && i < 5; ++i)
            std::printf("    pillar='%s' value='%s' kind='%s'\n",
                set.points[i].pillar.c_str(),
                set.points[i].numeric
                    ? std::format("{}", set.points[i].value).c_str()
                    : "(not a number)",
                set.points[i].value_kind.c_str());
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief What a deployment publishes as FX volatility surfaces, printed as it is.
 *
 * A surface is calibrated from a blueprint and published as a grid: expiries on
 * one axis, strikes on the other, one volatility per cell. Nothing on the desk
 * draws it yet, so this asks what the deployment holds and prints the shape it
 * answers with - the blueprint, its recipe's grid, and the published grid's
 * axes and values - before a window is built on it.
 *
 * Hidden, with the live environment:
 *
 *     ... HEDGR_LIVE_* ... hedgr.session.tests "[.live-surfaces]"
 */
TEST_CASE("live surfaces: what a deployment publishes as a vol surface",
    "[.live-surfaces]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    std::printf("party=%s\n", signed_in->party_id.c_str());

    const auto blueprints = session.fx_vol_surface_blueprints(50);
    if (!blueprints) {
        std::printf("surface blueprints failed: %s (%s)\n",
            blueprints.error().message.c_str(),
            blueprints.error().detail.c_str());
        std::fflush(stdout);
        session.disconnect();
        return;
    }
    std::printf("surface blueprints: %zu\n", blueprints->size());
    for (const auto& blueprint : *blueprints) {
        std::printf("  '%s' id=%s pair=%s/%s model='%s'\n",
            blueprint.name.c_str(), blueprint.id.c_str(),
            blueprint.base_currency.c_str(),
            blueprint.quote_currency.c_str(), blueprint.smile_model.c_str());
        std::printf("    grid expiries='%s' strikes='%s'\n",
            blueprint.expiries.c_str(), blueprint.strikes.c_str());
    }
    if (blueprints->empty()) {
        std::fflush(stdout);
        session.disconnect();
        return;
    }

    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const auto& first = blueprints->front();
    /*
     * Three instants, because a surface that is "not published" at the clock
     * may still exist: a publish stamped in the future - by a skewed seed clock
     * or a synthetic feed - is invisible to a read at now, and telling that
     * apart from a deployment that never published is the difference between a
     * seeding gap and a client asking the wrong question.
     */
    const auto ten_years_ns = 10LL * 365 * 24 * 60 * 60 * 1'000'000'000;
    for (const auto& [label, at] : std::vector<std::pair<std::string,
             std::int64_t>>{{"now", now_ns},
             {"ten years ago", now_ns - ten_years_ns},
             {"ten years ahead", now_ns + ten_years_ns}}) {
        const auto any = session.published_fx_vol_surface(first.id, at);
        if (!any) {
            std::printf("  at %s: %s (%s)\n", label.c_str(),
                any.error().message.c_str(), any.error().detail.c_str());
            continue;
        }
        std::printf("  at %s: as_of=%lld %zu x %zu\n", label.c_str(),
            static_cast<long long>(any->as_of_ns), any->expiries.size(),
            any->strikes.size());
    }
    std::fflush(stdout);
    const auto surface = session.published_fx_vol_surface(first.id, now_ns);
    if (!surface) {
        std::printf("published surface of '%s' failed: %s (%s)\n",
            first.name.c_str(), surface.error().message.c_str(),
            surface.error().detail.c_str());
        std::fflush(stdout);
        session.disconnect();
        return;
    }
    std::printf("surface of '%s' as_of=%lld publish=%s: %zu expiries x %zu "
                "strikes = %zu values\n",
        surface->name.c_str(), static_cast<long long>(surface->as_of_ns),
        surface->publish_id.c_str(), surface->expiries.size(),
        surface->strikes.size(), surface->values.size());
    for (const auto& expiry : surface->expiries)
        std::printf("  expiry='%s'\n", expiry.c_str());
    for (const auto& strike : surface->strikes)
        std::printf("  strike='%s'\n", strike.c_str());
    const auto strikes = surface->strikes.size();
    for (std::size_t row = 0; row < surface->expiries.size(); ++row) {
        std::printf("  %s:", surface->expiries[row].c_str());
        for (std::size_t column = 0;
            column < strikes && row * strikes + column < surface->values.size();
            ++column)
            std::printf(" %.6f", surface->values[row * strikes + column]);
        std::printf("\n");
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief Which of the two party calls a multi-party login accepts first.
 *
 * IAM documents `select_party` as the login flow's single-use exchange and
 * `switch_party` as the call a running session makes. A login that may act as
 * several parties signs in with a token only `select_party` may present, so
 * which one works first is the difference between a party combo that sticks and
 * one that snaps back.
 *
 *     HEDGR_LIVE_URL=nats://localhost:20405 ... hedgr.session.tests "[.live-party]"
 */
TEST_CASE("live party: which party call a fresh login accepts",
    "[.live-party]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    namespace transport = hedgr::session::transport;
    const auto other = [](const transport::session_account& account) {
        for (const auto& party : account.parties)
            if (party.id != account.party_id)
                return party;
        return transport::party_choice{};
    };

    for (const bool select_first : {true, false}) {
        session_client session(options);
        REQUIRE(session.connect());
        const auto signed_in = session.authenticate(principal, password);
        REQUIRE(signed_in.has_value());
        const auto target = other(*signed_in);
        if (target.id.empty()) {
            std::printf("login holds one party; nothing to switch\n");
            session.disconnect();
            continue;
        }
        std::printf("login party='%s', trying %s -> '%s'\n",
            signed_in->party_name.c_str(),
            select_first ? "select_party" : "switch_party", target.name.c_str());
        const auto answer = select_first ? session.select_party(target.id)
                                         : session.switch_party(target.id);
        if (answer)
            std::printf("  %s accepted; now acting as '%s'\n",
                select_first ? "select_party" : "switch_party",
                session.account().party_name.c_str());
        else
            std::printf("  %s refused: %s (%s)\n",
                select_first ? "select_party" : "switch_party",
                answer.error().message.c_str(),
                to_string(answer.error().code).data());
        std::fflush(stdout);
        session.disconnect();
    }
}

/**
 * @brief What the instrument catalogue answers, and whether it filters where
 * the screens need it to.
 *
 * The catalogue is the foundation the market screens are built on: a row per
 * instrument rather than per series, with the server's kind, its axes in draw
 * order and a staleness verdict per source. This prints the shape of what comes
 * back and proves that the filter arguments are applied by the deployment rather
 * than by this client, because a screen that filtered locally would need a rule
 * of its own for what matches a search.
 *
 *     HEDGR_LIVE_URL=nats://localhost:20005 \
 *     HEDGR_LIVE_PREFIX=ores.dev.prime_origin \
 *     HEDGR_LIVE_CA=<checkout>/build/keys/nats/ca.crt \
 *     HEDGR_LIVE_CERT=<checkout>/build/keys/nats/ores.shell.crt \
 *     HEDGR_LIVE_KEY=<checkout>/build/keys/nats/ores.shell.key \
 *     HEDGR_LIVE_PRINCIPAL=super_admin \
 *     HEDGR_LIVE_PASSWORD=... \
 *     hedgr.session.tests "[.live-instruments]"
 */
TEST_CASE("live instruments: the catalogue a screen draws",
    "[.live-instruments]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    /* The catalogue reads many rows and derives each one's shape. */
    options.request_timeout = std::chrono::seconds{120};

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    const auto all = session.list_instruments();
    if (!all) {
        std::printf("instrument catalogue failed: %s (%s)\n",
            all.error().message.c_str(), all.error().detail.c_str());
        std::fflush(stdout);
        session.disconnect();
        return;
    }
    std::printf("catalogue: %zu instruments\n", all->size());

    std::map<std::string, std::size_t> by_kind;
    for (const auto& instrument : *all)
        ++by_kind[instrument.kind];
    for (const auto& [kind, count] : by_kind)
        std::printf("  kind='%s' count=%zu\n", kind.c_str(), count);

    /*
     * Which providers each kind actually comes from, with the provider's own
     * kind beside it. A screen that offered to hide reference definitions would
     * hide every instrument of a kind whose only source is one, so the
     * distribution decides whether that is a filter worth offering at all.
     */
    std::map<std::string, std::map<std::string, std::size_t>> by_source;
    for (const auto& instrument : *all)
        for (const auto& source : instrument.sources)
            ++by_source[instrument.kind][source.provider_code + " (" +
                source.provider_kind + ")"];
    for (const auto& [kind, sources] : by_source)
        for (const auto& [source, count] : sources)
            std::printf("  kind='%s' source='%s' count=%zu\n", kind.c_str(),
                source.c_str(), count);

    /* One of each kind, however much its axes hold. */
    std::set<std::string> shown;
    for (const auto& instrument : *all) {
        if (!shown.insert(instrument.kind).second)
            continue;
        std::printf("kind='%s' name='%s' type=%s quote=%s ccy=%s pair=%s/%s "
                    "fwd=%s stale=%d as_of=%lld\n",
            instrument.kind.c_str(), instrument.name.c_str(),
            instrument.instrument_type.c_str(), instrument.quote_type.c_str(),
            instrument.currency.c_str(), instrument.base_currency.c_str(),
            instrument.quote_currency.c_str(),
            instrument.forward_start.c_str(),
            instrument.stale ? 1 : 0,
            static_cast<long long>(instrument.as_of_ns));
        for (const auto& axis : instrument.axes) {
            std::printf("  axis '%s' holds %zu values:", axis.field.c_str(),
                axis.values.size());
            for (std::size_t i = 0; i < axis.values.size() && i < 12; ++i)
                std::printf(" %s", axis.values[i].c_str());
            std::printf("%s\n", axis.values.size() > 12 ? " ..." : "");
        }
        for (const auto& source : instrument.sources)
            std::printf("  source provider='%s' kind='%s' stale=%d age=%llds\n",
                source.provider_code.c_str(), source.provider_kind.c_str(),
                source.stale ? 1 : 0,
                static_cast<long long>(source.age_seconds));
    }

    /*
     * The deployment applies the filter, so the same query answers fewer rows
     * without this client having a matching rule of its own.
     */
    if (!all->empty()) {
        const auto& sample = all->front();
        const auto by_name = session.list_instruments(
            {.query = sample.name});
        std::printf("query='%s' -> %s\n", sample.name.c_str(),
            by_name ? std::format("{} instruments", by_name->size()).c_str()
                    : by_name.error().message.c_str());

        const auto curves = session.list_instruments({.kinds = {"curve"}});
        std::printf("kinds={curve} -> %s\n",
            curves ? std::format("{} instruments", curves->size()).c_str()
                   : curves.error().message.c_str());
        if (curves) {
            for (const auto& curve : *curves)
                std::printf("  curve '%s'\n", curve.name.c_str());
        }
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief What the deployment's rate ladder answers, and whether the numbers
 * rest on stated conventions.
 *
 * The Rates Ladder screen draws one row per maturity and one column per
 * provider, with the consensus the deployment derives beside them. This prints
 * the shape of what comes back - the conventions, the provider count, the rungs
 * and their dates - so the screen is built on measured data rather than on the
 * sketch in the design document.
 *
 *     HEDGR_LIVE_URL=nats://localhost:20005 \
 *     HEDGR_LIVE_PREFIX=ores.dev.prime_origin ... \
 *     hedgr.session.tests "[.live-ladder]"
 */
TEST_CASE("live ladder: what a currency's rate ladder answers",
    "[.live-ladder]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    /*
     * The currencies the catalogue groups, and the instrument types it holds.
     * Reading the ladder for each pair of them is what tells a person which
     * ladders the deployment actually quotes.
     */
    const auto instruments = session.list_instruments();
    REQUIRE(instruments.has_value());
    std::set<std::pair<std::string, std::string>> asked;
    for (const auto& instrument : *instruments) {
        const auto currency = instrument.base_currency.empty()
            ? instrument.currency : instrument.base_currency;
        if (!currency.empty() && !instrument.instrument_type.empty())
            asked.emplace(currency, instrument.instrument_type);
    }
    std::printf("ladder candidates: %zu currency/type pairs\n", asked.size());
    for (const auto& [currency, type] : asked) {
        const auto ladder = session.rate_ladder(currency, type, "", {}, 0);
        if (!ladder) {
            std::printf("%s %s -> %s\n", currency.c_str(), type.c_str(),
                ladder.error().message.c_str());
            continue;
        }
        std::printf("%s %s -> %zu rungs, %d providers, conventions '%s' / "
                    "'%s', as_of=%lld\n",
            ladder->currency.c_str(), ladder->instrument_type.c_str(),
            ladder->rungs.size(), ladder->provider_count,
            ladder->tenor_convention.c_str(),
            ladder->day_count_convention.c_str(),
            static_cast<long long>(ladder->as_of_ns));
        for (const auto& rung : ladder->rungs) {
            std::printf("  %-4s %s yf=%.4f consensus=%.6f (%s, %d) quotes:",
                rung.tenor.c_str(), rung.maturity.c_str(), rung.year_fraction,
                rung.consensus.value, rung.consensus.method.c_str(),
                rung.consensus.providers_used);
            for (const auto& quote : rung.quotes)
                std::printf(" %s=%.6f(%llds)", quote.provider_code.c_str(),
                    quote.value, static_cast<long long>(quote.age_seconds));
            std::printf("\n");
        }
        std::fflush(stdout);
    }
    session.disconnect();
}

/**
 * @brief The raw ticks behind one FX chart, as the deployment sends them.
 *
 * "The spot plot looks weird" is a question about values, and values are what
 * this prints for every source behind one pair: whether the read is refused, the
 * coordinate it settled on, how many points it carried, and the first few with
 * their instants. A source that reads is not always the one a screen opens.
 *
 *     HEDGR_LIVE_* hedgr.session.tests "[.live-fx-ticks]"
 */
TEST_CASE("live FX ticks: the values behind one pair's chart",
    "[.live-fx-ticks]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    REQUIRE(session.authenticate(principal, password).has_value());
    if (const auto* party = std::getenv("HEDGR_LIVE_PARTY"))
        REQUIRE(session.switch_party(party).has_value());
    std::printf("acting as party %s\n", session.account().party_id.c_str());

    const auto instruments = session.list_instruments();
    REQUIRE(instruments.has_value());
    for (const auto& instrument : *instruments) {
        if (instrument.kind != "pair" || instrument.name != "EUR/USD")
            continue;
        for (const auto& source : instrument.sources) {
            const auto read
                = session.market_series_points(source.series_id, {});
            std::printf("  %s/%s kind=%s as_of=%lld age=%llds stale=%d "
                        "series=%s -> ",
                instrument.name.c_str(), source.provider_code.c_str(),
                source.provider_kind.c_str(),
                static_cast<long long>(source.as_of_ns),
                static_cast<long long>(source.age_seconds),
                source.stale ? 1 : 0, source.series_id.c_str());
            if (!read) {
                std::printf("%s (%s)\n", read.error().message.c_str(),
                    read.error().detail.c_str());
                continue;
            }
            std::printf("coordinate='%s' of %zu, %zu points, %zu ticks\n",
                read->coordinate.c_str(), read->coordinates,
                read->points.size(), read->ticks);
            for (std::size_t i = 0; i < read->points.size() && i < 8; ++i)
                std::printf("    at=%lld value=%.6f\n",
                    static_cast<long long>(read->points[i].at_ns),
                    read->points[i].value);
        }
        std::fflush(stdout);
        break;
    }
    session.disconnect();
}

/**
 * @brief A route change announced for the tenant makes the stream ask again.
 *
 * The stream subscribes, then waits up to HEDGR_LIVE_REWATCH_SECONDS (60) for
 * a change to the tenant's routes or provider subscriptions. Announce one
 * from a shell while it waits, which changes no data:
 *
 *     nats pub --tlsca ... --tlscert ... --tlskey ... \
 *         -H X-Tenant-Id:<tenant> <prefix>.marketdata.v1.events.routes.updated '{}'
 *
 * A second announcement for another tenant, sent first, must not count.
 *
 *     HEDGR_LIVE_* hedgr.session.tests "[.live-rewatch]"
 */
TEST_CASE("live rewatch: an announced route change asks for the feeds again",
    "[.live-rewatch]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);
    const auto* seconds_text = std::getenv("HEDGR_LIVE_REWATCH_SECONDS");
    const auto wait = std::chrono::seconds{
        seconds_text != nullptr ? std::atoi(seconds_text) : 60};

    session_options options;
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

    session_client client(options);
    REQUIRE(client.connect());
    REQUIRE(client.authenticate(principal, password).has_value());
    const auto account = client.account();

    hedgr::session::transport::session_client_link link(client);
    hedgr::session::market::market_tick_stream stream(link, account.token,
        account.principal, account.tenant_id, account.party_id,
        ores::nats::default_wire_codec());
    std::atomic<int> wakes{0};
    stream.on_feeds_changed([&wakes]() { wakes.fetch_add(1); });
    REQUIRE(stream.connect());
    REQUIRE(stream.subscribe([](const auto&) {}));
    CHECK_FALSE(stream.feeds_due(std::chrono::steady_clock::now()));
    std::printf("watching; announce a route change for tenant %s within %lld s\n",
        account.tenant_id.c_str(), static_cast<long long>(wait.count()));
    std::fflush(stdout);

    const auto until = std::chrono::steady_clock::now() + wait;
    while (!stream.feeds_due(std::chrono::steady_clock::now())
        && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    std::printf("wakes %d, due %d\n", wakes.load(),
        stream.feeds_due(std::chrono::steady_clock::now()) ? 1 : 0);
    REQUIRE(stream.feeds_due(std::chrono::steady_clock::now()));
    CHECK(wakes.load() == 1);

    /* The feeds are unchanged, so the answer keeps the subscriptions. */
    CHECK(stream.subscribe([](const auto&) {}));
    CHECK(stream.subscribed());
    CHECK_FALSE(stream.feeds_due(std::chrono::steady_clock::now()));
    stream.disconnect();
}

/**
 * @brief Whether a deployment is provisioned enough for the live suites to mean
 * anything.
 *
 * A live suite that fails on a deployment still bootstrapping, or one whose
 * tenant was never set up, reports the deployment and not the client. This
 * asks the deployment itself: out of bootstrap mode with a tenant, the
 * signed-in login's tenant listed and active, a party to act as, and a
 * catalogue with something in it.
 *
 *     HEDGR_LIVE_* hedgr.session.tests "[.live-provisioning]"
 */
TEST_CASE("live provisioning: the deployment is set up for the live suites",
    "[.live-provisioning]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client client(options);
    REQUIRE(client.connect());

    const auto bootstrap = client.bootstrap_status();
    REQUIRE(bootstrap.has_value());
    std::printf("bootstrap: mode=%d has_tenant=%d version='%s' '%s'\n",
        bootstrap->is_in_bootstrap_mode ? 1 : 0, bootstrap->has_tenant ? 1 : 0,
        bootstrap->version.c_str(), bootstrap->message.c_str());
    CHECK_FALSE(bootstrap->is_in_bootstrap_mode);
    CHECK(bootstrap->has_tenant);

    const auto account = client.authenticate(principal, password);
    REQUIRE(account.has_value());
    std::printf("signed in as '%s': tenant %s, party %s ('%s'), %zu parties\n",
        principal, account->tenant_id.c_str(), account->party_id.c_str(),
        account->party_name.c_str(), account->parties.size());
    CHECK_FALSE(account->tenant_id.empty());
    CHECK_FALSE(account->party_id.empty());

    const auto deployment = client.deployment();
    REQUIRE(deployment.has_value());
    std::printf("tenants: %llu total, %llu in service, %llu setting up, "
                "%llu needing attention\n",
        static_cast<unsigned long long>(deployment->tenant_total),
        static_cast<unsigned long long>(deployment->in_service),
        static_cast<unsigned long long>(deployment->setting_up),
        static_cast<unsigned long long>(deployment->needing_attention));
    const hedgr::session::transport::tenant_summary* own = nullptr;
    for (const auto& tenant : deployment->tenants) {
        std::printf("  tenant '%s' %s status=%s type=%s\n", tenant.name.c_str(),
            tenant.id.c_str(), tenant.status.c_str(), tenant.type.c_str());
        if (tenant.id == account->tenant_id)
            own = &tenant;
    }

    /*
     * A tenant's own administrator is not shown the roster, so the tenant is
     * then read by the code its logins are qualified with.
     */
    std::string own_status = own != nullptr ? own->status : std::string{};
    if (own == nullptr) {
        const std::string_view login{principal};
        const auto at = login.find('@');
        REQUIRE(at != std::string_view::npos);
        ores::iam::messaging::get_tenant_request request;
        request.key.code = std::string{login.substr(at + 1)};
        const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
        const auto encoded = codec.encode(request);
        const auto answer = client.authenticated_request(
            ores::iam::messaging::get_tenant_request::nats_subject,
            std::string{reinterpret_cast<const char*>(encoded.data()),
                encoded.size()});
        REQUIRE(answer.has_value());
        const auto decoded = codec.decode<ores::iam::messaging::get_tenant_response>(
            std::span<const std::byte>{
                reinterpret_cast<const std::byte*>(answer->data()),
                answer->size()});
        REQUIRE(decoded.has_value());
        std::printf("tenant '%s' by code: outcome %s '%s'\n",
            request.key.code.c_str(),
            decoded->result.outcome == ores::utility::domain::outcome::ok
                ? "ok" : "refused",
            decoded->result.message.c_str());
        REQUIRE(decoded->tenant.has_value());
        std::printf("  tenant '%s' code=%s status=%s type=%s\n",
            decoded->tenant->name.c_str(), decoded->tenant->code.c_str(),
            decoded->tenant->status.c_str(), decoded->tenant->type.c_str());
        own_status = decoded->tenant->status;
    }
    CHECK(own_status == "active");

    const auto instruments = client.list_instruments({});
    REQUIRE(instruments.has_value());
    std::printf("catalogue: %zu instruments\n", instruments->size());
    CHECK_FALSE(instruments->empty());
    std::fflush(stdout);
    client.disconnect();
}

/**
 * @brief Which producers write to which series, and which provider each serves.
 *
 * The live feed is one subject per datum read for every consumer, and every
 * producer that feeds a datum writes to it, so one chart of one series is fed
 * by several producers unless the client joins the tick's producer to the
 * series' provider through the deployment's feeds. This prints both sides of
 * that join: the feeds, and the producers actually seen on the wire.
 *
 *     HEDGR_LIVE_PARTY=<uuid> HEDGR_LIVE_* hedgr.session.tests "[.live-feed]"
 */
TEST_CASE("live feed: the ticks the deployment streams, by series",
    "[.live-feed]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client client(options);
    REQUIRE(client.connect());
    REQUIRE(client.authenticate(principal, password).has_value());
    if (const auto* party = std::getenv("HEDGR_LIVE_PARTY"))
        REQUIRE(client.switch_party(party).has_value());
    const auto account = client.account();
    std::printf("party %s tenant %s\n", account.party_id.c_str(),
        account.tenant_id.c_str());

    if (const auto feeds = client.list_feeds(); feeds) {
        std::printf("%zu feeds\n", feeds->size());
        for (const auto& feed : *feeds)
            std::printf("  feed '%s' -> provider '%s' (%s)%s\n",
                feed.name.c_str(), feed.publisher_code.c_str(),
                feed.service.c_str(), feed.is_default ? " default" : "");
    } else {
        std::printf("feeds failed: %s (%s)\n", feeds.error().message.c_str(),
            feeds.error().detail.c_str());
    }

    const auto watchable = client.list_watchable_feeds();
    REQUIRE(watchable.has_value());
    std::printf("%zu watchable feeds\n", watchable->size());
    for (const auto& feed : *watchable)
        std::printf("  watch provider '%s' feed '%s'\n",
            feed.provider_code.c_str(), feed.feed_id.c_str());

    std::mutex mu;
    std::map<std::string, std::map<std::string, int>> ticks_by_uri_and_source;
    std::atomic<int> raw{0};
    const auto record = [&](const hedgr::session::market::tick& tick) {
        raw.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(mu);
        ++ticks_by_uri_and_source[tick.series_uri][tick.source];
    };

    /*
     * By default the ticks come through the stream the actor opens, so this
     * measures what a window would be fed. HEDGR_LIVE_SUBJECT subscribes to one
     * subject by hand instead, to look at the wire without the stream's choice
     * of feeds.
     */
    const auto* override_subject = std::getenv("HEDGR_LIVE_SUBJECT");
    hedgr::session::transport::session_client_link link(client);
    hedgr::session::market::market_tick_stream stream(link, account.token,
        account.principal, account.tenant_id, account.party_id,
        ores::nats::default_wire_codec());
    std::optional<ores::nats::service::subscription> subscription;
    if (override_subject != nullptr) {
        std::printf("subscribing to '%s'\n", override_subject);
        subscription.emplace(client.subscribe(override_subject,
            [&](ores::nats::message msg) {
                if (auto tick = hedgr::session::market::decode_tick(msg.data))
                    record(*tick);
            }));
    } else {
        REQUIRE(stream.connect());
        REQUIRE(stream.subscribe(record));
    }

    const auto* seconds = std::getenv("HEDGR_LIVE_FEED_SECONDS");
    std::this_thread::sleep_for(std::chrono::milliseconds(
        static_cast<long>((seconds != nullptr ? std::atof(seconds) : 6.0)
            * 1000.0)));

    /* Delivery stops before the counts are read, so no handler waits on them. */
    subscription.reset();
    stream.disconnect();

    std::lock_guard lock(mu);
    std::printf("%d ticks, %zu series\n", raw.load(),
        ticks_by_uri_and_source.size());
    /* A party that may watch a feed that ticks is fed through the stream. */
    if (override_subject == nullptr && !watchable->empty())
        CHECK(raw.load() > 0);
    /*
     * One URI, several producers: that is what the routing has to separate, and
     * a producer listed here that no feed named is a tick no provider owns.
     */
    for (const auto& [uri, sources] : ticks_by_uri_and_source) {
        std::printf("%s\n", uri.c_str());
        for (const auto& [source, count] : sources)
            std::printf("    from '%s' × %d\n", source.c_str(), count);
    }
    std::fflush(stdout);
    client.disconnect();
}

/**
 * @brief What the deployment's FX montage answers for a base currency.
 *
 * The montage is the FX twin of the rate ladder: one row per pair, a spot per
 * provider, a consensus and the move since an instant the deployment states.
 * This prints the shape so the screen is built on measured data - in
 * particular whether the change and the day's range arrive at all.
 *
 *     HEDGR_LIVE_URL=nats://localhost:20005 ... hedgr.session.tests "[.live-montage]"
 */
TEST_CASE("live montage: what a base currency's crosses answer",
    "[.live-montage]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    const auto instruments = session.list_instruments();
    REQUIRE(instruments.has_value());
    std::set<std::string> bases;
    for (const auto& instrument : *instruments) {
        const auto base = instrument.base_currency.empty()
            ? instrument.currency : instrument.base_currency;
        if (base.size() == 3)
            bases.insert(base);
    }
    std::printf("montage candidates: %zu bases\n", bases.size());
    for (const auto& base : bases) {
        const auto montage = session.fx_montage(base);
        if (!montage) {
            std::printf("%s -> %s (%s)\n", base.c_str(),
                montage.error().message.c_str(),
                montage.error().detail.c_str());
            continue;
        }
        std::printf("%s -> %zu pairs, as_of=%lld change_since=%lld\n",
            montage->base_currency.c_str(), montage->pairs.size(),
            static_cast<long long>(montage->as_of_ns),
            static_cast<long long>(montage->change_since_ns));
        for (const auto& pair : montage->pairs) {
            std::printf("  %-9s consensus=%.6f change=%s high=%s low=%s spots:",
                pair.pair_name.c_str(), pair.consensus,
                pair.change_pct ? std::format("{:.2f}%", *pair.change_pct)
                                    .c_str() : "none",
                pair.day_high ? std::format("{:.5f}", *pair.day_high).c_str()
                              : "none",
                pair.day_low ? std::format("{:.5f}", *pair.day_low).c_str()
                             : "none");
            for (const auto& spot : pair.spots)
                std::printf(" %s=%.5f(%llds)", spot.provider_code.c_str(),
                    spot.value, static_cast<long long>(spot.age_seconds));
            std::printf("\n");
        }
        std::fflush(stdout);
    }
    session.disconnect();
}

/**
 * @brief Why a deployment publishes no surface: asked of the deployment itself.
 *
 * Calibration and publication are two calls, and publication is gated: a call
 * that names no approved request *raises* one for a decider rather than
 * publishing. So "the deployment should be generating surfaces" is a question
 * with three possible answers - the calibration refused, the request was raised
 * and nobody decided it, or the publish happened and the read is asking the
 * wrong question - and only the deployment can say which.
 *
 * This asks, and prints what each call answered. Nothing is approved here: the
 * probe raises at most one pending request and reports its identifier.
 *
 *     HEDGR_LIVE_URL=... hedgr.session.tests "[.live-calibrate]"
 */
TEST_CASE("live calibrate: what the deployment says about publishing a surface",
    "[.live-calibrate]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());

    const auto blueprints = session.fx_vol_surface_blueprints(10);
    REQUIRE(blueprints.has_value());
    REQUIRE_FALSE(blueprints->empty());
    const auto& blueprint = blueprints->front();
    std::printf("blueprint '%s' (%s)\n", blueprint.name.c_str(),
        blueprint.id.c_str());

    const auto as_of = std::chrono::system_clock::now();
    const ores::nats::wire_codec codec{ores::nats::wire_format::msgpack};
    const auto as_body = [](const auto& bytes) {
        return std::string{reinterpret_cast<const char*>(bytes.data()),
            bytes.size()};
    };
    const auto decode = [&](auto tag, const std::string& body) {
        using response = typename decltype(tag)::type;
        const auto span = std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(body.data()), body.size()};
        const auto answer = codec.decode<response>(span);
        if (!answer) {
            std::printf("  could not decode the answer: %s\n",
                answer.error().what());
            return std::optional<response>{};
        }
        return std::optional<response>{*answer};
    };

    /* 1. Calibrate: a candidate, or the reason the recipe cannot be read. */
    using calibrate_request =
        ores::marketdata::messaging::calibrate_fx_vol_surface_request;
    using calibrate_response =
        ores::marketdata::messaging::calibrate_fx_vol_surface_response;
    calibrate_request cal;
    cal.blueprint_id = blueprint.id;
    cal.as_of = as_of;
    const auto cal_answer = session.authenticated_request(
        calibrate_request::nats_subject, as_body(codec.encode(cal)));
    if (!cal_answer) {
        std::printf("calibrate -> %s (%s)\n", cal_answer.error().message.c_str(),
            cal_answer.error().detail.c_str());
    } else if (const auto decoded = decode(
                   std::type_identity<calibrate_response>{}, *cal_answer)) {
        std::printf("calibrate -> success=%d '%s' expiries=%zu "
                    "converged=%d max_err=%.2e violations=%zu missing=%zu\n",
            decoded->success ? 1 : 0, decoded->message.c_str(),
            decoded->expiries.size(), decoded->converged ? 1 : 0,
            decoded->max_abs_error, decoded->violations.size(),
            decoded->missing.size());
        for (const auto& fit : decoded->expiries)
            std::printf("  expiry %s: theta=%.4f rho=%.4f psi=%.4f\n",
                fit.expiry.c_str(), fit.theta, fit.rho, fit.psi);
        for (const auto& missing : decoded->missing)
            std::printf("  missing %s: %zu series read\n",
                missing.point.c_str(), missing.series_ids.size());
        for (const auto& violation : decoded->violations)
            std::printf("  violation %s at %s: %s\n", violation.kind.c_str(),
                violation.expiry.c_str(), violation.description.c_str());
    }
    std::fflush(stdout);

    /*
     * 1b. The forward set the calibration readsits quotes from: a surface
     * prices off a published set of forwards, and a set is published from the
     * funding curves of both currencies. So this is the link above the one that
     * refused, and it says which of them is missing.
     */
    using forward_request =
        ores::marketdata::messaging::get_published_fx_forward_request;
    using forward_response =
        ores::marketdata::messaging::get_published_fx_forward_response;
    forward_request forward;
    forward.pair_code = "USD/JPY";
    forward.as_of = as_of;
    const auto forward_answer = session.authenticated_request(
        forward_request::nats_subject, as_body(codec.encode(forward)));
    if (!forward_answer) {
        std::printf("forwards -> %s (%s)\n",
            forward_answer.error().message.c_str(),
            forward_answer.error().detail.c_str());
    } else if (const auto decoded = decode(
                   std::type_identity<forward_response>{}, *forward_answer)) {
        std::printf("forwards -> success=%d '%s' publish='%s' spot=%.5f\n",
            decoded->success ? 1 : 0, decoded->message.c_str(),
            decoded->publish_id.c_str(), decoded->spot_rate);
    }
    std::fflush(stdout);

    /* 2. Publish with no approval: this raises a request, it does not publish. */
    using publish_request =
        ores::marketdata::messaging::publish_fx_vol_surface_request;
    using publish_response =
        ores::marketdata::messaging::publish_fx_vol_surface_response;
    publish_request pub;
    pub.blueprint_id = blueprint.id;
    pub.as_of = as_of;
    pub.reason = "hedgr live probe: what stands between a calibration and a "
                 "published surface";
    const auto pub_answer = session.authenticated_request(
        publish_request::nats_subject, as_body(codec.encode(pub)));
    if (!pub_answer) {
        std::printf("publish -> %s (%s)\n", pub_answer.error().message.c_str(),
            pub_answer.error().detail.c_str());
    } else if (const auto decoded = decode(
                   std::type_identity<publish_response>{}, *pub_answer)) {
        std::printf("publish -> success=%d state='%s' request='%s' '%s'\n",
            decoded->success ? 1 : 0, decoded->state_code.c_str(),
            decoded->approval_request_id.c_str(), decoded->message.c_str());
    }
    std::fflush(stdout);
    session.disconnect();
}

/**
 * @brief Which party a deployment publishes surfaces for.
 *
 * Every read here is party-scoped: a publish belongs to a party, and a session
 * asking as another party is told "your party has no published surface". So a
 * probe that signs in once and reads once can report "nothing is published"
 * about a deployment that has published forty surfaces, which is exactly the
 * confusion this test exists to settle.
 *
 * It signs in, lists the parties the login may act as, and reads the same
 * EURUSD blueprint as each of them in turn.
 *
 *     HEDGR_LIVE_PRINCIPAL=tenant_admin@acme_corporation ... "[.live-parties-surfaces]"
 */
TEST_CASE("live parties: which party a deployment publishes a surface for",
    "[.live-parties-surfaces]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    std::printf("login holds %zu part%s, starting in '%s'\n",
        signed_in->parties.size(),
        signed_in->parties.size() == 1 ? "y" : "ies",
        signed_in->party_name.c_str());

    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                            .count();
    std::vector<hedgr::session::transport::party_choice> parties
        = signed_in->parties;
    if (parties.empty()) {
        parties.push_back({.id = signed_in->party_id,
            .name = signed_in->party_name});
    }
    for (const auto& party : parties) {
        if (!session.switch_party(party.id)) {
            std::printf("  '%s' (%s): could not act as it\n", party.name.c_str(),
                party.id.c_str());
            continue;
        }
        const auto blueprints = session.fx_vol_surface_blueprints(20);
        if (!blueprints) {
            std::printf("  '%s': blueprints failed: %s\n", party.name.c_str(),
                blueprints.error().detail.c_str());
            continue;
        }
        if (const auto instruments = session.list_instruments();
            instruments && !instruments->empty()) {
            /*
             * The first rows as the deployment spells them: a name with no
             * currency behind it is what a window draws as a bare label with no
             * flag, so this is the read that tells a data problem from a
             * rendering one.
             */
            std::printf("  instruments as '%s': %zu\n", party.name.c_str(),
                instruments->size());
            for (std::size_t i = 0; i < instruments->size() && i < 8; ++i) {
                const auto& instrument = (*instruments)[i];
                std::printf("    %-7s name='%s' ccy='%s' base='%s' quote='%s' "
                            "providers=%zu\n",
                    instrument.kind.c_str(), instrument.name.c_str(),
                    instrument.currency.c_str(),
                    instrument.base_currency.c_str(),
                    instrument.quote_currency.c_str(),
                    instrument.sources.size());
            }
        }
        std::printf("  '%s' (%s): %zu blueprint%s\n", party.name.c_str(),
            party.id.c_str(), blueprints->size(),
            blueprints->size() == 1 ? "" : "s");
        for (const auto& blueprint : *blueprints) {
            const auto surface
                = session.published_fx_vol_surface(blueprint.id, now_ns);
            if (!surface) {
                std::printf("    %-14s %s\n", blueprint.name.c_str(),
                    surface.error().detail.c_str());
                continue;
            }
            std::printf("    %-14s published as_of=%lld %zu x %zu", 
                blueprint.name.c_str(),
                static_cast<long long>(surface->as_of_ns),
                surface->expiries.size(), surface->strikes.size());
            /* The first value is enough to tell a real grid from an empty one. */
            if (!surface->values.empty())
                std::printf(" first=%.6f", surface->values.front());
            std::printf("\n");
        }
        std::fflush(stdout);
    }
    session.disconnect();
}

namespace {

/**
 * @brief Writes one read grid where HEDGR_SURFACE_DUMP names, for the UI's
 * hidden capture to paint with the real window.
 *
 * One file per blueprint, one tab-separated line each: the name, the kind,
 * the currency or pair, the volatility type and shift; then the expiries, the
 * terms, the strikes and the values, a gap written as "nan".
 */
void dump_surface(const hedgr::session::transport::surface_blueprint& blueprint,
    const hedgr::session::transport::surface_grid& grid) {
    const char* dir = std::getenv("HEDGR_SURFACE_DUMP");
    if (dir == nullptr || *dir == '\0')
        return;
    std::ofstream out(std::filesystem::path(dir) / (blueprint.name + ".tsv"));
    const auto line = [&](const auto& items) {
        for (std::size_t at = 0; at < items.size(); ++at)
            out << (at == 0 ? "" : "\t") << items[at];
        out << '\n';
    };
    const bool is_ir = blueprint.kind == hedgr::model::domain::surface_kind::ir;
    out << blueprint.name << '\t' << (is_ir ? "ir" : "fx") << '\t'
        << blueprint.base_currency << '\t' << blueprint.quote_currency << '\t'
        << blueprint.volatility_type << '\t' << blueprint.shift << '\n';
    line(grid.expiries);
    line(grid.terms);
    line(grid.strikes);
    std::vector<std::string> values;
    for (const auto value : grid.values)
        values.push_back(std::isnan(value) ? "nan" : std::format("{:.8g}", value));
    line(values);
}

}

/**
 * @brief Every blueprint offered to a party is one that party may read.
 *
 * The blueprint list answers every party's copy of each blueprint, and a read
 * of another party's copy is refused. The browser offers a party only the
 * blueprints that name it, so each of those must read: a grid, or the
 * deployment's sentence that nothing is published yet, and never "belongs to
 * another party".
 *
 *     HEDGR_LIVE_PRINCIPAL=tenant_admin@acme_corporation ... "[.live-party-surface-offer]"
 */
TEST_CASE("live parties: every surface offered to a party is its own",
    "[.live-party-surface-offer]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);

    session_options options;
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

    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                            .count();

    std::size_t offered_total = 0;
    for (const auto& party : signed_in->parties) {
        if (!session.switch_party(party.id))
            continue;
        auto blueprints = session.fx_vol_surface_blueprints(200);
        REQUIRE(blueprints.has_value());
        const auto ir = session.ir_vol_surface_blueprints(200);
        REQUIRE(ir.has_value());
        blueprints->insert(blueprints->end(), ir->begin(), ir->end());

        /*
         * A catalogue row of a surface names the series behind it, and a
         * blueprint names the series it publishes into: when they meet, the
         * row opens that blueprint whatever the two are called.
         */
        if (const auto instruments = session.list_instruments(); instruments) {
            std::size_t rows = 0;
            std::size_t met = 0;
            for (const auto& instrument : *instruments) {
                if (instrument.kind != "surface")
                    continue;
                ++rows;
                const auto meets = std::ranges::any_of(instrument.sources,
                    [&](const auto& source) {
                        return std::ranges::any_of(*blueprints,
                            [&](const auto& blueprint) {
                                return blueprint.series_id == source.series_id
                                    && blueprint.party_id == party.id;
                            });
                    });
                if (meets)
                    ++met;
                else
                    std::printf("    surface row '%s' (%s) meets no blueprint "
                                "of the party\n",
                        instrument.name.c_str(),
                        instrument.instrument_type.c_str());
            }
            std::printf("    %zu of %zu surface rows meet a blueprint by "
                        "series\n",
                met, rows);
        }
        std::size_t offered = 0;
        std::size_t grids = 0;
        for (const auto& blueprint : *blueprints) {
            if (!blueprint.party_id.empty() && blueprint.party_id != party.id)
                continue;
            ++offered;
            const bool is_ir
                = blueprint.kind == hedgr::model::domain::surface_kind::ir;
            const auto surface = is_ir
                ? session.published_ir_vol_surface(blueprint.id, now_ns)
                : session.published_fx_vol_surface(blueprint.id, now_ns);
            if (surface)
                dump_surface(blueprint, *surface);
            if (surface && is_ir) {
                ++grids;
                const auto nan = std::ranges::count_if(surface->values,
                    [](double v) { return std::isnan(v); });
                std::printf("    IR %s ccy=%s type='%s' shift=%g model='%s': "
                            "%zu expiries x %zu terms x %zu strikes '%s', "
                            "%zu values, %td gaps\n",
                    blueprint.name.c_str(), blueprint.base_currency.c_str(),
                    blueprint.volatility_type.c_str(), blueprint.shift,
                    surface->facts.model.c_str(), surface->expiries.size(),
                    surface->terms.size(), surface->strikes.size(),
                    blueprint.strikes.c_str(), surface->values.size(), nan);
                /*
                 * A cap surface is published as quoted, so a cell no quote
                 * reached is absent from the answer and stays a gap here.
                 */
                CHECK(surface->values.size()
                    == surface->expiries.size() * surface->terms.size()
                        * surface->strikes.size());
                continue;
            }
            if (surface) {
                if (grids++ == 0) {
                    const auto& facts = surface->facts;
                    std::printf("    %s: model='%s' strikes='%s' delta='%s' "
                                "stale=%d published_at=%lld by='%s'\n",
                        blueprint.name.c_str(), facts.model.c_str(),
                        facts.strike_convention.c_str(),
                        facts.delta_type.c_str(), facts.stale ? 1 : 0,
                        static_cast<long long>(facts.published_at_ns),
                        facts.published_by.c_str());
                }
                continue;
            }
            INFO(party.name << " " << blueprint.name << ": "
                            << surface.error().detail);
            CHECK(surface.error().detail.find("belongs to another party")
                == std::string::npos);
        }
        offered_total += offered;
        std::printf("  '%s': %zu of %zu blueprints offered, %zu read a grid\n",
            party.name.c_str(), offered, blueprints->size(), grids);
    }
    CHECK(offered_total > 0);
    session.disconnect();
}

/**
 * @brief How often a deployment publishes its surfaces, measured.
 *
 * A published-surface read answers the newest publish at or before an
 * instant, so reading again just before each answer's publish instant walks
 * the history back. Prints the gaps between the last publishes of the first
 * FX and IR surface the signed-in party holds.
 *
 *     HEDGR_LIVE_... "[.live-surface-cadence]"
 */
TEST_CASE("live surfaces: how often a surface is published",
    "[.live-surface-cadence]") {
    const auto* url = std::getenv("HEDGR_LIVE_URL");
    const auto* principal = std::getenv("HEDGR_LIVE_PRINCIPAL");
    const auto* password = std::getenv("HEDGR_LIVE_PASSWORD");
    REQUIRE(url != nullptr);
    REQUIRE(principal != nullptr);
    REQUIRE(password != nullptr);
    session_options options;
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
    session_client session(options);
    REQUIRE(session.connect());
    const auto signed_in = session.authenticate(principal, password);
    REQUIRE(signed_in.has_value());
    const auto party = signed_in->party_id;

    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const auto walk = [&](const auto& blueprint, const auto& read) {
        std::printf("  %s:", blueprint.name.c_str());
        std::int64_t at = now_ns;
        std::int64_t previous = 0;
        for (int step = 0; step < 8; ++step) {
            const auto surface = read(blueprint.id, at);
            if (!surface) {
                std::printf(" (no earlier publish)");
                break;
            }
            /* The as-of rule reads by the surface's market instant. */
            const auto stamp = surface->as_of_ns;
            if (step == 0)
                std::printf(" newest as of %llds ago, published %llds ago;",
                    static_cast<long long>((now_ns - stamp) / 1'000'000'000),
                    static_cast<long long>(
                        (now_ns - surface->facts.published_at_ns)
                        / 1'000'000'000));
            else
                std::printf(" %llds", static_cast<long long>(
                                          (previous - stamp) / 1'000'000'000));
            previous = stamp;
            at = stamp - 1;
        }
        std::printf("\n");
    };
    const auto fx = session.fx_vol_surface_blueprints(200);
    REQUIRE(fx.has_value());
    const auto ir = session.ir_vol_surface_blueprints(200);
    REQUIRE(ir.has_value());
    for (const auto* list : {&*fx, &*ir}) {
        for (const auto& blueprint : *list) {
            if (!blueprint.party_id.empty() && blueprint.party_id != party)
                continue;
            if (blueprint.kind == hedgr::model::domain::surface_kind::ir)
                walk(blueprint, [&](const auto& id, std::int64_t at) {
                    return session.published_ir_vol_surface(id, at);
                });
            else
                walk(blueprint, [&](const auto& id, std::int64_t at) {
                    return session.published_fx_vol_surface(id, at);
                });
            break;
        }
    }
    std::fflush(stdout);
    session.disconnect();
}

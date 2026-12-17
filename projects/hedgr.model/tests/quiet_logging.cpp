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
#include "ores.logging/lifecycle_manager.hpp"
#include "ores.logging/logging_options.hpp"
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

namespace {

/**
 * @brief Logging for a test run: off, unless HEDGR_TEST_LOG names a severity.
 *
 * A process that configures no sink has every record written to the console
 * by the logging library's default, so a test binary printed each log line of
 * the code under test between Catch2's own output. The run switches logging
 * off when it starts. HEDGR_TEST_LOG=debug (or any severity) writes it to the
 * console instead, for reading what a failing case did.
 */
class quiet_logging final : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(const Catch::TestRunInfo&) override {
        manager_.emplace(options_from(std::getenv("HEDGR_TEST_LOG")));
    }

    void testRunEnded(const Catch::TestRunStats&) override {
        manager_.reset();
    }

private:
    /*
     * The variable is a convenience typed by hand, so a value the logger does
     * not know - empty, upper case, "warning" - leaves logging off and says
     * so, rather than throwing from the listener and failing every case of
     * the run before it starts.
     */
    [[nodiscard]] static std::optional<ores::logging::logging_options>
    options_from(const char* value) {
        if (value == nullptr || *value == '\0')
            return std::nullopt;
        std::string severity{value};
        std::ranges::transform(severity, severity.begin(), [](char c) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        });
        if (severity == "warning")
            severity = "warn";
        constexpr std::array known{"trace", "debug", "info", "warn", "error"};
        if (std::ranges::find(known, severity) == known.end()) {
            std::fprintf(stderr,
                "HEDGR_TEST_LOG='%s' is not one of trace, debug, info, warn, "
                "error; logging stays off\n",
                value);
            return std::nullopt;
        }
        return ores::logging::logging_options{
            .severity = std::move(severity), .output_to_console = true};
    }

    std::optional<ores::logging::lifecycle_manager> manager_;
};

}

CATCH_REGISTER_LISTENER(quiet_logging)

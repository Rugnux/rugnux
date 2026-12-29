// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "JFJochException.h"

// JSON received from outside. nlohmann::json parses any depth, but copies and writes itself by recursion,
// so nesting deeper than any real document is refused before it can use up the stack.
inline nlohmann::json ParseJSON(const std::string &text) {
    return nlohmann::json::parse(text, [](int depth, nlohmann::json::parse_event_t, nlohmann::json &) {
        if (depth > 100)
            throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "JSON nested too deeply");
        return true;
    });
}

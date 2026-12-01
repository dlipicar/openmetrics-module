#pragma once

// Standalone shim for upstream `../../src/openmetrics_format.h` (pure C++20,
// zero Qt): aliases `LogosMap` to `nlohmann::json`.
#include <nlohmann/json.hpp>

using LogosMap = nlohmann::json;

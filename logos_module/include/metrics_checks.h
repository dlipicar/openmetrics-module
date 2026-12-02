#pragma once

// Checks on what a metrics provider returned, before upstream's formatter renders it.
//
// Upstream's `renderValue` accepts any string that starts with a number, and writes
// metric names, label names and values into the document without checking them. The
// contract bounds their lengths only. So a value such as "1\nfake_total 5", or a name
// with a newline, would add a series of the provider's choice, without this module's
// `module` label. These checks drop such a metric; upstream's files stay as they are.

#include "logos_json.h"

#include <cstddef>
#include <string>
#include <utility>

namespace openmetrics_logos {

inline bool is_name_char(char c, bool first, bool colon) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') return true;
    if (colon && c == ':') return true;
    return !first && c >= '0' && c <= '9';
}

inline bool is_name(const std::string& s, bool colon) {
    if (s.empty()) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (!is_name_char(s[i], i == 0, colon)) return false;
    }
    return true;
}

// OpenMetrics 1.0 `metricname`.
inline bool valid_metric_name(const std::string& s) { return is_name(s, true); }

// OpenMetrics 1.0 `label-name`.
inline bool valid_label_name(const std::string& s) { return is_name(s, false); }

// OpenMetrics 1.0 `number`: a decimal real, or a spelling of NaN or infinity.
inline bool valid_number(const std::string& s) {
    std::string lower;
    for (char c : s) lower += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    std::string unsigned_part = lower;
    if (!unsigned_part.empty() && (unsigned_part[0] == '+' || unsigned_part[0] == '-')) unsigned_part.erase(0, 1);
    if (lower == "nan" || unsigned_part == "inf" || unsigned_part == "infinity") return true;

    std::size_t i = 0;
    const std::size_t n = unsigned_part.size();
    auto digits = [&] {
        const std::size_t from = i;
        while (i < n && unsigned_part[i] >= '0' && unsigned_part[i] <= '9') ++i;
        return i - from;
    };
    std::size_t mantissa = digits();
    if (i < n && unsigned_part[i] == '.') {
        ++i;
        mantissa += digits();
    }
    if (mantissa == 0) return false;
    if (i < n && unsigned_part[i] == 'e') {
        ++i;
        if (i < n && (unsigned_part[i] == '+' || unsigned_part[i] == '-')) ++i;
        if (digits() == 0) return false;
    }
    return i == n;
}

inline bool valid_metric(const LogosMap& metric) {
    if (!metric.is_object() || !metric.contains("name") || !metric["name"].is_string() ||
        !valid_metric_name(metric["name"].get<std::string>())) {
        return false;
    }
    if (!metric.contains("value")) return false;
    const LogosMap& value = metric["value"];
    if (value.is_string() ? !valid_number(value.get<std::string>()) : !(value.is_number() || value.is_boolean())) {
        return false;
    }
    if (metric.contains("labels")) {
        if (!metric["labels"].is_object()) return false;
        for (auto it = metric["labels"].begin(); it != metric["labels"].end(); ++it) {
            if (!valid_label_name(it.key())) return false;
        }
    }
    return true;
}

// `payload` without the metrics that fail `valid_metric`; `dropped` counts them.
inline LogosMap checked_payload(LogosMap payload, std::size_t& dropped) {
    dropped = 0;
    LogosMap kept = LogosMap::array();
    if (payload.contains("metrics") && payload["metrics"].is_array()) {
        for (auto& metric : payload["metrics"]) {
            if (valid_metric(metric)) {
                kept.push_back(std::move(metric));
            } else {
                ++dropped;
            }
        }
    }
    LogosMap out = LogosMap::object();
    out["metrics"] = std::move(kept);
    return out;
}

}  // namespace openmetrics_logos

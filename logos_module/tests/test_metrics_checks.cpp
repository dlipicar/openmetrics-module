// The checks on a provider's metrics (`metrics_checks.h`), through upstream's formatter.
#include "logos_test.h"

#include "metrics_checks.h"
#include "openmetrics_format.h"

#include <string>

namespace {

using openmetrics_logos::checked_payload;
using openmetrics_logos::valid_number;

LogosMap metric(const std::string& name, const LogosMap& value) {
    LogosMap m = LogosMap::object();
    m["name"] = name;
    m["type"] = "gauge";
    m["value"] = value;
    return m;
}

std::string render(const LogosMap& m, std::size_t& dropped) {
    LogosMap list = LogosMap::array();
    list.push_back(m);
    LogosMap payload = LogosMap::object();
    payload["metrics"] = std::move(list);
    return openmetrics::toOpenMetricsText({{"mod", checked_payload(std::move(payload), dropped)}});
}

}  // namespace

LOGOS_TEST(a_number_is_a_whole_number) {
    for (const char* good : {"0", "42", "-1", "+3.5", ".5", "5.", "1e9", "1.5E-3", "NaN", "Inf", "+Inf", "-inf", "Infinity"}) {
        LOGOS_ASSERT_TRUE(valid_number(good));
    }
    for (const char* bad : {"", " 1", "1 ", "1\n", "1\nfake 5", "1 # {} 2", "1 1700000000", "0x10", "1e", "1e+", ".", "-", "nano",
                            "-nan", "1,5", "infinite"}) {
        LOGOS_ASSERT_TRUE(!valid_number(bad));
    }
}

LOGOS_TEST(a_value_cannot_add_a_series) {
    std::size_t dropped = 0;
    const std::string doc = render(metric("up", "1\nfake_total{module=\"other\"} 5"), dropped);
    LOGOS_ASSERT_EQ(dropped, std::size_t{1});
    LOGOS_ASSERT_EQ(doc, std::string("# EOF\n"));
}

LOGOS_TEST(a_name_cannot_add_a_series) {
    for (const char* name : {"up 1\nfake", "up{a=\"b\"}", "9up", "", "up\n", "\xc3\xbcp"}) {
        std::size_t dropped = 0;
        LOGOS_ASSERT_EQ(render(metric(name, "1"), dropped), std::string("# EOF\n"));
        LOGOS_ASSERT_EQ(dropped, std::size_t{1});
    }
}

LOGOS_TEST(a_label_name_cannot_add_a_label_or_a_series) {
    for (const char* label : {"a=\"b\",c", "a\"} 1\nfake{x", "a:b", "1a", ""}) {
        LogosMap m = metric("up", "1");
        m["labels"] = LogosMap::object();
        m["labels"][label] = "v";
        std::size_t dropped = 0;
        LOGOS_ASSERT_EQ(render(m, dropped), std::string("# EOF\n"));
        LOGOS_ASSERT_EQ(dropped, std::size_t{1});
    }
}

LOGOS_TEST(valid_metrics_stay_as_they_are) {
    LogosMap m = metric("ns:up", "21");
    m["labels"] = LogosMap::object();
    m["labels"]["a_1"] = "line\nbreak \"quoted\"";  // the formatter escapes label values
    std::size_t dropped = 7;
    const std::string doc = render(m, dropped);
    LOGOS_ASSERT_EQ(dropped, std::size_t{0});
    LOGOS_ASSERT_CONTAINS(doc, "ns:up{module=\"mod\",a_1=\"line\\nbreak \\\"quoted\\\"\"} 21\n");
}

LOGOS_TEST(text_documents_are_checked_too) {
    // Upstream's parser takes any token as the value, and any bytes before '=' as a label name.
    std::size_t dropped = 0;
    const LogosMap payload =
        checked_payload(openmetrics::parseOpenMetricsText("good 1\nbad 1x\nworse{a\"b=\"c\"} 1\n# EOF\n"), dropped);
    LOGOS_ASSERT_EQ(dropped, std::size_t{2});
    LOGOS_ASSERT_EQ(payload["metrics"].size(), std::size_t{1});
    LOGOS_ASSERT_EQ(payload["metrics"][0]["name"].get<std::string>(), std::string("good"));
}

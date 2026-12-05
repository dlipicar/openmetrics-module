// openmetrics_mobile_host.cpp: direct_static contract test host for openmetrics_module
// on Android, iOS Simulator, and desktop (mobile plan M2.4, planning ruling 2026-12-05).
//
// Links:
//   - core v0.5.2 liblogos_runtime
//   - openmetrics_module
//   - mock_data_module and mock_text_module (built via mkLogosCppModule)
//   - openmetrics_test_driver (compiled into this host in the orchestration role, G921 interim)
// All four register `direct_static` via `lcn-common static-table` (no dlopen, no dlsym).
//
// Runs hosted-e2e's assertions:
//   1. openmetrics.get_info (running=true, listen_host="127.0.0.1", ephemeral port > 0, 2 targets)
//   2. openmetrics.scrape via Runtime route (both data and text formats, authoritative module labels,
//      malformed/spoofed metrics rejected, ends with # EOF\n)
//   3. Plain-socket HTTP GET /health (200 "ok\n"), GET /metrics (200 OpenMetrics 1.0.0, body equal to
//      openmetrics.scrape), GET /does-not-exist (404)
//   4. openmetrics.stop (idempotent, get_info running=false, port refuses connections)
//   5. openmetrics.start restart on new ephemeral port, plain-socket HTTP /health and /metrics equal scrape
//   6. openmetrics.stop does not wait for a slow scrape in progress (< 5s), then clean restart
//   7. Clean Runtime shutdown + marker OPENMETRICS_MOBILE_CONTRACT_OK.

#include "openmetrics_test_driver.hpp"
#include "openmetrics_module_client.hpp"
#include "mock_data_module_client.hpp"
#include "test_schemas.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/gen/logos_runtime_control.hpp>

#include <logos_runtime.h>
extern "C" {
#include "openmetrics_test_driver_static.h"
#include "mock_data_module_static.h"
#include "mock_text_module_static.h"
#include "openmetrics_module_static.h"
}

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace logos::sdk;
using logos::client::MockDataModuleClient;
using logos::client::OpenmetricsModuleClient;
using logos::module::OpenmetricsTestDriverBase;

struct DriverBridge {
    std::mutex mu;
    std::condition_variable cv;
    bool ready = false;
    RouteSet* route_set = nullptr;
};

DriverBridge g_driver;

class OpenmetricsTestDriver final : public OpenmetricsTestDriverBase {
public:
    explicit OpenmetricsTestDriver(RouteSet route_set) : route_set_(std::move(route_set)) {
        {
            std::lock_guard<std::mutex> lk(g_driver.mu);
            g_driver.route_set = &route_set_;
            g_driver.ready = true;
        }
        g_driver.cv.notify_all();
    }

    void destroy() noexcept override {
        {
            std::lock_guard<std::mutex> lk(g_driver.mu);
            g_driver.ready = false;
            g_driver.route_set = nullptr;
        }
        route_set_.close();
    }

    Result<::omdriver::Ping_response> ping(Invocation&, const ::omdriver::Ping_request&) override {
        ::omdriver::Ping_response resp;
        resp.ok = true;
        return resp;
    }

private:
    RouteSet route_set_;
};

bool ok_result(const char* what, logos_result_t r) {
    if (r.code == LOGOS_OK) {
        std::printf("ok   %s\n", what);
        return true;
    }
    std::printf("FAIL %s: code=%d msg=%s\n", what, static_cast<int>(r.code),
                r.message != nullptr ? r.message : "");
    return false;
}

template <class Resp, class PrepareFn>
Result<Resp> call_sync(PrepareFn&& prepare_fn, std::uint64_t wait_ms = 30000u) {
    struct WaitState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        Result<Resp> result = unexpected(Failure(ErrorCode::Timeout, "call timed out"));
    };
    auto wait = std::make_shared<WaitState>();
    auto prepared = prepare_fn([wait](Result<Resp> r) {
        {
            std::lock_guard<std::mutex> lk(wait->mu);
            wait->result = std::move(r);
            wait->done = true;
        }
        wait->cv.notify_one();
    });
    if (!prepared) return unexpected(std::move(prepared).error());
    if (auto sub = prepared->submit(); !sub) {
        prepared->release();
        return unexpected(std::move(sub).error());
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    std::unique_lock<std::mutex> lk(wait->mu);
    if (!wait->cv.wait_until(lk, deadline, [&] { return wait->done; })) {
        lk.unlock();
        prepared->cancel();
        prepared->release();
        return unexpected(Failure(ErrorCode::Timeout, "sync call wait timed out"));
    }
    Result<Resp> out = std::move(wait->result);
    lk.unlock();
    prepared->release();
    return out;
}

bool start_and_wait(RouteSet& rs, const std::string& module, const std::string& instance) {
    const auto t0 = std::chrono::steady_clock::now();
    ::logos::runtime_control::Start_module_request sreq;
    sreq.module = module;
    sreq.instance = instance;
    auto sr = rs.call_rc_typed<::logos::runtime_control::Start_module_request,
                               ::logos::runtime_control::Start_module_response>("start_module", sreq);
    if (!sr) {
        std::printf("FAIL start_module(%s/%s): code=%d msg=%s\n", module.c_str(), instance.c_str(),
                    static_cast<int>(sr.error().code), sr.error().message.value_or("").c_str());
        return false;
    }
    if (const auto* err =
            std::get_if<::logos::runtime_control::Start_module_response_AR_Map_error>(&sr->arm)) {
        std::printf("FAIL start_module(%s/%s): rc error code=%u\n", module.c_str(),
                    instance.c_str(), static_cast<unsigned>(err->error.code));
        return false;
    }

    ::logos::runtime_control::Get_readiness_request greq;
    greq.module = module;
    greq.instance = instance;
    for (int i = 0; i < 600; ++i) {
        auto gr = rs.call_rc_typed<::logos::runtime_control::Get_readiness_request,
                                   ::logos::runtime_control::Get_readiness_response>("get_readiness", greq);
        if (!gr) {
            std::printf("FAIL get_readiness(%s/%s): code=%d msg=%s\n", module.c_str(), instance.c_str(),
                        static_cast<int>(gr.error().code), gr.error().message.value_or("").c_str());
            return false;
        }
        if (gr->state == ::logos::runtime_control::State::Ready) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            std::printf("ok   %s (%s) ready after %lld ms\n", instance.c_str(), module.c_str(),
                        static_cast<long long>(ms));
            return true;
        }
        if (gr->state == ::logos::runtime_control::State::Error) {
            std::printf("FAIL %s (%s) error: failure=%s reason=%s\n", instance.c_str(), module.c_str(),
                        gr->failure.value_or("").c_str(), gr->reason.value_or("").c_str());
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::printf("FAIL %s (%s) timed out waiting for Ready\n", instance.c_str(), module.c_str());
    return false;
}

std::optional<Route> open_single_route(RouteSet& rs, const std::array<std::uint8_t, 32>& contract_root,
                                       std::span<const std::uint8_t> schema_cbor,
                                       const std::string& label) {
    RouteRequest req;
    req.cardinality = RouteCardinality::Single;
    req.contract_root = contract_root;
    req.schema_cbor.assign(schema_cbor.begin(), schema_cbor.end());
    auto opened = rs.open_route(req);
    if (!opened) {
        std::printf("FAIL open_route(%s): code=%d msg=%s\n", label.c_str(),
                    static_cast<int>(opened.error().code), opened.error().message.value_or("").c_str());
        return std::nullopt;
    }
    for (auto& o : opened->routes) {
        if (o.route) return std::move(*o.route);
        std::printf("FAIL materialize(%s): code=%d msg=%s\n", label.c_str(),
                    static_cast<int>(o.route.error().code), o.route.error().message.value_or("").c_str());
    }
    std::printf("FAIL open_route(%s): returned 0 usable routes\n", label.c_str());
    return std::nullopt;
}

struct HttpResponse {
    bool connected = false;
    int status = 0;
    std::string content_type;
    std::string body;
};

HttpResponse http_get(const char* host, std::uint16_t port, const char* path, int timeout_sec = 10) {
    HttpResponse resp;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return resp;

    timeval tv{};
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        ::close(fd);
        return resp;
    }
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return resp;
    }
    resp.connected = true;

    const std::string req = std::string("GET ") + path +
                            " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    std::size_t sent = 0;
    while (sent < req.size()) {
        ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
        if (n <= 0) {
            ::close(fd);
            return resp;
        }
        sent += static_cast<std::size_t>(n);
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<std::size_t>(n));
        } else {
            break;
        }
    }
    ::close(fd);

    const std::size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return resp;

    const std::string headers = raw.substr(0, hdr_end);
    resp.body = raw.substr(hdr_end + 4);

    const std::size_t first_eol = headers.find("\r\n");
    const std::string status_line =
        (first_eol == std::string::npos) ? headers : headers.substr(0, first_eol);
    const std::size_t sp = status_line.find(' ');
    if (sp != std::string::npos) {
        resp.status = std::atoi(status_line.c_str() + sp + 1);
    }

    std::size_t pos = (first_eol == std::string::npos) ? headers.size() : first_eol + 2;
    while (pos < headers.size()) {
        std::size_t eol = headers.find("\r\n", pos);
        if (eol == std::string::npos) eol = headers.size();
        std::string line = headers.substr(pos, eol - pos);
        std::size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = line.substr(0, colon);
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (key == "content-type") {
                std::size_t v = colon + 1;
                while (v < line.size() && (line[v] == ' ' || line[v] == '\t')) ++v;
                resp.content_type = line.substr(v);
            }
        }
        pos = (eol == headers.size()) ? eol : eol + 2;
    }
    return resp;
}

bool verify_metrics_doc(const std::string& doc, const char* source) {
    static constexpr const char* kExpected[] = {
        "# HELP storage_blocks_stored Total blocks stored\n",
        "# TYPE storage_blocks_stored counter\n",
        "storage_blocks_stored_total{module=\"storage\",tier=\"hot\"} 42\n",
        "# HELP storage_peers_connected Connected peers\n",
        "# TYPE storage_peers_connected gauge\n",
        "storage_peers_connected{module=\"storage\"} 7\n",
        "# HELP blockchain_head_slot Current head slot\n",
        "# TYPE blockchain_head_slot gauge\n",
        "blockchain_head_slot{module=\"blockchain\",network=\"devnet\"} 1234\n",
        "# HELP up Service up indicator\n",
        "# TYPE up gauge\n",
        "up{module=\"blockchain\"} 1\n",
    };
    for (const char* snippet : kExpected) {
        if (doc.find(snippet) == std::string::npos) {
            std::printf("FAIL [%s] missing expected snippet: %s\n--- doc ---\n%s\n", source, snippet,
                        doc.c_str());
            return false;
        }
    }
    static constexpr const char* kForbidden[] = {
        "spoofed",
        "stale_bc",
        "injected_series",
        "storage_bad",
    };
    for (const char* bad : kForbidden) {
        if (doc.find(bad) != std::string::npos) {
            std::printf("FAIL [%s] leaked forbidden token: %s\n--- doc ---\n%s\n", source, bad,
                        doc.c_str());
            return false;
        }
    }
    constexpr std::string_view kEof = "# EOF\n";
    if (doc.size() < kEof.size() || doc.compare(doc.size() - kEof.size(), kEof.size(), kEof) != 0) {
        std::printf("FAIL [%s] document does not end with # EOF\\n\n--- doc ---\n%s\n", source,
                    doc.c_str());
        return false;
    }
    return true;
}

bool run_contract_assertions(RouteSet& rs) {
    if (!start_and_wait(rs, "mock_data_module", "mock_data")) return false;
    if (!start_and_wait(rs, "mock_text_module", "mock_text")) return false;
    if (!start_and_wait(rs, "openmetrics_module", "openmetrics")) return false;

    auto om_route = open_single_route(rs, ::logos::sdk::gen::doc_openmetrics::document.root,
                                      openmetrics_test::kOpenmetricsModuleSchemaCbor, "openmetrics");
    if (!om_route) return false;
    auto md_route = open_single_route(rs, ::logos::sdk::gen::doc_mockdata::document.root,
                                      openmetrics_test::kMockDataModuleSchemaCbor, "mock_data");
    if (!md_route) return false;

    OpenmetricsModuleClient om(*om_route);
    MockDataModuleClient md(*md_route);

    // 1. openmetrics.get_info
    std::printf("=== 1. openmetrics.get_info ===\n");
    auto info = call_sync<::openmetrics::Get_info_response>(
        [&](auto&& cb) { return om.prepare_get_info({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!info) {
        std::printf("FAIL get_info: code=%d msg=%s\n", static_cast<int>(info.error().code),
                    info.error().message.value_or("").c_str());
        return false;
    }
    std::printf("get_info: running=%s listen_host=%s port=%u targets=%zu\n",
                info->running ? "true" : "false", info->listen_host.c_str(),
                static_cast<unsigned>(info->port), info->targets.size());
    if (!info->running || info->listen_host != "127.0.0.1" || info->port == 0 ||
        info->targets.size() != 2) {
        std::printf("FAIL get_info assertions failed\n");
        return false;
    }
    if (info->targets[0].name != "mock_data_module" || info->targets[0].label != "storage" ||
        info->targets[0].format != ::openmetrics::Target_format::Data ||
        info->targets[1].name != "mock_text_module" || info->targets[1].label != "blockchain" ||
        info->targets[1].format != ::openmetrics::Target_format::Text) {
        std::printf("FAIL get_info targets mismatch\n");
        return false;
    }
    const std::uint16_t port = info->port;
    std::printf("ok   get_info verified (127.0.0.1:%u)\n", static_cast<unsigned>(port));

    // 2. openmetrics.scrape via Runtime route
    std::printf("=== 2. openmetrics.scrape (both data and text formats) ===\n");
    auto scraped = call_sync<::openmetrics::Scrape_response>(
        [&](auto&& cb) { return om.prepare_scrape({}, 20000u, std::forward<decltype(cb)>(cb)); });
    if (!scraped) {
        std::printf("FAIL scrape: code=%d msg=%s\n", static_cast<int>(scraped.error().code),
                    scraped.error().message.value_or("").c_str());
        return false;
    }
    if (!verify_metrics_doc(scraped->text, "runtime scrape")) return false;
    std::printf("ok   runtime scrape verified (%zu bytes)\n", scraped->text.size());

    // 3. Plain-socket HTTP GET /health, /metrics (equal to scrape), /does-not-exist
    std::printf("=== 3. Plain-socket HTTP /health, /metrics, /404 on 127.0.0.1:%u ===\n",
                static_cast<unsigned>(port));
    {
        auto h = http_get("127.0.0.1", port, "/health");
        if (!h.connected || h.status != 200 || h.body != "ok\n") {
            std::printf("FAIL GET /health: connected=%d status=%d body=%s\n", h.connected ? 1 : 0,
                        h.status, h.body.c_str());
            return false;
        }
        auto m = http_get("127.0.0.1", port, "/metrics");
        if (!m.connected || m.status != 200) {
            std::printf("FAIL GET /metrics: connected=%d status=%d\n", m.connected ? 1 : 0, m.status);
            return false;
        }
        if (m.content_type.find("application/openmetrics-text") == std::string::npos ||
            m.content_type.find("version=1.0.0") == std::string::npos) {
            std::printf("FAIL GET /metrics bad Content-Type: %s\n", m.content_type.c_str());
            return false;
        }
        if (!verify_metrics_doc(m.body, "http /metrics")) return false;
        if (m.body != scraped->text) {
            std::printf("FAIL GET /metrics body != runtime scrape\n");
            return false;
        }
        auto nf = http_get("127.0.0.1", port, "/does-not-exist");
        if (!nf.connected || nf.status != 404) {
            std::printf("FAIL GET /does-not-exist: connected=%d status=%d\n", nf.connected ? 1 : 0,
                        nf.status);
            return false;
        }
    }
    std::printf("ok   plain-socket HTTP /health, /metrics (== scrape), /404 verified\n");

    // 4. openmetrics.stop + idempotency
    std::printf("=== 4. openmetrics.stop (+ idempotency) ===\n");
    auto stop1 = call_sync<::openmetrics::Stop_response>(
        [&](auto&& cb) { return om.prepare_stop({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!stop1 || !std::holds_alternative<::openmetrics::Stop_response_AR_Ok>(stop1->arm)) {
        std::printf("FAIL first stop failed\n");
        return false;
    }
    auto info_stopped = call_sync<::openmetrics::Get_info_response>(
        [&](auto&& cb) { return om.prepare_get_info({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!info_stopped || info_stopped->running) {
        std::printf("FAIL get_info still running after stop\n");
        return false;
    }
    if (http_get("127.0.0.1", port, "/health", 2).connected) {
        std::printf("FAIL HTTP server still accepted connection after stop\n");
        return false;
    }
    auto stop2 = call_sync<::openmetrics::Stop_response>(
        [&](auto&& cb) { return om.prepare_stop({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!stop2 || !std::holds_alternative<::openmetrics::Stop_response_AR_Ok>(stop2->arm)) {
        std::printf("FAIL idempotent second stop failed\n");
        return false;
    }
    std::printf("ok   stop + port closed + idempotent stop verified\n");

    // 5. openmetrics.start restart
    std::printf("=== 5. openmetrics.start restart ===\n");
    auto start_res = call_sync<::openmetrics::Start_response>(
        [&](auto&& cb) { return om.prepare_start({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!start_res) {
        std::printf("FAIL restart call failed\n");
        return false;
    }
    const auto* start_ok = std::get_if<::openmetrics::Start_response_AR_Ok>(&start_res->arm);
    if (start_ok == nullptr || start_ok->listen_host != "127.0.0.1" || start_ok->port == 0) {
        std::printf("FAIL restart returned bad response\n");
        return false;
    }
    const std::uint16_t new_port = start_ok->port;
    {
        auto h = http_get("127.0.0.1", new_port, "/health");
        if (!h.connected || h.status != 200 || h.body != "ok\n") {
            std::printf("FAIL restarted GET /health failed (status=%d)\n", h.status);
            return false;
        }
        auto m = http_get("127.0.0.1", new_port, "/metrics");
        if (!m.connected || m.status != 200 || !verify_metrics_doc(m.body, "restarted http /metrics") ||
            m.body != scraped->text) {
            std::printf("FAIL restarted GET /metrics failed or diverged from scrape\n");
            return false;
        }
    }
    std::printf("ok   restart on 127.0.0.1:%u + HTTP /health & /metrics verified\n",
                static_cast<unsigned>(new_port));

    // 6. openmetrics.stop does not wait for a slow scrape in progress
    std::printf("=== 6. openmetrics.stop during a slow scrape ===\n");
    auto p1 = call_sync<::mockdata::Ping_response>(
        [&](auto&& cb) { return md.prepare_ping({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!p1) {
        std::printf("FAIL mock_data.ping (slow ON) failed\n");
        return false;
    }
    std::atomic<bool> slow_done{false};
    std::thread scraper([&] {
        (void)http_get("127.0.0.1", new_port, "/metrics", 30);
        slow_done.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    if (slow_done.load(std::memory_order_acquire)) {
        scraper.join();
        std::printf("FAIL slow scrape finished before stop was called\n");
        return false;
    }
    const auto stop_t0 = std::chrono::steady_clock::now();
    auto stop3 = call_sync<::openmetrics::Stop_response>(
        [&](auto&& cb) { return om.prepare_stop({}, 10000u, std::forward<decltype(cb)>(cb)); });
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_t0)
                             .count();
    scraper.join();
    if (!stop3 || !std::holds_alternative<::openmetrics::Stop_response_AR_Ok>(stop3->arm) ||
        stop_ms >= 5000) {
        std::printf("FAIL stop during slow scrape took %lld ms or failed\n",
                    static_cast<long long>(stop_ms));
        return false;
    }
    auto p2 = call_sync<::mockdata::Ping_response>(
        [&](auto&& cb) { return md.prepare_ping({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!p2) {
        std::printf("FAIL mock_data.ping (slow OFF) failed\n");
        return false;
    }
    auto start2 = call_sync<::openmetrics::Start_response>(
        [&](auto&& cb) { return om.prepare_start({}, 10000u, std::forward<decltype(cb)>(cb)); });
    if (!start2 || !std::holds_alternative<::openmetrics::Start_response_AR_Ok>(start2->arm)) {
        std::printf("FAIL final restart failed\n");
        return false;
    }
    std::printf("ok   stop returned in %lld ms during a slow scrape\n", static_cast<long long>(stop_ms));

    md_route->release();
    om_route->release();
    return true;
}

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<OpenmetricsTestDriverBase>> create_openmetrics_test_driver(
    const ::logos::sdk::ModuleInit& init) {
    return std::unique_ptr<OpenmetricsTestDriverBase>(
        std::make_unique<OpenmetricsTestDriver>(::logos::sdk::RouteSet::create(init.services)));
}

}  // namespace module
}  // namespace logos

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: openmetrics_mobile_host APP_CONFIG.cbor\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGPIPE, SIG_IGN);

    std::ifstream cfg_file(argv[1], std::ios::binary);
    if (!cfg_file) {
        std::fprintf(stderr, "openmetrics_mobile_host: cannot open %s\n", argv[1]);
        return 2;
    }
    const std::vector<std::uint8_t> cfg_bytes((std::istreambuf_iterator<char>(cfg_file)),
                                              std::istreambuf_iterator<char>());

    logos_runtime_config_t config{
        LOGOS_RUNTIME_HOST_ABI_VERSION,
        sizeof(config),
        LCN_RUNTIME_CONFIG_FORMAT_APP_V1,
        cfg_bytes.data(),
        cfg_bytes.size(),
    };
    logos_runtime_t* runtime = nullptr;
    if (!ok_result("logos_runtime_create", logos_runtime_create(&config, &runtime))) return 1;

    const logos_runtime_native_binding_t* tables[] = {
        &lcn_openmetrics_test_driver_static_binding,
        &lcn_mock_data_module_static_binding,
        &lcn_mock_text_module_static_binding,
        &lcn_openmetrics_module_static_binding,
    };
    for (const auto* b : tables) {
        std::printf("table %s: abi_version %u, %zu symbols\n", b->binding,
                    static_cast<unsigned>(b->abi_version), b->symbol_count);
        std::string what = std::string("logos_runtime_register_binding(\"") + b->binding + "\")";
        if (!ok_result(what.c_str(), logos_runtime_register_binding(runtime, b))) return 1;
    }

    bool passed = false;
    if (ok_result("logos_runtime_start", logos_runtime_start(runtime))) {
        RouteSet* rs = nullptr;
        {
            std::unique_lock<std::mutex> lk(g_driver.mu);
            if (g_driver.cv.wait_for(lk, std::chrono::seconds(30), [] { return g_driver.ready; })) {
                rs = g_driver.route_set;
            }
        }
        if (rs == nullptr) {
            std::printf("FAIL openmetrics_test_driver did not initialize within 30 s\n");
        } else {
            passed = run_contract_assertions(*rs);
        }
    }

    bool clean = true;
    clean &= ok_result("logos_runtime_request_shutdown", logos_runtime_request_shutdown(runtime));
    clean &= ok_result("logos_runtime_wait_for_shutdown", logos_runtime_wait_for_shutdown(runtime));
    clean &= ok_result("logos_runtime_destroy", logos_runtime_destroy(runtime));

    if (passed && clean) {
        std::printf("OPENMETRICS_MOBILE_CONTRACT_OK\n");
        std::fflush(stdout);
        return 0;
    }
    std::printf("OPENMETRICS_MOBILE_CONTRACT_FAILED\n");
    std::fflush(stdout);
    return 1;
}

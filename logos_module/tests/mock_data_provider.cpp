// Mock structured (`data`) `lcn.metrics_source` provider for hosted end-to-end tests.
#include "mock_data_module.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace logos::sdk;
using logos::module::MockDataModuleBase;

class MockDataModule final : public MockDataModuleBase {
public:
    // Each `ping` switches slow mode, in which `collect_metrics` takes up to 20 seconds.
    Result<::mockdata::Ping_response> ping(Invocation&, const ::mockdata::Ping_request&) override {
        ::mockdata::Ping_response resp;
        resp.ok = !slow_.exchange(!slow_.load());
        return resp;
    }

    Result<::lcn::metrics_source::Collect_metrics_response> collect_metrics(
        Invocation&, const ::lcn::metrics_source::Collect_metrics_request&) override {
        for (int i = 0; i < 400 && slow_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));

        ::lcn::metrics_source::Collect_metrics_response_AR_Map_metrics ok;

        // A value that would add a series of its own, without this target's `module` label.
        ::lcn::metrics_source::Metric m0;
        m0.name = "storage_bad";
        m0.kind = ::lcn::metrics_source::Metric_kind::Gauge;
        m0.value = "1\ninjected_series 5";
        ok.metrics.push_back(std::move(m0));

        ::lcn::metrics_source::Metric m1;
        m1.name = "storage_blocks_stored";
        m1.kind = ::lcn::metrics_source::Metric_kind::Counter;
        m1.help = "Total blocks stored";
        m1.value = "42";
        m1.labels.push_back(::lcn::metrics_source::Label{.name = "tier", .value = "hot"});
        // Deliberately include a spoofed `module` label to verify openmetrics_module strips it.
        m1.labels.push_back(::lcn::metrics_source::Label{.name = "module", .value = "spoofed"});
        ok.metrics.push_back(std::move(m1));

        ::lcn::metrics_source::Metric m2;
        m2.name = "storage_peers_connected";
        m2.kind = ::lcn::metrics_source::Metric_kind::Gauge;
        m2.help = "Connected peers";
        m2.value = "7";
        ok.metrics.push_back(std::move(m2));

        ::lcn::metrics_source::Collect_metrics_response resp;
        resp.arm = std::move(ok);
        return resp;
    }

    Result<::lcn::metrics_source::Collect_open_metrics_text_response> collect_open_metrics_text(
        Invocation&, const ::lcn::metrics_source::Collect_open_metrics_text_request&) override {
        ::lcn::metrics_source::Collect_open_metrics_text_response_AR_Map_failure fail;
        fail.failure.code = ::lcn::metrics_source::Failure_Code::Unavailable;
        fail.failure.detail = "structured data provider";
        ::lcn::metrics_source::Collect_open_metrics_text_response resp;
        resp.arm = std::move(fail);
        return resp;
    }

private:
    std::atomic<bool> slow_{false};
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<MockDataModuleBase>> create_mock_data_module(const ::logos::sdk::ModuleInit&) {
    return std::unique_ptr<MockDataModuleBase>(std::make_unique<MockDataModule>());
}

}  // namespace module
}  // namespace logos

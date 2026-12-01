// Mock raw OpenMetrics text (`text`) `lcn.metrics_source` provider for hosted end-to-end tests.
#include "mock_text_module.hpp"

#include <memory>
#include <string>

namespace {

using namespace logos::sdk;
using logos::module::MockTextModuleBase;

class MockTextModule final : public MockTextModuleBase {
public:
    Result<::mocktext::Ping_response> ping(Invocation&, const ::mocktext::Ping_request&) override {
        ::mocktext::Ping_response resp;
        resp.ok = true;
        return resp;
    }

    Result<::lcn::metrics_source::Collect_metrics_response> collect_metrics(
        Invocation&, const ::lcn::metrics_source::Collect_metrics_request&) override {
        ::lcn::metrics_source::Collect_metrics_response_AR_Map_failure fail;
        fail.failure.code = ::lcn::metrics_source::Failure_Code::Unavailable;
        fail.failure.detail = "rendered text provider";
        ::lcn::metrics_source::Collect_metrics_response resp;
        resp.arm = std::move(fail);
        return resp;
    }

    Result<::lcn::metrics_source::Collect_open_metrics_text_response> collect_open_metrics_text(
        Invocation&, const ::lcn::metrics_source::Collect_open_metrics_text_request&) override {
        ::lcn::metrics_source::Collect_open_metrics_text_response_AR_Map_text ok;
        // Deliberately include a stale `module` label to verify openmetrics_module replaces it.
        ok.text =
            "# HELP blockchain_head_slot Current head slot\n"
            "# TYPE blockchain_head_slot gauge\n"
            "blockchain_head_slot{network=\"devnet\",module=\"stale_bc\"} 1234\n"
            "# HELP up Service up indicator\n"
            "# TYPE up gauge\n"
            "up 1\n"
            "# EOF\n";
        ::lcn::metrics_source::Collect_open_metrics_text_response resp;
        resp.arm = std::move(ok);
        return resp;
    }
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<MockTextModuleBase>> create_mock_text_module(const ::logos::sdk::ModuleInit&) {
    return std::unique_ptr<MockTextModuleBase>(std::make_unique<MockTextModule>());
}

}  // namespace module
}  // namespace logos

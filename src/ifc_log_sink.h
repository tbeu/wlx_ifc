#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <spdlog/sinks/base_sink.h>

// Thread-safe in-memory spdlog sink that keeps the most recent messages so the
// 'D' diagnostics overlay can surface engine diagnostics (e.g. "boolean op
// skipped") that would otherwise be invisible. Capturing happens at the spdlog
// warn level, covering all warnings and errors emitted by the web-ifc engine.
class LogRingSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    static constexpr size_t kMaxLines = 400;

    void clearLog();
    std::vector<std::wstring> snapshot(size_t maxLines);

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override;
    void flush_() override;

private:
    std::deque<std::wstring> lines_;
};

// Wire the default spdlog logger to capture into the ring; resets the ring on
// every call. With WLX_IFC_LOG set, the original console sinks are kept as well;
// otherwise the ring is the only sink so nothing noisy shows up in the console.
void SetupLogCapture();

// The shared ring sink instance used by the diagnostics overlay renderer.
std::shared_ptr<LogRingSink> GetLogRing();

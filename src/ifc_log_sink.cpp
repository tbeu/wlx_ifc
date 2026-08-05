#include "ifc_log_sink.h"

#include <windows.h>

#include <algorithm>
#include <mutex>

#include <spdlog/spdlog.h>
#include <spdlog/sinks/base_sink.h>

namespace {

std::wstring LogUtf8ToWide(std::string_view utf8) {
    if (utf8.empty())
        return {};
    int need = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), need);
    return out;
}

std::shared_ptr<LogRingSink> g_logRing;

} // namespace

void LogRingSink::clearLog() {
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.clear();
}

std::vector<std::wstring> LogRingSink::snapshot(size_t maxLines) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::wstring> out;
    const size_t n = std::min(lines_.size(), maxLines);
    out.reserve(n);
    for (size_t i = lines_.size() - n; i < lines_.size(); i++)
        out.push_back(lines_[i]);
    return out;
}

void LogRingSink::sink_it_(const spdlog::details::log_msg& msg) {
    // base_sink already holds mutex_ while calling sink_it_, so no locking here.
    spdlog::memory_buf_t formatted;
    formatter_->format(msg, formatted);
    lines_.push_back(LogUtf8ToWide(std::string_view(formatted.data(), formatted.size())));
    if (lines_.size() > kMaxLines)
        lines_.pop_front();
}

void LogRingSink::flush_() {
}

std::shared_ptr<LogRingSink> GetLogRing() {
    return g_logRing;
}

void SetupLogCapture() {
    if (!g_logRing)
        g_logRing = std::make_shared<LogRingSink>();

    auto logger = spdlog::default_logger();
    auto& sinks = logger->sinks();
    const bool alreadyAttached =
        std::any_of(sinks.begin(), sinks.end(), [&](const auto& s) { return s.get() == g_logRing.get(); });

    if (!alreadyAttached) {
        if (GetEnvironmentVariableA("WLX_IFC_LOG", nullptr, 0)) {
            sinks.push_back(g_logRing);
        } else {
            sinks.clear();
            sinks.push_back(g_logRing);
        }
    }
    logger->set_level(spdlog::level::warn);
    g_logRing->clearLog();
}

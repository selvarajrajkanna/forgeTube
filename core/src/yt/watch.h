#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "net/http.h"

struct OmegaRustWatchReporter;

namespace omega::yt {

struct TrackingUrls {
    std::string playback;
    std::string watchtime;
    std::string client_name;
    std::string client_version;
    std::string user_agent;
};

// Watch history: playback-statistics pings backed by Rust `omega_rust::watch`.
class WatchReporter {
public:
    using PositionFn = std::function<int64_t()>;  // current playback position in ms (-1: not playing)

    struct CallbackCtx {
        PositionFn position;
        net::CancelToken cancel;
    };

    WatchReporter(std::string video_id, int64_t length_ms, PositionFn position, TrackingUrls initial = {});
    ~WatchReporter();
    WatchReporter(const WatchReporter&) = delete;
    WatchReporter& operator=(const WatchReporter&) = delete;

private:
    CallbackCtx cb_ctx_;
    OmegaRustWatchReporter* raw_ = nullptr;
};

}  // namespace omega::yt

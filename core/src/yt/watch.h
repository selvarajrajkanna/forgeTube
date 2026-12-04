#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "net/http.h"

namespace omega::yt {

// Watch history: the playback-statistics pings YouTube's own players send, so a video watched here
// lands in the account's history and its "watched" bar / resume point. Ported from youtube-tv /
// ytps5-sponsorblock src/yt/watch.cpp (C) 2026 SponsorBlock for PS5 contributors, GPL-3.0-or-later,
// which follows yt-dlp's _mark_watched and SmartTube.
//
// Runs on its own thread for one playback: fetches the account's tracking URLs (TV client + Bearer),
// sends the playback ping once, then a watch-time ping every 20 s of continuous playback.
struct TrackingUrls {
    std::string playback;
    std::string watchtime;
    std::string client_name;
    std::string client_version;
    std::string user_agent;
};

class WatchReporter {
public:
    using PositionFn = std::function<int64_t()>;  // current playback position in ms (-1: not playing)

    WatchReporter(std::string video_id, int64_t length_ms, PositionFn position, TrackingUrls initial = {});
    ~WatchReporter();

private:
    void run();

    std::string video_id_;
    int64_t length_ms_;
    PositionFn position_;
    TrackingUrls initial_;
    std::atomic<bool> stop_{false};
    net::CancelToken cancel_token_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread thread_;
};

}  // namespace omega::yt

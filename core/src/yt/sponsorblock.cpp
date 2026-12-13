#include "yt/sponsorblock.h"

#include "net/http.h"
#include "omega_rust.h"

namespace omega::yt {
namespace {

void seg_sink(void* ctx, const char* category, size_t category_len, double start_s, double end_s) {
    if (!ctx) return;
    auto* out = static_cast<std::vector<SkipSegment>*>(ctx);
    out->push_back({category ? std::string(category, category_len) : std::string(), start_s, end_s});
}

void err_sink(void* ctx, const char* data, size_t len) {
    if (ctx && data) static_cast<std::string*>(ctx)->assign(data, len);
}

}  // namespace

bool sponsor_segments(const std::string& video_id, std::vector<SkipSegment>& out, std::string& error) {
    net::ensure_init();
    out.clear();
    error.clear();
    const OmegaRustCancel* cancel = net::CancelScope::current() ? net::CancelScope::current()->raw() : nullptr;
    return omega_rust_sponsorblock_fetch(video_id.data(), video_id.size(), cancel, &seg_sink, &out, &err_sink, &error);
}

}  // namespace omega::yt

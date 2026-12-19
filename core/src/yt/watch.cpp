#include "yt/watch.h"

#include "net/http.h"
#include "omega_rust.h"
#include "yt/js_solver.h"

namespace omega::yt {
namespace {

int64_t position_trampoline(void* ctx) {
    auto* c = static_cast<WatchReporter::CallbackCtx*>(ctx);
    return (c && c->position) ? c->position() : -1;
}

int32_t sts_trampoline(void* ctx) {
    auto* c = static_cast<WatchReporter::CallbackCtx*>(ctx);
    if (c && c->cancel.is_aborted()) return 0;
    int sts = shared_decipher().signature_timestamp();
    if (sts <= 0) {
        std::string err;
        net::CancelScope cancel_scope(c ? &c->cancel : nullptr);
        if (shared_decipher().ensure(err)) sts = shared_decipher().signature_timestamp();
    }
    return sts;
}

}  // namespace

WatchReporter::WatchReporter(std::string video_id, int64_t length_ms, PositionFn position, TrackingUrls initial) {
    cb_ctx_.position = std::move(position);
    net::ensure_init();
    OmegaRustTrackingUrls ffi_init{};
    ffi_init.playback = initial.playback.data();
    ffi_init.playback_len = initial.playback.size();
    ffi_init.watchtime = initial.watchtime.data();
    ffi_init.watchtime_len = initial.watchtime.size();
    ffi_init.client_name = initial.client_name.data();
    ffi_init.client_name_len = initial.client_name.size();
    ffi_init.client_version = initial.client_version.data();
    ffi_init.client_version_len = initial.client_version.size();
    ffi_init.user_agent = initial.user_agent.data();
    ffi_init.user_agent_len = initial.user_agent.size();
    raw_ = omega_rust_watch_start(video_id.data(), video_id.size(), length_ms, &ffi_init, &cb_ctx_,
                                  &position_trampoline, &sts_trampoline);
}

WatchReporter::~WatchReporter() {
    cb_ctx_.cancel.abort();
    omega_rust_watch_free(raw_);
    raw_ = nullptr;
}

}  // namespace omega::yt

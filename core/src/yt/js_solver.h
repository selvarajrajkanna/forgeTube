#pragma once

#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>

struct JSRuntime;
struct JSContext;

namespace omega::yt {

// QuickJS host for the yt-dlp EJS solver (github.com/yt-dlp/ejs): finds the n (throttling) and sig
// (signatureCipher) functions of a YouTube player JS. Not thread-safe: guard with a mutex.
class JsSolver {
public:
    JsSolver() = default;
    ~JsSolver();
    JsSolver(const JsSolver&) = delete;
    JsSolver& operator=(const JsSolver&) = delete;

    // Slow (parses the whole ~2.5 MB player): the preprocessed player, a few MB, to keep for load().
    static bool preprocess(std::string&& player_js, std::string& preprocessed, std::string& error);
    // Fast: compiles & instantiates the n / sig functions; optionally emits QuickJS bytecode for disk caching.
    bool load(std::string&& preprocessed, std::string& error, std::string* bytecode_out = nullptr);
    // Fastest: instantiates n / sig directly from cached QuickJS bytecode without parsing/compiling JS text.
    bool load_bytecode(const std::string& bytecode, std::string& error);
    // type: "n" or "sig".
    bool solve(const char* type, const std::string& challenge, std::string& out, std::string& error);

private:
    void reset();
    JSRuntime* rt_ = nullptr;
    JSContext* ctx_ = nullptr;
};

// Deciphering for the fallback player client (TV): tracks the current TV player version (youtube.com/tv),
// prepares its solver once per version (cached on disk as self-validated QuickJS bytecode), and fixes
// stream URLs. Thread-safe.
class Decipher {
public:
    explicit Decipher(bool sts_v8 = false) : sts_v8_(sts_v8) {}
    // Directory for the cached QuickJS bytecode (app data). Empty: no disk cache.
    void set_cache_dir(const std::string& dir);
    // Makes sure the solver matches the current player (re-checked at most hourly).
    bool ensure(std::string& error);
    // signatureTimestamp of the current player, for the player request (0 before ensure()).
    int signature_timestamp();
    // Builds a playable URL from a format's "url" or "signatureCipher" (s/sp/url), with n deciphered.
    bool stream_url(const std::string& url, const std::string& signature_cipher, std::string& out, std::string& error);

private:
    bool solve_cached(const char* type, const std::string& challenge, std::string& out, std::string& error);
    void start_refresh_locked(bool background);
    void run_refresh(bool background, std::string cache_dir, std::string known_id, bool had_solver);

    bool sts_v8_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool loading_ = false;
    bool bg_refreshing_ = false;
    std::string last_error_;
    std::string cache_dir_;
    std::string player_id_;
    int sts_ = 0;
    std::chrono::steady_clock::time_point checked_{};
    std::unique_ptr<JsSolver> solver_;
    std::map<std::string, std::string> n_cache_;  // same n across all formats of a response
};

Decipher& shared_decipher(bool sts_v8 = false);

}  // namespace omega::yt

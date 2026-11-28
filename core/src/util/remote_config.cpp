#include "util/remote_config.h"

#include <mutex>

#include "net/http.h"
#include "util/log.h"
#include "util/no_destroy.h"

extern const char omega_remote_config_default[];  // generated from ../remote-config.json (CMakeLists.txt)

namespace omega::cfg {
namespace {

using json = nlohmann::json;

struct CfgState {
    std::mutex mutex;
    json config;
    int built_in_version = 0;
    std::string language = "en", region = "IN";
};

CfgState& state() {
    static omega::NoDestroy<CfgState> s;
    return *s;
}

// Objects merge key by key; anything else replaces.
void merge(json& base, const json& over) {
    if (!base.is_object() || !over.is_object()) {
        base = over;
        return;
    }
    for (auto it = over.begin(); it != over.end(); ++it) merge(base[it.key()], it.value());
}

const json* lookup(const json& root, std::initializer_list<const char*> path) {
    const json* node = &root;
    for (const char* key : path) {
        if (!node->is_object() || !node->contains(key)) return nullptr;
        node = &(*node)[key];
    }
    return node;
}

}  // namespace

void init() {
    json config = json::parse(omega_remote_config_default, nullptr, false);
    if (!config.is_object()) config = json::object();
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.built_in_version = config.value("version", 0);
    s.config = std::move(config);
}

bool refresh(std::string& error) {
    std::string repo = str({"updates", "repo"});
    if (repo.empty()) {
        error = "no repo configured";
        return false;
    }
    net::Request req;
    req.url = "https://raw.githubusercontent.com/" + repo + "/main/remote-config.json";
    net::Response res = net::fetch(req);
    if (!res.ok()) {
        error = "remote config: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    json remote = json::parse(res.body, nullptr, false);
    if (!remote.is_object()) {
        error = "remote config: invalid json";
        return false;
    }
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const int remote_ver = remote.value("version", 0);
    if (remote_ver > 0 && s.built_in_version > 0 && remote_ver < s.built_in_version) {
        OLOG("remote config: ignoring older version %d (built-in %d)", remote_ver, s.built_in_version);
        return true;
    }
    merge(s.config, remote);
    OLOG("remote config: updated in memory from %s (version %d)", repo.c_str(), remote_ver);
    return true;
}

json snapshot() {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.config;
}

std::string str(std::initializer_list<const char*> path, const std::string& fallback) {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const json* v = lookup(s.config, path);
    return v && v->is_string() ? v->get<std::string>() : fallback;
}

json obj(std::initializer_list<const char*> path) {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const json* v = lookup(s.config, path);
    return v && v->is_object() ? *v : json::object();
}

void set_locale(const std::string& language, const std::string& region) {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!language.empty()) s.language = language;
    if (!region.empty()) s.region = region;
}

std::string language() {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.language;
}

std::string region() {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.region;
}

}  // namespace omega::cfg

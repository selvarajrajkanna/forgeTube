#include "util/remote_config.h"

#include <cstdlib>
#include <cstring>
#include <mutex>

#include "net/http.h"
#include "util/log.h"
#include "util/no_destroy.h"
#include "util/prof.h"
#include "util/yjson.h"

extern const char omega_remote_config_default[];  // generated from ../remote-config.json (CMakeLists.txt)

namespace omega::cfg {
namespace {

struct CfgState {
    std::mutex mutex;
    yjson::MutDoc doc{nullptr};
    int built_in_version = 0;
    std::string language = "en", region = "IN";
};

CfgState& state() {
    static omega::NoDestroy<CfgState> s;
    return *s;
}

// Objects merge key by key; anything else replaces.
void merge_obj(yyjson_mut_doc* doc, yyjson_mut_val* base, yyjson_val* over) {
    if (!doc || !yyjson_mut_is_obj(base) || !yyjson_is_obj(over)) return;
    yyjson_obj_iter it = yyjson_obj_iter_with(over);
    while (yyjson_val* k = yyjson_obj_iter_next(&it)) {
        yyjson_val* v = yyjson_obj_iter_get_val(k);
        const char* ks = yyjson_get_str(k);
        const size_t kl = yyjson_get_len(k);
        yyjson_mut_val* existing = yyjson_mut_obj_getn(base, ks, kl);
        if (existing && yyjson_mut_is_obj(existing) && yyjson_is_obj(v)) {
            merge_obj(doc, existing, v);
        } else {
            yyjson_mut_val* kcopy = yyjson_mut_strncpy(doc, ks, kl);
            yyjson_mut_val* vcopy = yyjson_val_mut_copy(doc, v);
            yyjson_mut_obj_put(base, kcopy, vcopy);
        }
    }
}

yyjson_mut_val* lookup(yyjson_mut_doc* doc, std::initializer_list<const char*> path) {
    if (!doc) return nullptr;
    yyjson_mut_val* node = yyjson_mut_doc_get_root(doc);
    for (const char* key : path) {
        if (!yyjson_mut_is_obj(node)) return nullptr;
        node = yyjson_mut_obj_get(node, key);
        if (!node) return nullptr;
    }
    return node;
}

std::string mstr(yyjson_mut_val* obj, const char* key, const std::string& def = "") {
    if (!yyjson_mut_is_obj(obj)) return def;
    yyjson_mut_val* v = yyjson_mut_obj_get(obj, key);
    if (!yyjson_mut_is_str(v)) return def;
    const char* s = yyjson_mut_get_str(v);
    return s ? std::string(s, yyjson_mut_get_len(v)) : def;
}

int mint(yyjson_mut_val* obj, const char* key, int def = 0) {
    if (!yyjson_mut_is_obj(obj)) return def;
    yyjson_mut_val* v = yyjson_mut_obj_get(obj, key);
    if (!v) return def;
    if (yyjson_mut_is_sint(v)) return static_cast<int>(yyjson_mut_get_sint(v));
    if (yyjson_mut_is_uint(v)) return static_cast<int>(yyjson_mut_get_uint(v));
    if (yyjson_mut_is_real(v)) return static_cast<int>(yyjson_mut_get_real(v));
    return def;
}

bool mbool(yyjson_mut_val* obj, const char* key, bool def = false) {
    if (!yyjson_mut_is_obj(obj)) return def;
    yyjson_mut_val* v = yyjson_mut_obj_get(obj, key);
    return yyjson_mut_is_bool(v) ? yyjson_mut_get_bool(v) : def;
}

ClientConfig parse_client_cfg(yyjson_mut_val* obj) {
    ClientConfig out;
    if (!yyjson_mut_is_obj(obj)) return out;
    out.client_name = mstr(obj, "clientName");
    out.id = mstr(obj, "id", out.client_name);
    if (out.id.empty()) out.id = out.client_name;
    out.client_version = mstr(obj, "clientVersion");
    out.client_name_id = mint(obj, "clientNameId", 0);
    out.user_agent = mstr(obj, "userAgent");
    out.auth = mstr(obj, "auth", "never");
    out.enabled = mbool(obj, "enabled", true);
    out.decipher = mbool(obj, "decipher", false);
    out.sts_v8 = mbool(obj, "stsV8", false);
    if (yyjson_mut_val* ctx = yyjson_mut_obj_get(obj, "context"); yyjson_mut_is_obj(ctx)) {
        size_t len = 0;
        char* raw = yyjson_mut_val_write(ctx, 0, &len);
        if (raw) {
            out.context_json.assign(raw, len);
            std::free(raw);
        }
    }
    return out;
}

}  // namespace

void init() {
    yjson::ReadDoc rd = yjson::ReadDoc::parse(omega_remote_config_default);
    yjson::MutDoc md;
    yyjson_mut_val* root = nullptr;
    int built_in_ver = 0;
    if (yyjson_val* r = rd.root(); yyjson_is_obj(r)) {
        built_in_ver = yjson::get_int(r, "version", 0);
        root = yyjson_val_mut_copy(md.doc, r);
    }
    if (!yyjson_mut_is_obj(root)) root = md.obj();
    md.set_root(root);

    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.built_in_version = built_in_ver;
    s.doc = std::move(md);
}

bool refresh(std::string& error) {
    OMEGA_PROF("cfg.refresh");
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
    yjson::ReadDoc remote = yjson::ReadDoc::parse(res.body);
    yyjson_val* rroot = remote.root();
    if (!yyjson_is_obj(rroot)) {
        error = "remote config: invalid json";
        return false;
    }
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const int remote_ver = yjson::get_int(rroot, "version", 0);
    if (remote_ver > 0 && s.built_in_version > 0 && remote_ver < s.built_in_version) {
        OLOG("remote config: ignoring older version %d (built-in %d)", remote_ver, s.built_in_version);
        return true;
    }
    if (!s.doc.doc) {
        s.doc = yjson::MutDoc();
        s.doc.set_root(s.doc.obj());
    }
    merge_obj(s.doc.doc, yyjson_mut_doc_get_root(s.doc.doc), rroot);
    return true;
}

std::string str(std::initializer_list<const char*> path, const std::string& fallback) {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    yyjson_mut_val* v = lookup(s.doc.doc, path);
    if (!yyjson_mut_is_str(v)) return fallback;
    const char* p = yyjson_mut_get_str(v);
    return p ? std::string(p, yyjson_mut_get_len(v)) : fallback;
}

ClientConfig client(const char* role) {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return parse_client_cfg(lookup(s.doc.doc, {"innertube", role}));
}

std::vector<ClientConfig> player_clients(bool include_disabled) {
    CfgState& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::vector<ClientConfig> out;
    if (yyjson_mut_val* list = lookup(s.doc.doc, {"innertube", "playerClients"}); yyjson_mut_is_arr(list)) {
        yyjson_mut_arr_iter it = yyjson_mut_arr_iter_with(list);
        while (yyjson_mut_val* entry = yyjson_mut_arr_iter_next(&it)) {
            ClientConfig c = parse_client_cfg(entry);
            if (!c.client_name.empty() && (include_disabled || c.enabled)) out.push_back(std::move(c));
        }
        if (!out.empty()) return out;
    }
    ClientConfig primary = parse_client_cfg(lookup(s.doc.doc, {"innertube", "player"}));
    if (!primary.client_name.empty()) out.push_back(std::move(primary));
    ClientConfig fallback = parse_client_cfg(lookup(s.doc.doc, {"innertube", "playerFallback"}));
    if (!fallback.client_name.empty()) {
        fallback.decipher = true;
        fallback.auth = "retry";
        out.push_back(std::move(fallback));
    }
    return out;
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

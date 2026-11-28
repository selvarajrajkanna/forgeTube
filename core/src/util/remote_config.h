#pragma once

#include <initializer_list>
#include <string>

#include <nlohmann/json.hpp>

namespace omega::cfg {

// Runtime parameters that track YouTube changes (InnerTube clients, OAuth fallback, endpoints).
// Layers: built-in default (repo's remote-config.json embedded at build time) < in-memory copy fetched
// from GitHub at startup. No disk cache is kept so app updates and restarts always start clean. Thread-safe.
void init();
inline void init(const std::string&) { init(); }
bool refresh(std::string& error);  // network: fetch the repo's remote-config.json into memory
nlohmann::json snapshot();

std::string str(std::initializer_list<const char*> path, const std::string& fallback = "");
nlohmann::json obj(std::initializer_list<const char*> path);

// User preferences forwarded by the shell (InnerTube hl/gl).
void set_locale(const std::string& language, const std::string& region);
std::string language();
std::string region();

}  // namespace omega::cfg

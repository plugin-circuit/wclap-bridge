#pragma once

#include <string>

namespace wclap_bridge {

inline std::string pluginIdPrefix = "";
inline std::string pluginNamePrefix = "";
inline std::string pluginNameSuffix = "";

inline bool pagesIsolated = false; // main thread

inline size_t maxLogStringLength = 8192;

}; // namespace

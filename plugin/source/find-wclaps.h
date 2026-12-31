#pragma once

#include <filesystem>
#include <string>
#include <vector>

inline bool endsWith(const std::string &str, const std::string &end) {
	if (str.size() < end.size()) return false;
	auto strEnd = str.substr(str.size() - end.size());
	for (auto &c : strEnd) {
		if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
	}
	return strEnd == end;
}

// The WCLAPs in a directory and those below it. Paths are UTF-8, as `wclap_open()` takes them: on Windows a path made
// from a plain string, and `path::string()`, would be in the user's code page, and the latter throws for names that
// page doesn't have.
inline std::vector<std::string> findWclaps(const std::string &directory) {
	std::vector<std::string> found;
	const auto root = std::filesystem::u8path(directory);
	if (!std::filesystem::exists(root)) return found;
	for (auto &entry : std::filesystem::recursive_directory_iterator(root)) {
		const auto utf8 = entry.path().u8string(); // a std::u8string from C++20 on
		const std::string path{utf8.begin(), utf8.end()};
		if (endsWith(path, ".wclap") || endsWith(path, ".wclap.wasm")) found.push_back(path);
	}
	return found;
}

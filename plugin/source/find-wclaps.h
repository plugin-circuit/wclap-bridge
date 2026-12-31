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
// page doesn't have. It doesn't throw: what can't be read or named is left out, and nothing else with it.
inline std::vector<std::string> findWclaps(const std::string &directory) {
	namespace fs = std::filesystem;
	std::vector<std::string> found;
	std::vector<fs::path> folders;
	try {
		folders.push_back(fs::u8path(directory));
	} catch (const std::exception &) { // not UTF-8
	}
	// not a recursive_directory_iterator, which ends at the first folder it can't read
	for (size_t i = 0; i < folders.size(); ++i) {
		std::error_code error;
		for (fs::directory_iterator entry{folders[i], error}, end; !error && entry != end; entry.increment(error)) {
			try {
				// no links, which may go in circles
				std::error_code unknown;
				if (entry->symlink_status(unknown).type() == fs::file_type::directory) folders.push_back(entry->path());
				const auto utf8 = entry->path().u8string(); // a std::u8string from C++20 on
				const std::string path{utf8.begin(), utf8.end()};
				if (endsWith(path, ".wclap") || endsWith(path, ".wclap.wasm")) found.push_back(path);
			} catch (const std::exception &) { // Windows allows names that are no Unicode
			}
		}
	}
	return found;
}

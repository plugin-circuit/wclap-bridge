#pragma once

#include <clap/stream.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace wclap_bridge {

// For messages. Not `<<` with a path or `path::string()`: on Windows these are in the user's code page, and throw for
// names it doesn't have.
inline std::string utf8(const std::filesystem::path &path) {
	const auto text = path.u8string(); // a std::u8string from C++20 on
	return {text.begin(), text.end()};
}

// Writes a file of a WCLAP's web page to the stream
inline bool serveBundleFile(const std::filesystem::path &file, const clap_ostream *ostream) {
	std::ifstream stream{file, std::ios::binary|std::ios::ate};
	if (!stream) {
		std::cerr << "WCLAP: couldn't open file: " << utf8(file) << std::endl;
		return false;
	}

	std::vector<char> buffer;
	auto bufferSize = stream.tellg();
	if (bufferSize > 100*1024*1024) {
		std::cerr << "WCLAP: refused to serve webview UI resource of > 100MB: " << bufferSize << std::endl;
		return false; // This is a webview UI, 100MB max file-size is more than generous
	}
	if (bufferSize >= 0) buffer.resize(size_t(bufferSize)); // we opened at the end, so this is the file size
	stream.seekg(0);
	// Read entire file into memory at once
	if (stream.read(buffer.data(), buffer.size())) {
		size_t index = 0;
		while (index < buffer.size()) {
			auto result = ostream->write(ostream, (const void *)(buffer.data() + index), uint64_t(buffer.size() - index));
			if (result <= 0) {
				std::cerr << "WCLAP: failed to write to stream: " << result << std::endl;
				return false;
			}
			index += result;
		}
		return true;
	}
	std::cerr << "WCLAP: couldn't read file: " << utf8(file) << std::endl;
	return false;
}

}

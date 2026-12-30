// The part of PageView that is the same everywhere: addresses, responses, the script in the page, queued messages.
#pragma once

#include "page-view.h"

#include <map>
#include <string_view>
#include <thread>
#include <utility>

namespace wclap_bridge {

// A valid host name for a plugin id, different for different ids
std::string pageHostName(std::string_view pluginId);
std::string pageMimeType(std::string_view path); // by extension, ignoring ?query and #fragment
std::string encodeBase64(const void *data, size_t size);
bool decodeBase64(std::string_view text, std::vector<unsigned char> &data);

// Request path (percent-encoded, maybe with ?query and #fragment) -> path. Nothing if it could leave its folder.
std::optional<std::string> decodePagePath(std::string_view requestPath);

struct PageResponse {
	int status = 200;
	std::vector<std::pair<std::string, std::string>> headers; // with Content-Type
	std::string contentType;
	std::vector<unsigned char> body;
};

// Shared, so that a callback into the plugin can close the view it came from.
class PageCore : public std::enable_shared_from_this<PageCore> {
public:
	// The pages' origin is `scheme`://<host name><hostSuffix>
	PageCore(PageOptions options, const std::string &scheme, const std::string &hostSuffix);

	const PageOptions options;
	const std::string origin; // of served files
	std::string startUrl;

	bool isServed(std::string_view url) const;    // one of our files
	bool isOwnPage(std::string_view url) const;   // the main frame may show it
	static bool isExternal(std::string_view url); // the default browser may open it

	PageResponse respond(const std::string &url, const std::string &rangeHeader) const;

	// The script for the start of every document. `transport` is a JS expression, an object with
	//   post(text)   to receiveFromScript()
	//   listen(fn)   calls fn(array of base64 messages) from now on
	//   keys         true to hand unused keys over (for web views that keep them)
	static std::string script(const std::string &transport);
	// Text from the script; other frames' has to be refused before
	void receiveFromScript(std::string_view text);

	std::function<void(bool down, int keyCode, int modifiers)> unusedKey; // modifiers: 1 shift, 2 ctrl, 4 alt, 8 repeat
	bool editing = false;                                                 // a text field has the focus

	// For web views that don't download our own files: the name the page gave the link just clicked, or the file's
	bool isDownload(std::string_view url) const; // the link just clicked is one, to this address
	std::string takeDownloadName(std::string_view url);

	bool queue(const void *data, size_t size);
	std::vector<std::string> takeQueue(); // base64
	bool hasQueue() const { return !waiting.empty(); }

	bool closed = false; // set by the view when it goes

private:
	std::string startOrigin, downloadUrl, downloadName;
	std::vector<std::string> waiting;
	size_t waitingSize = 0;
	const std::thread::id thread = std::this_thread::get_id();
};

// Questions to the user that are still open. A web view wants each answered once, also when the page goes.
class PageRequests {
public:
	// For the dialog: takes the answer, the first time only. `close` takes the dialog away if the page goes first.
	template <class Answer>
	std::function<void(Answer)> add(std::function<void(Answer)> answer, std::function<void()> close = {}) {
		const int number = ++last;
		auto done = std::make_shared<bool>(false);
		open[number] = [done, answer, close] {
			if (std::exchange(*done, true)) return;
			answer(Answer{});
			if (close) close();
		};
		return [this, number, done, answer](Answer given) {
			if (std::exchange(*done, true)) return; // or we are gone
			const auto reply = answer;
			open.erase(number);
			reply(std::move(given));
		};
	}
	void cancelAll() {
		for (auto &[_, cancel] : std::exchange(open, {})) cancel();
	}

private:
	std::map<int, std::function<void()>> open;
	int last = 0;
};

} // namespace wclap_bridge

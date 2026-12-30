// The part of PageView that is the same everywhere: addresses, responses, the script in the page, queued messages.
#pragma once

#include "page-view.h"

#include <chrono>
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
	//   events       true to report clicks and unused keys, for web views where our own code doesn't get these
	static std::string script(const std::string &transport);
	static const char *const webView2Transport;
	// Text from the script; other frames' has to be refused before
	void receiveFromScript(std::string_view text);

	std::function<void(bool down, int keyCode, int modifiers)> unusedKey; // modifiers: 1 shift, 2 ctrl, 4 alt, 8 repeat
	std::function<void()> userInput; // a click or key in the page, as the script says
	bool editing = false;            // a text field has the focus

	// For web views that don't download our own files: the name the page gave the link just clicked, or the file's
	bool isDownload(std::string_view url) const; // the link just clicked is one, to this address
	std::string takeDownloadName(std::string_view url);

	bool queue(const void *data, size_t size);
	// base64. Kept until arrived() says that the page has them: resend() puts them back if its process is gone.
	std::vector<std::string> takeQueue();
	bool hasQueue() const { return !waiting.empty(); }
	void arrived() { underway.clear(); }
	void resend();

	bool closed = false; // set by the view when it goes

private:
	std::string startOrigin, downloadUrl, downloadName;
	std::vector<std::string> waiting, underway;
	size_t waitingSize = 0;
	const std::thread::id thread = std::this_thread::get_id();
};

// What a page asks of the user: when it may, and which questions are still open.
//
// A page can make its own clicks, and web views count some of them as the user's. So the views report real input
// (userInput), which a page can't make, and each lets the page ask for one thing: open a link or a file soon after, or
// save something it may have to make first. While a dialog is open there is no other, and after the user has refused
// one it takes new input and a moment. Messages (alert, confirm, prompt) also come without input, but only a few.
class PageRequests {
public:
	using Clock = std::chrono::steady_clock;
	enum class Ask { link, openFiles, save, message };

	static constexpr std::chrono::seconds inputCounts{5}, inputCountsForSaving{60}, pauseAfterRefusal{1};
	static constexpr int messagesPerInput = 3;

	void userInput(Clock::time_point now = Clock::now()) {
		input = now;
		messages = messagesPerInput;
	}
	// Whether the page may ask this now. It counts as asked then.
	bool allows(Ask ask, Clock::time_point now = Clock::now()) {
		if (!open.empty()) return false;
		if (ask == Ask::message) return messages > 0 && messages--;
		const auto counts = ask == Ask::save ? inputCountsForSaving : inputCounts;
		if (!input || now - *input > counts || (refused && now - *refused < pauseAfterRefusal)) return false;
		input.reset();
		return true;
	}
	// The user's answer. Agreeing is input, too: a page may ask "Really?" before it saves.
	void answered(bool agreed, Clock::time_point now = Clock::now()) {
		if (agreed) input = now;
		else {
			input.reset();
			refused = now;
		}
	}

	// A web view wants each question answered once, also when the page goes. Returned for the dialog: takes the answer,
	// the first time only. `close` takes the dialog away if the page goes first. An alert's answer says nothing.
	template <class Answer>
	std::function<void(Answer)> add(
	    std::function<void(Answer)> answer, std::function<void()> close = {}, bool isAlert = false) {
		const int number = ++last;
		auto done = std::make_shared<bool>(false);
		open[number] = [done, answer, close] {
			if (std::exchange(*done, true)) return;
			answer(Answer{});
			if (close) close();
		};
		return [this, number, done, answer, isAlert](Answer given) {
			if (std::exchange(*done, true)) return; // or we are gone
			const auto reply = answer;
			open.erase(number);
			if (!isAlert) answered(says(given));
			reply(std::move(given));
		};
	}
	void cancelAll() {
		for (auto &[_, cancel] : std::exchange(open, {})) cancel();
	}

private:
	std::map<int, std::function<void()>> open;
	int last = 0, messages = messagesPerInput;
	std::optional<Clock::time_point> input, refused; // input: not used yet

	static bool says(const std::filesystem::path &file) { return !file.empty(); }
	static bool says(const PageDialogs::Files &files) { return !files.empty(); }
	static bool says(const std::optional<std::string> &text) { return text.has_value(); }
};

} // namespace wclap_bridge

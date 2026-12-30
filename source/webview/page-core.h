// The part of PageView that is the same everywhere: addresses, responses, the script in the page, queued messages.
#pragma once

#include "page-view.h"

#include <algorithm>
#include <chrono>
#include <deque>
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

// Where a file goes that the user wants at `target`: there, or where a link there leads. Nothing, and why, if that
// isn't a normal file or a new one.
std::optional<std::filesystem::path> pageSaveTarget(const std::filesystem::path &target, std::string &why);
// What a page wants to say, short enough for a dialog
std::string pageDialogText(std::string_view text, size_t most = 2000);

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

	// For web views that don't download our own files: the name the page gave the link, or the file's
	bool isDownload(std::string_view url) const; // one of the links last clicked is one, to this address
	std::string takeDownloadName(std::string_view url);
	std::string notAskedToSave(const std::string &fileName) const; // for the user

	bool queue(const void *data, size_t size);
	// base64. Kept until arrived() says that the page has them: resend() puts them back if its process is gone.
	std::vector<std::string> takeQueue();
	bool hasQueue() const { return !waiting.empty(); }
	void arrived() { underway.clear(); }
	void resend();

	bool closed = false; // set by the view when it goes

private:
	std::string startOrigin;
	std::deque<std::pair<std::string, std::string>> downloads; // links clicked: address, file name
	std::vector<std::string> waiting, underway;
	size_t waitingSize = 0;
	const std::thread::id thread = std::this_thread::get_id();
};

// Files a page made itself (blob:, data:) and had clicked. WebKit loses all but the last of several links clicked at
// once, without a word. So a view notes each here and asks for it again if WebKit doesn't come with it.
class PageDownloads {
public:
	static constexpr int again = 500 /* ms */, tries = 10;

	static bool isOurs(std::string_view url) { return url.rfind("blob:", 0) == 0 || url.rfind("data:", 0) == 0; }
	void clicked(const std::string &url) { wanted.push_back({url, 0}); }
	// WebKit has it and wants to know where to put it. False if we asked for it again and it had come after all.
	bool take(const std::string &url, bool askedAgain) {
		const auto one = std::find_if(wanted.begin(), wanted.end(), [&](const auto &w) { return w.url == url; });
		if (one == wanted.end()) return !askedAgain;
		wanted.erase(one);
		return true;
	}
	bool empty() const { return wanted.empty(); }
	// To be called every `again` ms: those to ask for again, and those that can't be had
	void check(std::vector<std::string> &missing, std::vector<std::string> &lost) {
		for (auto w = wanted.begin(); w != wanted.end();) {
			const bool last = ++w->tried > tries;
			(last ? lost : missing).push_back(w->url);
			w = last ? wanted.erase(w) : w + 1;
		}
	}

private:
	struct Wanted {
		std::string url;
		int tried;
	};
	std::vector<Wanted> wanted;
};

// What a page asks of the user: when it may, and which questions are still open.
//
// A page can make its own clicks, and web views count some of them as the user's. So the views report real input
// (userInput), which a page can't make, and each lets the page ask for something:
// - open one link or file, soon after. Not while a dialog is open, nor right after the user has refused one.
// - save some files, whenever they are ready, one dialog after the other. Cancelling one drops those that wait.
// - a few messages (alert, confirm, prompt), which also come without input.
class PageRequests {
public:
	using Clock = std::chrono::steady_clock;
	enum class Ask { link, openFiles, save, message, alert };

	static constexpr std::chrono::seconds inputCounts{5}, pauseAfterRefusal{1};
	static constexpr int messagesPerInput = 3, savesPerInput = 8;

	void userInput(Clock::time_point now = Clock::now()) {
		input = now;
		messages = messagesPerInput;
		saves = savesPerInput;
		mayNotify = true;
	}
	// Whether the page may ask this now, for all but saving. It counts as asked then.
	bool allows(Ask ask, Clock::time_point now = Clock::now()) {
		if (!open.empty()) return false;
		if (ask == Ask::message || ask == Ask::alert) return messages > 0 && messages--;
		if (!input || now - *input > inputCounts || (refused && now - *refused < pauseAfterRefusal)) return false;
		input.reset();
		return true;
	}
	// `show` asks where to save, once no dialog is open; `drop` comes instead if the user cancels one before it. False
	// if the page may not ask: the user should hear of it, through notify().
	bool save(std::function<void()> show, std::function<void()> drop) {
		if (saves <= 0) return false;
		--saves;
		waiting.push_back({std::move(show), std::move(drop)});
		next();
		return true;
	}
	// `show` tells the user something, once no dialog is open.
	void tell(std::function<void()> show) {
		waiting.push_back({std::move(show), {}});
		next();
	}
	// The same for what a page can bring about: once for each input, so that it can't make us nag.
	void notify(std::function<void()> show) {
		if (std::exchange(mayNotify, false)) tell(std::move(show));
	}

	// A web view wants each question answered once, also when the page goes. Returned for the dialog: takes the answer,
	// the first time only. `close` takes the dialog away if the page goes first.
	template <class Answer>
	std::function<void(Answer)> add(Ask ask, std::function<void(Answer)> answer, std::function<void()> close = {}) {
		const int number = ++last;
		auto done = std::make_shared<bool>(false);
		open[number] = [done, answer, close] {
			if (std::exchange(*done, true)) return;
			answer(Answer{});
			if (close) close();
		};
		return [this, number, done, answer, ask, here = std::weak_ptr<int>{alive}](Answer given) {
			if (std::exchange(*done, true)) return; // or we are gone
			const auto reply = answer;
			const auto stillHere = here;
			open.erase(number);
			const auto dropped = answered(ask, says(given));
			reply(std::move(given)); // may close the view, and us with it
			for (const auto &question : dropped) question.drop();
			if (!stillHere.expired()) next();
		};
	}
	void cancelAll() {
		alive.reset();
		for (auto &[_, cancel] : std::exchange(open, {})) cancel();
		for (const auto &question : std::exchange(waiting, {}))
			if (question.drop) question.drop();
	}

private:
	struct Question {
		std::function<void()> show, drop; // drop: only for saving
	};
	std::map<int, std::function<void()>> open;
	std::deque<Question> waiting;
	std::shared_ptr<int> alive = std::make_shared<int>();
	int last = 0, messages = messagesPerInput, saves = 0;
	bool mayNotify = true;
	std::optional<Clock::time_point> input, refused; // input: not used yet

	void next() {
		const std::weak_ptr<int> here = alive;
		while (!here.expired() && open.empty() && !waiting.empty()) {
			const auto question = std::move(waiting.front());
			waiting.pop_front();
			question.show();
		}
	}
	// Agreeing is input, too: a page may ask "Really?" first. Returns the questions that the answer settles.
	std::vector<Question> answered(Ask ask, bool agreed) {
		std::vector<Question> dropped;
		if (ask == Ask::alert) return dropped; // closing it says nothing
		if (!agreed) refused = Clock::now();
		if (ask != Ask::save) {
			input.reset();
			if (agreed) input = Clock::now();
			if (agreed && !saves) saves = 1;
		} else if (!agreed) {
			saves = 0;
			std::deque<Question> others;
			for (auto &question : std::exchange(waiting, {})) {
				if (question.drop) dropped.push_back(std::move(question));
				else others.push_back(std::move(question));
			}
			waiting = std::move(others);
		}
		return dropped;
	}

	static bool says(const std::filesystem::path &file) { return !file.empty(); }
	static bool says(const PageDialogs::Files &files) { return !files.empty(); }
	static bool says(const std::optional<std::string> &text) { return text.has_value(); }
};

} // namespace wclap_bridge

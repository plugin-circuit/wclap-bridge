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

// A page's name for a file, made harmless: no folders, nothing hidden or invisible, valid on every system. May be
// empty.
std::string pageFileName(std::string_view name);

// An address a page gave us: known again without keeping it, as data: ones can be as large as the file
struct PageAddress {
	size_t size, hash;
	explicit PageAddress(std::string_view url) : size(url.size()), hash(std::hash<std::string_view>{}(url)) {}
	bool operator==(const PageAddress &other) const { return size == other.size && hash == other.hash; }
};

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
	std::function<void(bool ends)> userInput; // a click or key in the page, as the script says
	bool editing = false;                     // a text field has the focus

	// For web views that don't download our own files: the name the page gave the link, or the file's
	bool isDownload(std::string_view url) const; // one of the links last clicked is one, to this address
	std::string takeDownloadName(std::string_view url, std::string_view suggested = {}); // for a file dialog
	std::string notAskedToSave(const std::string &fileName, int more) const; // for the user, with `more` other files
	bool notice(const std::string &text) const; // see PageDialogs::notice. False: the system has to show it

	bool queue(const void *data, size_t size);
	// base64. Kept until arrived() says that the page has them: resend() puts them back if its process is gone.
	std::vector<std::string> takeQueue();
	bool hasQueue() const { return !waiting.empty(); }
	void arrived() { underway.clear(); }
	void resend();

	bool closed = false; // set by the view when it goes

private:
	std::string startOrigin;
	static constexpr size_t kMostNames = 64;
	std::deque<std::pair<PageAddress, std::string>> downloads; // links clicked: address, file name
	std::vector<std::string> waiting, underway;
	size_t waitingSize = 0;
	const std::thread::id thread = std::this_thread::get_id();
};

// Files a page made itself (blob:, data:) and had clicked. WebKit loses all but the last of several links clicked at
// once, without a word. So a view notes each here and asks for it again if WebKit doesn't come with it. Only as many as
// the page may save (PageRequests::savesLeft), or it could fill the memory with them.
class PageDownloads {
public:
	static constexpr int again = 500 /* ms */, tries = 10;
	static constexpr size_t longest = 1 << 20; // of an address to be asked for again

	static bool isOurs(std::string_view url) { return url.rfind("blob:", 0) == 0 || url.rfind("data:", 0) == 0; }
	void clicked(const std::string &url, const std::string &name) {
		wanted.push_back({PageAddress{url}, url.size() <= longest ? url : "", name, 0});
	}
	// WebKit has it and wants to know where to put it: its name, or `other` for one that isn't noted here. Nothing if
	// we asked for it again and it had come after all.
	std::optional<std::string> take(std::string_view url, bool askedAgain, const std::string &other) {
		const PageAddress address{url};
		const auto one =
		    std::find_if(wanted.begin(), wanted.end(), [&](const auto &w) { return w.address == address; });
		if (one == wanted.end()) return askedAgain ? std::optional<std::string>{} : other;
		const auto name = one->name;
		wanted.erase(one);
		return name;
	}
	bool has(std::string_view url) const {
		const PageAddress address{url};
		return std::any_of(wanted.begin(), wanted.end(), [&](const auto &w) { return w.address == address; });
	}
	int count() const { return int(wanted.size()); }
	void clear() { wanted.clear(); }
	// To be called every `again` ms: addresses to ask for again, and names of those that can't be had
	void check(std::vector<std::string> &missing, std::vector<std::string> &lost) {
		for (auto w = wanted.begin(); w != wanted.end();) {
			if (++w->tried <= tries) {
				if (!w->url.empty()) missing.push_back(w->url);
				++w;
			} else {
				lost.push_back(w->name);
				w = wanted.erase(w);
			}
		}
	}

private:
	struct Wanted {
		PageAddress address;
		std::string url, name; // url: empty if too long
		int tried;
	};
	std::vector<Wanted> wanted;
};

// What a page asks of the user: when it may, and which questions are still open.
//
// A page can make its own clicks, and web views count some of them as the user's. So the views report real input
// (userInput), which a page can't make, and each lets the page ask for something:
// - open one link or file, soon after. Not while a dialog is open, nor right after the user has refused one.
// - save some files, within a minute (it may have to make them first), one dialog after the other. Cancelling one drops
//   those that wait. What it may not save the user hears of, once for each input.
// - a few messages (alert, confirm, prompt), which also come without input.
class PageRequests {
public:
	using Clock = std::chrono::steady_clock;
	enum class Ask { link, openFiles, save, message, alert };

	static constexpr std::chrono::seconds inputCounts{5}, inputCountsForSaving{60}, pauseAfterRefusal{1};
	static constexpr int messagesPerInput = 3, savesPerInput = 8;

	std::function<void()> savingCancelled; // by the user: what isn't here yet needn't come

	// A key or button is pressed
	void userInput(Clock::time_point now = Clock::now()) {
		input = now;
		messages = messagesPerInput;
		mayNotify = true;
		if (isSaving) return; // it belongs to the dialog, or comes too early for another
		saves = savesPerInput;
		savesUntil = now + inputCountsForSaving;
	}
	// The button is released, which is when a page gets its click: the same input, however long it took
	void userInputEnds(Clock::time_point now = Clock::now()) {
		if (input) input = now;
		if (!isSaving) savesUntil = now + inputCountsForSaving;
	}
	// Whether the page may ask this now, for all but saving. It counts as asked then.
	bool allows(Ask ask, Clock::time_point now = Clock::now()) {
		if (!open.empty()) return false;
		if (ask == Ask::message || ask == Ask::alert) return messages > 0 && messages--;
		if (!input || now - *input > inputCounts || (refused && now - *refused < pauseAfterRefusal)) return false;
		input.reset();
		return true;
	}
	// How many files the page may save now
	int savesLeft(Clock::time_point now = Clock::now()) const {
		if (savingRefused && now - *savingRefused < pauseAfterRefusal) return 0;
		if (!isSaving && now > savesUntil) return 0;
		const auto wait = std::count_if(waiting.begin(), waiting.end(), [](const auto &q) { return bool(q.drop); });
		return std::min(saves, savesPerInput - int(wait));
	}
	// `show` asks where to save, once no dialog is open; `drop` comes instead if the user cancels one before it. False
	// if the page may not ask: the user should hear of it, see refuse().
	bool save(std::function<void()> show, std::function<void()> drop, Clock::time_point now = Clock::now()) {
		if (savesLeft(now) <= 0) return false;
		--saves;
		waiting.push_back({std::move(show), std::move(drop)});
		next();
		return true;
	}
	// A file that isn't saved. The view is to tell() the user of all of them a moment later, when takeRefused() has the
	// first one's name and how many more there are. Once for each input, so that a page can't make us nag.
	void refuse(const std::string &name) {
		if (!refusedFiles && !std::exchange(mayNotify, false)) return;
		if (!refusedFiles++) refusedName = name;
	}
	bool hasRefused() const { return refusedFiles > 0 && !tellsRefused; }
	void tellRefused(std::function<void(const std::string &name, int more)> show) {
		tellsRefused = true;
		tell([this, show] {
			tellsRefused = false;
			const int files = std::exchange(refusedFiles, 0);
			if (files) show(std::exchange(refusedName, {}), files - 1); // else the user has cancelled saving
		});
	}
	// `show` tells the user something, once no dialog is open.
	void tell(std::function<void()> show) {
		waiting.push_back({std::move(show), {}});
		next();
	}
	// A web view wants each question answered once, also when the page goes. Returned for the dialog: takes the answer,
	// the first time only. `close` takes the dialog away if the page goes first.
	template <class Answer>
	std::function<void(Answer)> add(Ask ask, std::function<void(Answer)> answer, std::function<void()> close = {}) {
		const int number = ++last;
		if (ask == Ask::save) isSaving = true;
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
			if (ask == Ask::save) isSaving = false;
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
	int refusedFiles = 0;
	std::string refusedName; // the first one's
	bool mayNotify = true, tellsRefused = false, isSaving = false;
	Clock::time_point savesUntil{};
	std::optional<Clock::time_point> input, refused, savingRefused; // input: not used yet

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
		const auto now = Clock::now();
		if (!agreed) refused = now;
		if (ask != Ask::save) {
			input.reset();
			if (!agreed) return dropped;
			input = now;
			if (now > savesUntil) saves = 0;
			saves = std::max(saves, 1);
			savesUntil = now + inputCountsForSaving;
		} else if (agreed) {
			savesUntil = now + inputCountsForSaving; // for the other files
		} else {
			savingRefused = now;
			saves = refusedFiles = 0;
			mayNotify = false;
			std::deque<Question> others;
			for (auto &question : std::exchange(waiting, {})) {
				if (question.drop) dropped.push_back(std::move(question));
				else others.push_back(std::move(question));
			}
			waiting = std::move(others);
			if (savingCancelled) savingCancelled();
		}
		return dropped;
	}

	static bool says(const std::filesystem::path &file) { return !file.empty(); }
	static bool says(const PageDialogs::Files &files) { return !files.empty(); }
	static bool says(const std::optional<std::string> &text) { return text.has_value(); }
};

} // namespace wclap_bridge

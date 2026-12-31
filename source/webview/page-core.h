// The part of PageView that is the same everywhere: addresses, responses, the script in the page, queued messages.
#pragma once

#include "page-view.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <optional>
#include <set>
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

// Whether the page in the view is still the start page, for WebView2, which calls each data: page about:blank. It gives
// every navigation a number, and tells when one starts and when its document comes.
class PageVisit {
public:
	void open() { isOurs = true; } // the view goes to the start page
	void starts(uint64_t number, std::string_view url) {
		const PageAddress address{url};
		if (std::exchange(isOurs, false)) start = address;
		if (start && *start == address) startNumber = number; // also when the page loads itself again
	}
	void loads(uint64_t number) { isStart = startNumber == number; }
	bool isStartPage() const { return isStart; }

private:
	bool isOurs = false, isStart = false;
	std::optional<PageAddress> start;
	std::optional<uint64_t> startNumber;
};

// Shared, so that a callback into the plugin can close the view it came from.
class PageCore : public std::enable_shared_from_this<PageCore> {
public:
	// The pages' origin is `scheme`://<host name><hostSuffix>
	PageCore(PageOptions options, const std::string &scheme, const std::string &hostSuffix);

	const PageOptions options;
	const std::string origin; // of served files
	std::string startUrl;

	bool isServed(std::string_view url) const;  // one of our files
	bool isOwnPage(std::string_view url) const; // the main frame may show it
	// The same, but of data: pages only the start page. For web views that leave its address as it is.
	bool isOwnExactPage(std::string_view url) const;
	// Whether a message or question is from our page, by the address WebView2 gives for it
	bool isOwnMessage(std::string_view source, const PageVisit &visit) const;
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
	// For the user, with `more` other files; `cancelled`: they went with one that the user has cancelled
	std::string notAskedToSave(const std::string &fileName, int more, bool cancelled) const;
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

// A file the page wants to save, and the click it is taken to be from (PageRequests::claim); 0: none yet. Not sure if
// it may be another click's.
struct PageFile {
	std::string name;
	int click = 0;
	bool isSure = false;
};

// Files a page made itself (blob:, data:) and had clicked. WebKit loses all but the last of several links clicked at
// once, without a word. So a view notes each here and asks for it again if WebKit doesn't come with it. Only as many as
// the page may save (PageRequests::savesLeft), or it could fill the memory with them.
class PageDownloads {
public:
	static constexpr int again = 500 /* ms */, tries = 10;
	static constexpr size_t longest = 1 << 20; // of an address to be asked for again

	static bool isOurs(std::string_view url) { return url.rfind("blob:", 0) == 0 || url.rfind("data:", 0) == 0; }
	void clicked(const std::string &url, const PageFile &file) {
		wanted.push_back({PageAddress{url}, url.size() <= longest ? url : "", file, 0});
	}
	// WebKit has it and wants to know where to put it: which it is, or `other` for one that isn't noted here. Nothing
	// if it has come already, by itself or because we asked for it again, or isn't wanted any more.
	std::optional<PageFile> take(std::string_view url, bool askedAgain, const PageFile &other) {
		const PageAddress address{url};
		const auto one =
		    std::find_if(wanted.begin(), wanted.end(), [&](const auto &w) { return w.address == address; });
		if (one == wanted.end()) {
			if (askedAgain) return {};
			const auto late = std::find(done.begin(), done.end(), address);
			if (late == done.end()) return other;
			done.erase(late);
			return {};
		}
		const auto file = one->file;
		if (askedAgain) isDone(address);
		wanted.erase(one);
		return file;
	}
	bool has(std::string_view url) const {
		const PageAddress address{url};
		return std::any_of(wanted.begin(), wanted.end(), [&](const auto &w) { return w.address == address; });
	}
	int count() const { return int(wanted.size()); }
	// Returns the names of those that may be another click's
	std::vector<std::string> drop(int click) {
		std::vector<std::string> unsure;
		for (auto w = wanted.begin(); w != wanted.end();) {
			if (w->file.click != click) {
				++w;
				continue;
			}
			if (!w->file.isSure) unsure.push_back(w->file.name);
			isDone(w->address);
			w = wanted.erase(w);
		}
		return unsure;
	}
	// To be called every `again` ms: addresses to ask for again, and names of those that can't be had
	void check(std::vector<std::string> &missing, std::vector<std::string> &lost) {
		for (auto w = wanted.begin(); w != wanted.end();) {
			if (++w->tried <= tries) {
				if (!w->url.empty()) missing.push_back(w->url);
				++w;
			} else {
				lost.push_back(w->file.name);
				isDone(w->address);
				w = wanted.erase(w);
			}
		}
	}

private:
	struct Wanted {
		PageAddress address;
		std::string url; // empty if too long
		PageFile file;
		int tried;
	};
	std::vector<Wanted> wanted;
	// Settled before the click's own download came, which may be slow rather than lost
	std::deque<PageAddress> done;
	void isDone(const PageAddress &address) {
		done.push_back(address);
		if (done.size() > 64) done.pop_front();
	}
};

// A file on its way to where the user wants it, from the answer to the dialog until it is there. Of two for one place
// the one chosen last stays, whichever is complete first. Main thread.
class PageSave {
public:
	explicit PageSave(std::filesystem::path place) : target(std::move(place)) { underway.push_back(this); }
	~PageSave() { underway.erase(std::find(underway.begin(), underway.end(), this)); }
	PageSave(const PageSave &) = delete;
	PageSave &operator=(const PageSave &) = delete;

	const std::filesystem::path target;
	bool isReplaced() const { return replaced; } // one chosen later is there already: this one isn't wanted any more
	void isThere() {
		for (auto *other : underway) {
			if (other == this) return;
			std::error_code ignored; // equivalent: names may differ in case
			if (other->target == target || std::filesystem::equivalent(other->target, target, ignored))
				other->replaced = true;
		}
	}

private:
	bool replaced = false;
	static inline std::vector<PageSave *> underway; // in the order they were chosen
};

// Keys for the host, with web views that show the page each press first, and give it back (the same event) if the page
// didn't use it. They don't do that with releases: a release goes to whoever got the press. A slow page may give the
// press back only after the key was released, then the release waits for it. `Event` can be compared.
template <class Event>
class PageKeys {
public:
	// Whether the web view gives this one back
	bool isBack(const Event &press) const {
		return std::any_of(presses.begin(), presses.end(), [&](const auto &p) { return p.event == press; });
	}
	void press(int key, Event event) {
		presses.push_back({key, std::move(event), {}});
		if (presses.size() > kMost) presses.pop_front();
	}
	// The host gets this press. Returns the release it gets right after it, if there was one.
	std::optional<Event> back(const Event &press) {
		const auto found =
		    std::find_if(presses.begin(), presses.end(), [&](const auto &p) { return p.event == press; });
		if (found == presses.end()) return {};
		const int key = found->key;
		auto release = std::move(found->release);
		presses.erase(presses.begin(), found + 1); // the page used those before it: they come back in order
		if (!release) host.insert(key);
		return release;
	}
	// Whether the host gets the release now
	bool release(int key, Event event) {
		const auto last = std::find_if(presses.rbegin(), presses.rend(), [&](const auto &p) { return p.key == key; });
		if (last != presses.rend() && !last->release) last->release = std::move(event);
		return host.erase(key) > 0;
	}

private:
	struct Press {
		int key;
		Event event;
		std::optional<Event> release;
	};
	static constexpr size_t kMost = 64; // the page may use them all
	std::deque<Press> presses;          // the web view hasn't given back
	std::set<int> host;                 // pressed ones the host got
};

// What a page asks of the user: when it may, and which questions are still open.
//
// A page can make its own clicks, and web views count some of them as the user's. So the views report real input
// (userInput), which a page can't make, and each lets the page ask for something:
// - open one link or file, soon after. Not while a dialog is open, nor right after the user has refused one.
// - save some files, within a minute (it may have to make them first), one dialog after the other. Each click
//   allows some, and cancelling one drops the others of that click. Which click a file is from no web view says: it is
//   taken to be the last one that still may. If it can be another's, too, it isn't dropped without a word. What isn't
//   saved the user hears of, but not all the time.
// - a few messages (alert, confirm, prompt), which also come without input.
class PageRequests {
public:
	using Clock = std::chrono::steady_clock;
	enum class Ask { link, openFiles, save, message, alert };

	static constexpr std::chrono::seconds inputCounts{5}, inputCountsForSaving{60}, pauseAfterRefusal{1};
	static constexpr std::chrono::seconds betweenNotices{5}; // twice as long each time without input
	static constexpr int messagesPerInput = 3, savesPerInput = 8, clicksKept = 3;

	// By the user: what isn't here yet of that click needn't come. Returns those of them that aren't sure.
	std::function<std::vector<std::string>(int click)> savingCancelled;

	// A key or button is pressed
	void userInput(Clock::time_point now = Clock::now()) {
		input = now;
		messages = messagesPerInput;
		noticePause = betweenNotices;
		mayNotify = std::min(mayNotify, noticeClosed + noticePause);
		allowSaving(savesPerInput, now);
	}
	// The button is released, which is when a page gets its click: the same input, however long it took
	void userInputEnds(Clock::time_point now = Clock::now()) {
		if (input) input = now;
		if (!clicks.empty()) clicks.back().until = now + inputCountsForSaving;
	}
	// Whether the page may ask this now, for all but saving. It counts as asked then.
	bool allows(Ask ask, Clock::time_point now = Clock::now()) {
		if (!open.empty()) return false;
		if (ask == Ask::message || ask == Ask::alert) return messages > 0 && messages--;
		if (!input || now - *input > inputCounts || (refused && now - *refused < pauseAfterRefusal)) return false;
		input.reset();
		return true;
	}
	// How many files the page may save now, besides `others` that are claimed and not here yet
	int savesLeft(int others = 0, Clock::time_point now = Clock::now()) const {
		if (savingRefused && now - *savingRefused < pauseAfterRefusal) return 0;
		int left = 0;
		for (const auto &click : clicks)
			if (allows(click, now)) left += click.saves;
		const auto wait = std::count_if(waiting.begin(), waiting.end(), [](const auto &q) { return bool(q.drop); });
		return std::max(0, std::min(left, savesPerInput - int(wait) - (asking ? 1 : 0) - others));
	}
	// Takes one of them, for saveFor(). Without a click if the page may not: then the user should hear of it, see
	// refuse().
	PageFile claim(const std::string &name, int others = 0, Clock::time_point now = Clock::now()) {
		if (!savesLeft(others, now)) return {name};
		const auto click = std::find_if(clicks.rbegin(), clicks.rend(), [&](const auto &c) { return allows(c, now); });
		--click->saves;
		return {name, click->number, clicks.size() == 1};
	}
	// `show` asks where to save, once no dialog is open; `drop` comes instead if the user cancels one of the same click
	// before it.
	void saveFor(const PageFile &file, std::function<void()> show, std::function<void()> drop) {
		waiting.push_back({std::move(show), std::move(drop), file});
		next();
	}
	bool save(const std::string &name, std::function<void()> show, std::function<void()> drop,
	    Clock::time_point now = Clock::now()) {
		const auto file = claim(name, 0, now);
		if (file.click) saveFor(file, std::move(show), std::move(drop));
		return file.click;
	}
	// A file that isn't saved. While there are any, the view asks hasRefused() every now and then, and if so, calls
	// tellRefused(), whose `show` gets the first one's name, how many more there are, and whether all are missing
	// because the user has cancelled one.
	void refuse(const std::string &name, Clock::time_point now = Clock::now()) {
		// Of which click it is matters if the user cancels that one: then it needs no message
		const bool isSure = clicks.size() == 1;
		const bool wasCancelled = !clicks.empty() && clicks.back().isCancelled && now <= clicks.back().until;
		if (isSure && wasCancelled) return;
		const bool isPause = savingRefused && now - *savingRefused < pauseAfterRefusal;
		addRefused(name, isSure ? clicks.back().number : 0, wasCancelled || isPause);
	}
	bool waitsRefused() const { return refusedFiles > 0; }
	bool hasRefused(Clock::time_point now = Clock::now()) const {
		return refusedFiles > 0 && !tellsRefused && now >= mayNotify;
	}
	// It returns whether we hear when the user closes the message, as an answer to Ask::alert.
	void tellRefused(std::function<bool(const std::string &name, int more, bool cancelled)> show) {
		tellsRefused = true;
		tell([this, show] {
			const int files = std::exchange(refusedFiles, 0);
			if (!files) { // the user has cancelled them meanwhile
				tellsRefused = false;
				return;
			}
			const std::weak_ptr<int> here = alive;
			showsNotice = true;
			if (show(std::exchange(refusedName, {}), files - 1, refusedByCancel) || here.expired()) return;
			// nobody tells us when it is closed, and they would pile up: no more until there is input
			closedNotice();
			mayNotify = Clock::time_point::max();
		});
	}
	// `show` tells the user something, once no dialog is open; `leave` does if the page goes before that.
	void tell(std::function<void()> show, std::function<void()> leave = {}) {
		waiting.push_back({std::move(show), {}, {}, std::move(leave)});
		next();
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
	// The page goes. `leave` tells of the refused files that nobody was told of, like `show` of tellRefused(). Not if a
	// page without input has had its message: it would get another one with each view.
	void cancelAll(const std::function<void(const std::string &name, int more, bool cancelled)> &leave = {}) {
		alive.reset();
		for (auto &[_, cancel] : std::exchange(open, {})) cancel();
		for (const auto &question : std::exchange(waiting, {})) {
			if (question.drop) question.drop();
			else if (question.leave) question.leave();
		}
		const int files = std::exchange(refusedFiles, 0);
		if (files && leave && mayNotify != Clock::time_point::max())
			leave(std::exchange(refusedName, {}), files - 1, refusedByCancel);
	}

private:
	struct Question {
		std::function<void()> show, drop; // drop: only for saving
		PageFile file;
		std::function<void()> leave = {};
	};
	struct Click {
		int number, saves;
		Clock::time_point until;
		bool isCancelled; // no more dialogs
	};
	std::map<int, std::function<void()>> open;
	std::deque<Question> waiting;
	std::shared_ptr<int> alive = std::make_shared<int>();
	int last = 0, messages = messagesPerInput;
	std::deque<Click> clicks; // the last ones
	int lastClick = 0;
	int asking = 0; // the click whose save dialog is open
	bool askingIsSure = false;
	int refusedFiles = 0, refusedClick = 0;
	std::string refusedName;      // the first one's
	bool refusedByCancel = false; // all of them
	bool tellsRefused = false, showsNotice = false;
	Clock::time_point mayNotify{}, noticeClosed{};
	Clock::duration noticePause = betweenNotices;
	std::optional<Clock::time_point> input, refused, savingRefused; // input: not used yet

	void allowSaving(int saves, Clock::time_point now) {
		clicks.push_back({++lastClick, saves, now + inputCountsForSaving, false});
		if (clicks.size() > size_t(clicksKept)) clicks.pop_front();
	}
	void addRefused(const std::string &name, int click, bool cancelled) {
		if (!refusedFiles++) {
			refusedName = name;
			refusedClick = click;
			refusedByCancel = cancelled;
			return;
		}
		if (refusedClick != click) refusedClick = 0;
		refusedByCancel = refusedByCancel && cancelled;
	}
	bool allows(const Click &click, Clock::time_point now) const {
		return click.saves > 0 && !click.isCancelled && (now <= click.until || click.number == asking);
	}
	void closedNotice() {
		if (!std::exchange(showsNotice, false)) return;
		tellsRefused = false;
		noticeClosed = Clock::now();
		mayNotify = noticeClosed + noticePause;
		noticePause = std::min<Clock::duration>(noticePause * 2, std::chrono::hours{1});
	}

	void next() {
		const std::weak_ptr<int> here = alive;
		while (!here.expired() && open.empty() && !waiting.empty()) {
			const auto question = std::move(waiting.front());
			waiting.pop_front();
			asking = question.file.click;
			askingIsSure = question.file.isSure;
			question.show();
		}
	}
	// Agreeing is input, too: a page may ask "Really?" first. Returns the questions that the answer settles.
	std::vector<Question> answered(Ask ask, bool agreed) {
		std::vector<Question> dropped;
		if (ask == Ask::alert) { // closing it says nothing
			closedNotice();
			return dropped;
		}
		const auto now = Clock::now();
		if (!agreed) refused = now;
		if (ask != Ask::save) {
			input.reset();
			if (!agreed) return dropped;
			input = now;
			const auto click =
			    std::find_if(clicks.rbegin(), clicks.rend(), [&](const auto &c) { return allows(c, now); });
			if (click != clicks.rend()) click->until = now + inputCountsForSaving;
			else allowSaving(1, now);
			return dropped;
		}
		const int number = std::exchange(asking, 0);
		for (auto &click : clicks) {
			if (click.number != number) continue;
			if (agreed) click.until = now + inputCountsForSaving; // for its other files
			else click.isCancelled = true;
		}
		if (agreed) return dropped;
		savingRefused = now;
		if (askingIsSure && refusedClick == number) refusedFiles = 0;
		std::deque<Question> others;
		for (auto &question : std::exchange(waiting, {})) {
			if (question.drop && question.file.click == number) dropped.push_back(std::move(question));
			else others.push_back(std::move(question));
		}
		waiting = std::move(others);
		for (const auto &question : dropped)
			if (!question.file.isSure) addRefused(question.file.name, 0, true);
		if (savingCancelled)
			for (const auto &name : savingCancelled(number)) addRefused(name, 0, true);
		return dropped;
	}

	static bool says(const std::filesystem::path &file) { return !file.empty(); }
	static bool says(const PageDialogs::Files &files) { return !files.empty(); }
	static bool says(const std::optional<std::string> &text) { return text.has_value(); }
};

} // namespace wclap_bridge

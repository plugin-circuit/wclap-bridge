// Opens pages in PageViews and checks what they can do, from inside the pages. See harness.h.
#include "harness.h"
#include "page-core.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>

using namespace wclap_bridge;
namespace fs = std::filesystem;

namespace {

int passed = 0, failed = 0, skipped = 0;
double seconds() { // since the start, to find what a slow machine waited for
	static const auto start = std::chrono::steady_clock::now();
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
void check(bool ok, const std::string &what, const std::string &got = {}) {
	++(ok ? passed : failed);
	if (!ok || std::getenv("VERBOSE"))
		std::printf(
		    "%s %s%s%s\n", ok ? "ok  " : "FAIL", what.c_str(), got.empty() ? "" : ": ", got.substr(0, 300).c_str());
	if (!ok) std::printf("     at %.1f s\n", seconds());
	std::fflush(stdout);
}
void same(const std::string &got, const std::string &wanted, const std::string &what) {
	check(got == wanted, what, got == wanted ? got : "got \"" + got + "\", not \"" + wanted + "\"");
}
void skip(const std::string &what) {
	++skipped;
	std::printf("skip %s\n", what.c_str());
}

bool waitFor(const std::function<bool()> &done, int milliseconds = 20000) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
	while (!done()) {
		if (std::chrono::steady_clock::now() > end) return false;
		harness::pump(5);
	}
	return true;
}

// A page that answers: run(js) sends code to it as a message, with a number, and waits for the text it sends back with
// the same number
const char *const kPage = R"html(<!doctype html><title>test</title><body><script>
const say = (text) => window.parent.postMessage(new TextEncoder().encode(text), '*')
const received = []
window.addEventListener('message', async (event) => {
	if (!(event.data instanceof ArrayBuffer)) return
	const text = new TextDecoder().decode(event.data)
	if (!text.startsWith('run')) return received.push(event)
	const at = text.indexOf(':'), number = text.slice(3, at)
	try { say(number + '=' + await eval(text.slice(at + 1))) } catch (e) { say(number + '=error ' + e) }
})
say('hello')
</script>)html";

struct Page {
	std::map<std::string, std::string> files{{"/index.html", kPage}};
	std::vector<std::string> requests, messages;
	std::shared_ptr<std::vector<std::string>> notices = std::make_shared<std::vector<std::string>>();
	std::function<void(const std::string &)> onMessage;
	PageOptions options;
	std::unique_ptr<PageView> view;

	explicit Page(const std::string &id = "com.example.test", const std::string &start = "/index.html") {
		options.pluginId = id;
		options.start = start;
		options.dialogs.notice = [told = notices](const std::string &text) { told->push_back(text); };
		options.fetch = [this](const std::string &path) -> std::optional<PageResource> {
			requests.push_back(path);
			const auto decoded = decodePagePath(path);
			const auto file = decoded ? files.find(*decoded) : files.end();
			if (file == files.end()) return {};
			return PageResource{{file->second.begin(), file->second.end()}, ""};
		};
		options.receive = [this](const unsigned char *data, size_t size) {
			messages.emplace_back(reinterpret_cast<const char *>(data), size);
			if (onMessage) onMessage(messages.back());
		};
	}
	Page(const Page &) = delete;

	bool open(const std::string &hello = "hello") {
		view = PageView::create(options);
		return view && waitFor([&] { return has(hello); });
	}
	bool has(const std::string &message) const {
		return std::find(messages.begin(), messages.end(), message) != messages.end();
	}
	bool send(const std::string &data) { return view->send(data.data(), data.size()); }
	std::string answer(const std::string &number = "") {
		std::string text = "(no answer)";
		waitFor([&] {
			for (auto m = messages.begin(); m != messages.end();) {
				const auto end = m->find('=');
				if (end == std::string::npos || m->find_first_not_of("0123456789") != end) {
					++m;
					continue;
				}
				const auto of = m->substr(0, end), got = m->substr(end + 1);
				m = messages.erase(m);
				if (of == number) {
					text = got;
					return true;
				}
				std::printf("     %.1f s: nobody waits for \"%s\" (%s, now %s)\n", seconds(),
				    got.substr(0, 100).c_str(), of.empty() ? "a click's" : of.c_str(), number.c_str());
			}
			return false;
		});
		return text;
	}
	int runs = 0;
	std::string run(const std::string &js) {
		const auto number = std::to_string(++runs);
		send("run" + number + ":" + js);
		const auto text = answer(number);
		if (text == "(no answer)")
			std::printf(
			    "     %.1f s: no answer in time to %s: %s\n", seconds(), number.c_str(), js.substr(0, 200).c_str());
		return text;
	}
	void clickOnly(const std::string &js) {
		harness::input(*view);
		harness::run(*view, js);
	}
	std::string click(const std::string &js) { // js says its result
		clickOnly(js);
		return answer();
	}
};

std::string replaced(std::string text, const std::string &what, const std::string &with) {
	return text.replace(text.find(what), what.size(), with);
}

fs::path temporary;

void testCore() {
	same(pageHostName("com.example.gain-2"), "com.example.gain-2", "plain id is the host name");
	check(pageHostName("Com.example") != pageHostName("com.example"), "case makes another host");
	check(pageHostName("a b") != pageHostName("a_b"), "replaced characters make another host");
	for (const auto *id : {"", "...", "-", "a..b",
	         "\xc3\xbc"
	         "ber/plug:in",
	         "x?y#z@evil.com:80"}) {
		const auto host = pageHostName(id);
		check(!host.empty() && host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") == std::string::npos &&
		          host.find("..") == std::string::npos,
		    std::string("valid host for \"") + id + "\"", host);
	}
	check(pageHostName(std::string(500, 'a')).size() < 254, "long id");

	std::string bytes;
	bool codes = true;
	for (int i = 0; i < 300; ++i) {
		std::vector<unsigned char> back;
		codes = codes && decodeBase64(encodeBase64(bytes.data(), bytes.size()), back) &&
		        std::string(back.begin(), back.end()) == bytes;
		bytes += char(i * 7);
	}
	check(codes, "base64 there and back");
	std::vector<unsigned char> none;
	check(!decodeBase64("abc", none) && !decodeBase64("ab*=", none), "bad base64 refused");

	same(decodePagePath("/ui/a%20b.html?x=1#y").value_or("-"), "/ui/a b.html", "path without query, decoded");
	same(decodePagePath("/a%2520b").value_or("-"), "/a%20b", "decoded once");
	same(decodePagePath("/a..b/..c/100%").value_or("-"), "/a..b/..c/100%", "dots in names");
	for (const auto *bad : {"/../x", "/a/%2e%2e/x", "/a/..", "/a%5c..%5cx", "/a%00b", "/%2E./x", "..", "/a/..?x"})
		check(!decodePagePath(bad), std::string("refused: ") + bad);

	auto startOf = [](const char *start) {
		PageOptions options;
		options.pluginId = "id.a";
		options.start = start;
		return PageCore(options, "wclap", "").startUrl;
	};
	same(startOf("/ui/index.html"), "wclap://id.a/ui/index.html", "absolute start path");
	same(startOf("//ui/index.html"), "wclap://id.a/ui/index.html", "start path with two slashes");
	same(startOf("index.html?a=b#c"), "wclap://id.a/index.html?a=b#c", "query and fragment kept");
	same(startOf("/a b/\xc3\xa9.html"), "wclap://id.a/a%20b/%C3%A9.html", "start path encoded");
	same(startOf("https://example.com/x"), "https://example.com/x", "absolute URL");

	PageOptions options;
	options.pluginId = "id.a";
	options.start = "/";
	options.fetch = [](const std::string &) { return PageResource{{'0', '1', '2', '3', '4'}, "audio/wav"}; };
	const auto core = std::make_shared<PageCore>(options, "wclap", "");
	auto range = [&](const char *header) {
		const auto r = core->respond("wclap://id.a/x", header);
		return std::to_string(r.status) + " " + std::string(r.body.begin(), r.body.end());
	};
	same(range(""), "200 01234", "whole file");
	same(range("bytes=1-2"), "206 12", "part");
	same(range("bytes=3-"), "206 34", "part to the end");
	same(range("bytes=3-99"), "206 34", "part past the end");
	same(range("bytes=9-"), "200 01234", "part outside");
	same(range("bytes=-"), "200 01234", "bad range");
	auto failing = options;
	failing.fetch = [](const std::string &) -> std::optional<PageResource> {
		throw std::runtime_error("no name for it");
	};
	check(std::make_shared<PageCore>(failing, "wclap", "")->respond("wclap://id.a/x", "").status == 404,
	    "an exception in the plugin's files doesn't get into the web view");
	check(core->respond("wclap://id.b/x", "").status == 404, "another plugin's address");
	check(core->respond("wclap://id.a.evil/x", "").status == 404, "an address that only starts alike");
	check(core->isOwnPage("wclap://id.a/other.html") && !core->isOwnPage("wclap://id.b/") &&
	          !core->isOwnPage("https://id.a/") && !core->isOwnPage("about:blank"),
	    "own pages");
	for (int i = 0; i < 1000; ++i) core->receiveFromScript("dblob:" + std::to_string(i) + "\n../n" + std::to_string(i));
	check(!core->isDownload("blob:0") && core->isDownload("blob:999"), "not every link ever clicked is kept");
	same(core->takeDownloadName("blob:950"), "n950", "but the names of more than can be saved");
	same(core->takeDownloadName("blob:950", "/tmp/.other"), "other", "else the web view's, cleaned as well");
	same(core->takeDownloadName("blob:950"), "download", "else any");
	same(core->notAskedToSave("a", 0, false).substr(0, 24), std::string{"\"a\" from id.a wasn't saved"}.substr(0, 24),
	    "not saved");
	same(core->notAskedToSave("a", 3, true),
	    "\"a\" and 3 more from id.a weren't saved either. If you still want them, export again.", "after a cancel");
	same(core->notAskedToSave("a", 0, true), "\"a\" from id.a wasn't saved either. If you still want it, export again.",
	    "one after a cancel");
	check(PageCore::isExternal("HTTPS://a") && PageCore::isExternal("mailto:a@b") &&
	          !PageCore::isExternal("file:///etc/passwd") && !PageCore::isExternal("javascript:1") &&
	          !PageCore::isExternal("custom://x"),
	    "links for the browser");
}

// WebView2 calls data: pages about:blank
void testVisit() {
	PageOptions options;
	options.pluginId = "id.a";
	options.start = "data:text/html,x";
	const PageCore data(options, "https", ".localhost");
	options.start = "/index.html";
	const PageCore served(options, "https", ".localhost");
	const std::string blank = "about:blank";
	check(data.isOwnExactPage("data:text/html,x") && data.isOwnExactPage("data:text/html,x#there") &&
	          !data.isOwnExactPage("data:text/html,y") && !data.isOwnExactPage("data:text/html,"),
	    "of data: pages only the start page");
	check(served.isOwnExactPage("https://id.a.localhost/other.html") && !served.isOwnExactPage("data:text/html,x"),
	    "of files all");
	options.start = "DATA:text/html,X";
	const PageCore capitals(options, "https", ".localhost");
	check(capitals.isOwnExactPage("data:text/html,X") && !capitals.isOwnExactPage("data:text/html,x"),
	    "a scheme in capitals");
	PageVisit visit;
	check(!data.isOwnMessage(blank, visit), "about:blank before our page is there");
	visit.open();
	visit.starts(1, "data:text/html,x");
	check(!data.isOwnMessage(blank, visit), "nor while it is on its way");
	visit.loads(1);
	check(data.isOwnMessage(blank, visit), "our data: page may talk");
	check(!data.isOwnMessage("", visit) && !data.isOwnMessage("about:blank#x", visit) &&
	          !data.isOwnMessage("https://example.com/", visit),
	    "only as about:blank");
	check(!served.isOwnMessage(blank, visit), "about:blank never talks if the plugin's page is served");
	visit.starts(2, "data:text/html,x");
	visit.loads(2);
	check(data.isOwnMessage(blank, visit), "loaded again");
	visit.starts(3, "data:text/html,y");
	check(data.isOwnMessage(blank, visit), "still there while another one is on its way");
	visit.loads(3);
	check(!data.isOwnMessage(blank, visit), "another data: page");
	visit.loads(4);
	check(!data.isOwnMessage(blank, visit), "a page nobody told us of");
	visit.open();
	visit.starts(5, "data:text/html,x");
	visit.loads(5);
	check(data.isOwnMessage(blank, visit), "opened again after a crash");
}

void testKeys() {
	using Keys = PageKeys<std::string>;
	const std::optional<std::string> none;
	Keys keys;
	keys.press(1, "press");
	check(keys.isBack("press") && !keys.isBack("other"), "a press that comes back");
	check(keys.back("press") == none && keys.release(1, "release") && !keys.release(1, "again"), "then its release");
	keys.press(1, "used");
	check(!keys.release(1, "release"), "no release of a press the page used");
	keys.press(1, "late");
	check(!keys.release(1, "waits") && keys.back("late") == "waits", "a release that waits for its press");
	check(!keys.release(1, "again") && !keys.isBack("used"), "once");
	keys.press(1, "a"), keys.press(2, "b");
	check(!keys.release(1, "a up") && keys.back("a") == "a up" && keys.back("b") == none && keys.release(2, "b up"),
	    "two keys at a time");
	keys.press(1, "one"), keys.release(1, "one up"), keys.press(1, "two"), keys.release(1, "two up");
	check(keys.back("one") == "one up" && keys.back("two") == "two up", "one key twice");
	keys.press(1, "first"), keys.back("first"), keys.press(1, "repeat");
	check(keys.release(1, "up") && keys.back("repeat") == "up", "a repeat that comes after the release");
	keys.press(1, "used at last"), keys.press(1, "its repeat");
	check(!keys.release(1, "up") && keys.back("used at last") == "up", "the page uses only the repeat");
	check(!keys.release(1, "again"), "which the host hears nothing of");
	keys.press(1, "p"), keys.back("p"), keys.press(1, "r1"), keys.press(1, "r2");
	check(keys.release(1, "up") && keys.back("r1") == "up" && keys.back("r2") == "up", "two repeats after the release");
	keys.press(1, "used");
	check(!keys.release(1, "up"), "then one the page uses");
	Keys busy;
	for (int i = 0; i < 100; ++i) busy.press(1, std::to_string(i));
	bool all = !busy.release(1, "up");
	for (int i = 0; i < 100; ++i) all = busy.back(std::to_string(i)) == "up" && all;
	check(all && !busy.release(1, "again"), "100 repeats while the page is busy");
	Keys many;
	for (int i = 0; i < 3000; ++i) many.press(i, std::to_string(i));
	check(!many.isBack("0") && many.isBack("2999"), "not all are kept");
}

void testLimits() {
	using Ask = PageRequests::Ask;
	using Text = std::optional<std::string>;
	const auto start = PageRequests::Clock::now();
	const auto at = [&](double seconds) { return start + std::chrono::milliseconds(int(seconds * 1000)); };
	const std::function<void(PageDialogs::Files)> files = [](const auto &) {};
	const std::function<void(Text)> text = [](const auto &) {};
	{
		PageRequests r;
		check(!r.allows(Ask::link, at(0)) && !r.allows(Ask::openFiles, at(0)) &&
		          !r.save(
		              "", [] {}, [] {}),
		    "without the user's input no link, no file dialog");
		r.userInput(at(1));
		check(r.allows(Ask::link, at(2)) && !r.allows(Ask::link, at(2)), "one for each input");
		r.userInput(at(3));
		check(!r.allows(Ask::link, at(9)), "not long after it");
		r.userInput(at(10));
		check(r.allows(Ask::openFiles, at(10)), "a dialog");
		const auto first = r.add(Ask::openFiles, files);
		r.userInput(at(11));
		check(!r.allows(Ask::link, at(11)) && !r.allows(Ask::message, at(11)), "only one at a time");
		first({});
		const auto now = PageRequests::Clock::now();
		r.userInput(now);
		check(!r.allows(Ask::link, now), "a pause after a refusal");
		check(r.allows(Ask::openFiles, now + std::chrono::milliseconds(1500)), "then again");
		r.add(Ask::openFiles, files)({"file"});
		check(r.allows(Ask::link, now + std::chrono::milliseconds(1500)), "agreeing to one allows another");
	}
	{ // saving
		PageRequests r;
		std::string did;
		std::vector<std::function<void(fs::path)>> dialogs;
		const auto save = [&](char name) {
			return r.save(
			    {name},
			    [&, name] {
				    did += name;
				    dialogs.push_back(r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})));
			    },
			    [&, name] { did += std::string("-") + name; });
		};
		const auto refuse = [&](const std::string &name) { r.refuse(name); };
		const auto notice = [&] { // as a view does it, a moment later
			if (r.hasRefused())
				r.tellRefused([&](const std::string &name, int more, bool) {
					did += "!" + name + "+" + std::to_string(more);
					r.add(Ask::alert, text)("");
					return true;
				});
		};
		int cancelled = 0;
		r.savingCancelled = [&](int) {
			++cancelled;
			return std::vector<std::string>{};
		};
		r.userInput(at(0));
		check(r.allows(Ask::link, at(0)) && save('a') && save('b') && save('c'), "a link and three files");
		same(did, "a", "their dialogs come one after the other");
		dialogs[0]("file");
		same(did, "ab", "the next after the first");
		refuse("y"), notice();
		dialogs[1]("");
		same(did, "ab-c", "cancelling drops those that wait, and what was refused before");
		check(cancelled == 1 && !save('d'), "and those that come later");
		refuse("d"), notice();
		same(did, "ab-c", "without a message: the user knows");
		r.userInput();
		check(!save('e'), "a pause after cancelling, also for the next click");
		refuse("e"), refuse("f"), notice(), notice();
		refuse("g"), notice();
		same(did, "ab-c!e+1", "of which the user hears, once");
		const auto later = PageRequests::Clock::now() + std::chrono::milliseconds(1100);
		check(r.savesLeft(0, later) == 8, "then the click counts");
		check(r.waitsRefused() && !r.hasRefused() && r.hasRefused(later + std::chrono::seconds(5)),
		    "the next message comes a little later");
	}
	{
		PageRequests r;
		std::vector<std::function<void(fs::path)>> dialogs;
		const auto save = [&](PageRequests::Clock::time_point when) {
			return r.save(
			    "",
			    [&] { dialogs.push_back(r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {}))); },
			    [] {}, when);
		};
		const auto now = PageRequests::Clock::now();
		int taken = 0;
		for (int click = 0; click < 10; ++click) {
			r.userInput(now);
			for (int i = 0; i < 20; ++i) taken += save(now);
			r.userInputEnds(now);
			for (int i = 0; i < 20; ++i) taken += save(now);
		}
		check(taken == 8, "ten clicks beside an open dialog: eight files, not 160", std::to_string(taken));
		for (size_t i = 0; i < dialogs.size(); ++i) dialogs[i]("file");
		check(dialogs.size() == 8, "one after the other");
	}
	{
		PageRequests r;
		const auto now = PageRequests::Clock::now();
		const auto after = [&](double seconds) { return now + std::chrono::milliseconds(int(seconds * 1000)); };
		const auto message = [&](Text answer) { r.add(Ask::message, text)(std::move(answer)); };
		int taken = 0;
		r.userInput(after(5));
		while (r.claim("", 0, after(5)).click) ++taken;
		r.userInputEnds(after(6));
		check(taken == 8 && !r.claim("", 0, after(6)).click, "a click is one input, not two");
		r.userInput(after(7)), r.userInputEnds(after(20));
		check(r.savesLeft(0, after(79)) == 8 && r.savesLeft(0, after(81)) == 0, "a minute to make the files");
		check(r.savesLeft(5, after(79)) == 3 && r.savesLeft(9, after(79)) == 0, "less those that are on their way");
		message({});
		check(r.savesLeft(0, after(50)) == 8, "a no to a question isn't one to saving");
		PageRequests late;
		late.add(Ask::message, text)("");
		check(late.savesLeft() == 1, "a yes allows one");
	}
	{ // files of several clicks
		PageRequests r;
		std::string did;
		std::vector<std::function<void(fs::path)>> dialogs;
		const auto save = [&](char name) {
			return r.save(
			    {name},
			    [&, name] {
				    did += name;
				    dialogs.push_back(r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})));
			    },
			    [&, name] { did += std::string("-") + name; });
		};
		r.userInput(); // for one that takes a while
		r.userInput();
		check(save('b') && save('c'), "two files of the second click");
		r.userInput();
		check(save('d'), "a third click beside the dialog");
		dialogs[0]("");
		same(did, "b-cd", "cancelling drops only the files of the same click");
		dialogs[1]("file");
		check(r.savesLeft(0, PageRequests::Clock::now() + std::chrono::milliseconds(1100)) > 0,
		    "the first click's may come");
		std::string told;
		const auto tell = [&](const std::string &name, int more, bool) {
			told = name + std::to_string(more);
			return false;
		};
		check(r.hasRefused(), "one that may be the first click's is told of");
		r.refuse("a");
		r.tellRefused(tell);
		same(told, "c1", "and one that comes too early");
		int cancelled = 0;
		PageRequests nag;
		for (int i = 0; i < 100; ++i) nag.userInput(start);
		std::function<void(fs::path)> answer;
		const auto show = [&] { answer = nag.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})); };
		for (int i = 0; i < 100; ++i) {
			if (!nag.save("", show, [] {}, start + std::chrono::seconds(5))) break;
			answer("");
			++cancelled;
		}
		check(cancelled == 3, "a hundred clicks: after three cancelled files the page may ask no more",
		    std::to_string(cancelled));
	}
	{ // a file that takes more than a minute, and another click's is cancelled meanwhile
		PageRequests r;
		const auto now = PageRequests::Clock::now();
		r.userInput(now - std::chrono::seconds(70));
		r.userInput(now);
		std::function<void(fs::path)> answer;
		const auto show = [&] { answer = r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})); };
		check(r.save("", show, [] {}), "the second click's file");
		r.refuse("during");
		answer("");
		check(r.hasRefused(), "a late file beside a dialog is told of, though that is cancelled");
		PageRequests one;
		one.userInput(now);
		const auto only = [&] { answer = one.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})); };
		check(one.save("", only, [] {}), "a file");
		answer("");
		one.refuse("rest");
		check(!one.waitsRefused(), "the cancelled click's own files need no message");
	}
	{ // two exports that both finish after the second click
		const auto now = [](int seconds) { return PageRequests::Clock::now() + std::chrono::seconds(seconds); };
		PageRequests r;
		PageDownloads d;
		r.savingCancelled = [&](int click) { return d.drop(click); };
		std::vector<std::function<void(fs::path)>> dialogs;
		const auto show = [&] {
			dialogs.push_back(r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})));
		};
		r.userInput(), r.userInput();
		check(r.save("a", show, [] {}) && r.save("b", show, [] {}), "both may");
		d.clicked("blob:c", r.claim("c"));
		dialogs[0]("");
		std::string told;
		if (r.hasRefused())
			r.tellRefused([&](const std::string &name, int more, bool) {
				told = name + std::to_string(more);
				return false;
			});
		same(told, "b1", "the first is cancelled: the user hears of the others");
		check(dialogs.size() == 1 && !d.count(), "which don't come");
		check(!r.hasRefused(now(3600)), "a message of the system: no other without input");
		r.refuse("d");
		check(!r.hasRefused(now(3600)), "for new files neither");
		r.userInput(now(3600));
		check(r.hasRefused(now(3600)), "then they are told of");
		PageRequests one;
		one.userInput();
		const auto only = [&] {
			dialogs.push_back(one.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})));
		};
		check(one.save("a", only, [] {}) && one.save("b", only, [] {}), "two files of one click");
		one.userInput(); // too late to be of this one
		dialogs.back()("");
		check(!one.waitsRefused(), "cancelled together");
	}
	for (const bool knob : {false, true}) { // export A of two files, the second after B's click
		PageRequests r;
		const auto now = PageRequests::Clock::now();
		std::vector<std::function<void(fs::path)>> dialogs;
		const auto show = [&] {
			dialogs.push_back(r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})));
		};
		if (knob) r.userInput(now - std::chrono::seconds(30));
		r.userInput(now);
		check(r.save("a1", show, [] {}), "A's first");
		r.userInput(now);
		check(r.save("a2", show, [] {}), "A's second");
		dialogs[0]("");
		dialogs[1]("");
		check(dialogs.size() == 2 && !r.waitsRefused(), "both cancelled: nothing to tell");
		const auto later = now + std::chrono::seconds(5);
		if (!r.save("b", show, [] {}, later)) r.refuse("b", later);
		bool byCancel = false;
		if (r.hasRefused(later))
			r.tellRefused([&](const std::string &, int, bool cancelled) {
				byCancel = cancelled;
				return true;
			});
		check(dialogs.size() == 3 || byCancel, "B's file isn't lost without a word");
	}
	{ // both files of export A are cancelled, the second one after B's click
		PageRequests r;
		const auto now = PageRequests::Clock::now();
		const auto at = [&](int seconds) { return now + std::chrono::seconds(seconds); };
		std::vector<std::function<void(fs::path)>> dialogs;
		const auto show = [&] {
			dialogs.push_back(r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {})));
		};
		r.userInput(now);
		check(r.save("a1", show, [] {}, now), "A's first");
		r.userInput(at(1));
		dialogs[0]("");
		check(r.save("a2", show, [] {}, at(3)), "A's second, late");
		dialogs[1]("");
		check(!r.save("b", show, [] {}, at(6)), "no dialog after two were cancelled");
		r.refuse("b", at(6));
		check(r.hasRefused(at(6)), "but the user hears of B's file");
	}
	{ // any order of clicks, files and answers: never more is lost without a word than the user cancelled
		unsigned seed = 7;
		const auto random = [&](int n) {
			seed = seed * 1103515245 + 12345;
			return int((seed >> 16) % unsigned(n));
		};
		int bad = 0;
		for (int run = 0; run < 50000; ++run) {
			struct File {
				int click;
				bool isGone;
			};
			PageRequests r;
			auto now = PageRequests::Clock::now();
			std::vector<File> files;
			std::vector<std::pair<int, std::function<void(fs::path)>>> dialogs;
			std::vector<bool> cancelled(20);
			int clicks = 0, told = 0;
			const auto tell = [&] {
				if (r.hasRefused(now + std::chrono::hours(3)))
					r.tellRefused([&](const std::string &, int more, bool) {
						told += more + 1;
						r.add(Ask::alert, text)("");
						return true;
					});
			};
			const auto answer = [&](bool save) {
				if (dialogs.empty()) return;
				const auto [file, reply] = dialogs.back();
				dialogs.pop_back();
				if (!save) cancelled[size_t(files[size_t(file)].click)] = true;
				reply(save ? "file" : "");
			};
			const int steps = 6 + random(9);
			for (int i = 0; i < steps; ++i) {
				now += std::chrono::seconds(random(2) * (run % 2 ? 2 : 25)); // longer than the pause after a cancel
				const int what = random(6);
				if (what == 0) ++clicks, r.userInput(now);
				else if (what == 4) answer(random(2));
				else if (what == 5) tell();
				else if (clicks) {
					const auto file = files.size();
					files.push_back({std::max(1, clicks - random(3)), false});
					const auto show = [&, file] {
						dialogs.push_back(
						    {int(file), r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {}))});
					};
					if (r.save("f", show, [&, file] { files[file].isGone = true; }, now)) continue;
					files[file].isGone = true;
					r.refuse("f", now);
				}
			}
			for (int i = 0; i < 30; ++i) answer(true), tell();
			int lost = -told;
			for (const auto &file : files) lost += file.isGone && !cancelled[size_t(file.click)];
			// those of a cancelled click may be told of, too
			bad += lost > 0;
			r.cancelAll();
		}
		check(!bad, "no order loses another click's file", std::to_string(bad));
	}
	{ // messages again and again
		PageRequests r;
		std::vector<std::string> told;
		const auto now = PageRequests::Clock::now();
		const auto notice = [&](double seconds) {
			if (!r.hasRefused(now + std::chrono::milliseconds(int(seconds * 1000)))) return false;
			r.tellRefused([&](const std::string &name, int more, bool) {
				told.push_back(name + std::to_string(more));
				r.add(Ask::alert, text)("");
				return true;
			});
			return true;
		};
		r.refuse("a");
		check(notice(0.1), "a file is told of");
		r.refuse("b"), r.refuse("c");
		check(!notice(3) && notice(6), "later ones after a pause");
		r.refuse("d");
		check(!notice(6) && notice(11), "which gets longer without input");
		check(told == std::vector<std::string>{"a0", "b1", "d0"}, "none is forgotten", told.back());
	}
	{
		PageRequests r;
		std::string did;
		const auto save = [&](char name) {
			return r.save(
			    {name},
			    [&, name] {
				    did += name;
				    r.add(Ask::save, std::function<void(fs::path)>([](const fs::path &) {}));
			    },
			    [&, name] { did += std::string("-") + name; });
		};
		r.userInput();
		const auto question = r.add(Ask::alert, text);
		int accepted = 0;
		for (int i = 0; i < 10; ++i) r.userInput(), accepted += save('x');
		check(accepted == 8 && did.empty(), "eight wait for other dialogs, however many clicks", did);
		question("");
		same(did, "x", "until those are closed");
		r.cancelAll();
		check(did.size() == 1 + 7 * 2, "each is told when the page goes", did);
	}
	{ // messages that wait when the page goes
		PageRequests r;
		std::string did;
		const auto leave = [&](const std::string &name, int more, bool) { did += name + std::to_string(more); };
		r.userInput();
		r.tell([&] { did += "shown "; }, [&] { did += "left "; });
		const auto question = r.add(Ask::alert, text);
		r.tell([&] { did += "shown "; }, [&] { did += "left "; });
		r.refuse("a"), r.refuse("b");
		r.cancelAll(leave);
		question("");
		same(did, "shown left a1", "what waits behind a dialog is told when the page goes");
		r.cancelAll(leave);
		same(did, "shown left a1", "once");
	}
	{ // files WebKit doesn't come with
		PageDownloads d;
		std::vector<std::string> missing, lost;
		d.clicked("blob:a", {"A"}), d.clicked("blob:b", {"B"});
		check(d.take("blob:b", false, {""})->name == "B" && d.count() == 1,
		    "the last of two files clicked at once comes by itself");
		d.check(missing, lost);
		check(missing == std::vector<std::string>{"blob:a"} && lost.empty(), "the other is asked for again");
		check(d.take("blob:a", true, {""})->name == "A" && !d.count(), "and comes");
		check(!d.take("blob:a", true, {}) && d.take("blob:c", false, {"C"})->name == "C",
		    "not twice, but nothing else is refused");
		check(!d.take("blob:a", false, {"A"}), "nor if the first one was only slow");
		d.clicked("blob:a", {"A2"});
		check(d.take("blob:a", false, {})->name == "A2", "clicked again, it comes again");
		d.clicked("blob:no", {"N", 7});
		d.drop(7);
		check(!d.take("blob:no", false, {"N"}), "one that was cancelled doesn't come late");
		d.clicked("blob:gone", {"G"});
		for (int i = 0; i < 100 && lost.empty(); ++i) d.check(missing, lost);
		check(lost == std::vector<std::string>{"G"} && !d.count(), "in the end it is given up, and said");
		check(!d.take("blob:gone", false, {"G"}), "and doesn't come after that");
		{
			PageSave first{"/a/x"}, elsewhere{"/a/y"}, second{"/a/x"}, third{"/a/x"};
			second.isThere();
			check(
			    first.isReplaced() && !second.isReplaced(), "the file chosen last stays, not the one that is slowest");
			check(!elsewhere.isReplaced() && !third.isReplaced(), "and only that one");
		}
		missing.clear();
		const std::string large = "data:," + std::string(PageDownloads::longest, 'x');
		d.clicked(large, {"L"});
		d.check(missing, lost);
		check(missing.empty() && d.has(large) && d.take(large, false, {""})->name == "L",
		    "a very long address isn't sent again");
	}
	for (const auto &[given, wanted] :
	    std::vector<std::pair<std::string, std::string>>{{"song.mid", "song.mid"}, {"../../.zshrc", "zshrc"},
	        {"/etc/hosts", "hosts"}, {"C:\\Windows\\x.dll", "x.dll"}, {"a:b.txt", "a_b.txt"}, {".hidden", "hidden"},
	        {"...", ""}, {"a/", ""}, {"l1\nl2\t.txt", "l1l2.txt"}, {"x\xe2\x80\xaegnp.command", "xgnp.command"},
	        {"\xe2\x81\xa6"
	         "a\xef\xbb\xbf"
	         "b",
	            "ab"},
	        {"\xc3\xa9 \xf0\x9f\x8e\xb9.wav", "\xc3\xa9 \xf0\x9f\x8e\xb9.wav"}, {"bad\xff\xc3.txt", "bad.txt"},
	        {"con", "_con"}, {"NUL.tar.gz", "_NUL.tar.gz"}, {"com1 .txt", "_com1 .txt"},
	        {"LPT\xc2\xb9", "_LPT\xc2\xb9"}, {"COM10.txt", "COM10.txt"}, {"console", "console"},
	        {"\xc2\xa0\xe3\x80\x80", ""}, {"\xe3\x85\xa4", ""}, {"\xe2\xa0\x80", ""}, {"\xe2\x80\x8d", ""},
	        {"a.pdf          .command", "a.pdf .command"}, {"a.pdf\xe2\x80\x83 \xe3\x80\x80.exe", "a.pdf .exe"},
	        {"\xe0\x80\xaf"
	         "x",
	            "x"},
	        {"\xf0\x80\x80\xaf"
	         "x",
	            "x"},
	        {"\xf4\x90\x80\x80"
	         "x",
	            "x"},
	        {"\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x8e\xa4.wav", "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x8e\xa4.wav"},
	        {"end. . ", "end"}, {"", ""}})
		same(pageFileName(given), wanted, "file name");
	{
		std::string many;
		for (int i = 0; i < 3000; ++i) many += "\xc3\xa9";
		const auto name = pageFileName("x" + many + ".wav");
		check(name.size() <= 200 && name.size() > 190 && name.substr(name.size() - 6) == "\xc3\xa9.wav",
		    "a long one is cut, but not its extension", name.substr(name.size() - 8));
	}
	PageRequests r;
	int shown = 0;
	for (int i = 0; i < 100; ++i) shown += r.allows(Ask::message, at(i));
	check(shown == 3, "a few messages without input, not a hundred", std::to_string(shown));
	r.add(Ask::alert, text)("");
	check(!r.allows(Ask::link), "closing an alert is no yes to anything");
	r.userInput();
	check(r.allows(Ask::message), "more after the next input");

	same(pageDialogText("short\ntext"), "short\ntext", "a dialog's text");
	same(pageDialogText("abc\xc3\xa9", 4), "abc\xe2\x80\xa6", "a long one is cut, not inside a character");
	check(pageDialogText(std::string(100000, 'x')).size() < 2010 && pageDialogText(std::string(500, '\n')).size() < 40,
	    "however long");

	PageOptions options;
	size_t got = 0;
	options.receive = [&](const unsigned char *, size_t size) { got = size; };
	const auto core = std::make_shared<PageCore>(options, "wclap", "");
	std::string big(1 + 40 * 1024 * 1024 / 3 * 4, 'A');
	big[0] = 'm';
	core->receiveFromScript(big);
	check(got > 39 * 1024 * 1024, "40 MB from the page", std::to_string(got));
	got = 0;
	big.resize(1 + 68 * 1024 * 1024, 'A');
	core->receiveFromScript(big);
	check(got == 0, "but not more than 64 MB of text", std::to_string(got));

	const auto queued = [&](const char *text) { core->queue(text, 1); };
	queued("1"), queued("2");
	core->takeQueue();
	queued("3");
	core->resend();
	std::string order;
	for (const auto &text : core->takeQueue()) {
		std::vector<unsigned char> data;
		decodeBase64(text, data);
		order.append(data.begin(), data.end());
	}
	same(order, "123", "messages on their way to a page that ended come again, in order");
	core->arrived();
	core->resend();
	check(!core->hasQueue(), "those that arrived don't");
}

void testFiles() {
	Page page("com.example.files", "/ui/start page.html?theme=dark&x=%26#knob");
	page.files["/ui/start page.html"] = kPage;
	const std::pair<const char *, const char *> types[] = {{"a.js", "text/javascript; charset=utf-8"},
	    {"a.mjs", "text/javascript; charset=utf-8"}, {"a.css", "text/css; charset=utf-8"},
	    {"a.json", "application/json; charset=utf-8"}, {"a.wasm", "application/wasm"}, {"a.svg", "image/svg+xml"},
	    {"a.PNG", "image/png"}, {"a.woff2", "font/woff2"}, {"a.wav", "audio/wav"},
	    {"a.unknown", "application/octet-stream"}, {"noext", "application/octet-stream"}};
	for (const auto &[name, type] : types) page.files[std::string("/ui/") + name] = "x";
	page.files["/ui/100% \xc3\xa9.txt"] = "percent";
	page.files["/top.txt"] = "top";
	page.files["/ui/mod.mjs"] = "export const value = '\xc3\xa9'";
	page.files["/ui/empty.txt"] = "";
	page.files["/ui/all.bin"].resize(300000);
	for (size_t i = 0; i < 300000; ++i) page.files["/ui/all.bin"][i] = char(i * 31);
	check(page.open(), "page with a space in its name opens");
	same(page.run("location.search + location.hash"), "?theme=dark&x=%26#knob", "page sees its query and fragment");
	for (const auto &[name, type] : types)
		same(page.run(std::string("fetch('") + name + "').then((r) => r.headers.get('content-type'))"), type,
		    std::string("type of ") + name);
	auto text = [&](const std::string &url) { return page.run("fetch(" + url + ").then((r) => r.text())"); };
	auto status = [&](const std::string &url) { return page.run("fetch(" + url + ").then((r) => r.status)"); };
	same(text("encodeURIComponent('100% \xc3\xa9.txt')"), "percent", "encoded file name");
	same(text("'/top.txt?v=2'"), "top", "absolute path with a query");
	same(text("'../top.txt'"), "top", "relative path");
	same(status("'empty.txt'") + text("'empty.txt'"), "200", "empty file");
	same(status("'missing.txt'"), "404", "missing file");
	same(status("'/%2e%2e/%2e%2e/etc/passwd'"), "404", "no way up");
	same(status("'/..%2f..%2fetc/passwd'"), "404", "no way up, encoded");
	same(page.run("import('./mod.mjs').then((m) => m.value)"), "\xc3\xa9", "module, UTF-8");
	same(page.run("fetch('all.bin').then((r) => r.arrayBuffer()).then((b) => { const a = new Uint8Array(b);"
	              " return a.length + ' ' + a.every((v, i) => v === (i * 31 & 255)) })"),
	    "300000 true", "big binary file");
	auto refused = [&](const std::string &url) {
		return page.run("fetch(" + url + ").then((r) => r.ok ? 'got it' : 'refused', () => 'refused')");
	};
	same(refused("'file:///etc/passwd'"), "refused", "no local files");
	same(refused("location.origin.replace('example.files', 'example.other') + '/index.html'"), "refused",
	    "no other plugin's files");
	same(page.run("isSecureContext"), "true", "secure context (clipboard, crypto)");

	for (const auto *start : {"//index.html", "index.html"}) {
		Page plain("com.example.files", start);
		check(plain.open() && plain.requests.at(0) == "/index.html", std::string("start at ") + start);
	}
	Page data(
	    "com.example.data", "data:text/html,<script>window.parent.postMessage(new Uint8Array([104,105]),'*')</script>");
	const bool opened = data.open("hi");
	check(opened, "data: page", opened ? "" : harness::whyNoMessage(*data.view));

	// both ways, and what isn't this page
	std::string asked;
	std::vector<std::string> links;
	Page talking("com.example.data",
	    "data:text/html,<body><script>const say = (t) => parent.postMessage(new TextEncoder().encode(t), '*');"
	    "addEventListener('message', async (e) => { if (!(e.data instanceof ArrayBuffer)) return;"
	    " const t = new TextDecoder().decode(e.data); if (t.startsWith('run'))"
	    " { const at = t.indexOf(':'), n = t.slice(3, at);"
	    " try { say(n + '=' + await eval(t.slice(at + 1))) } catch (x) { say(n + '=error ' + x) } } }); "
	    "say('hello') /* \xc3\xa9 \"^|`[\\]~ %41 */</script>");
	talking.options.dialogs.message = [&](PageDialogs::Kind, const std::string &text, const std::string &,
	                                      std::function<void(std::optional<std::string>)> done) {
		asked += text + "|";
		done("");
	};
	talking.options.dialogs.openLink = [&](const std::string &url) { links.push_back(url); };
	const bool talks = talking.open();
	check(talks, "data: page that listens", talks ? "" : harness::whyNoMessage(*talking.view));
	if (!talks) return;
	same(talking.run("location.protocol"), "data:", "messages to it");
	same(talking.run("confirm('sure?') + '/' + prompt('name?', 'x')"), "true/", "it may ask");
	same(asked, "sure?|name?|", "with its texts");
	talking.clickOnly("window.open('https://example.com/data')");
	check(waitFor([&] { return !links.empty(); }) && links.back() == "https://example.com/data", "and open a link");
	same(talking.run(
	         "new Promise((done) => { const f = document.createElement('iframe'); f.src = 'about:blank';"
	         " f.onload = () => { const w = f.contentWindow; let sent = 0; for (const text of ['n', 'mZXZpbA==']) try {"
	         " w.chrome.webview.postMessage(text); ++sent } catch (e) {} done('tried') };"
	         " document.body.append(f) })"),
	    "tried", "a frame in it");
	harness::pump(500);
	check(!talking.has("evil"), "an about:blank frame can't talk to the plugin");
	if (!harness::tellsFrames()) return skip("leaving a data: page: the web view doesn't tell it from a frame");
	talking.run("(location.href = 'about:blank', 0)");
	harness::pump(500);
	same(talking.run("location.protocol"), "data:", "it can't go to about:blank");
	talking.run("(location.href = 'data:text/html,other', 0)");
	harness::pump(500);
	same(talking.run("typeof say"), "function", "nor to another data: page");
	// WebView2 has to leave the address as it is, see isOwnExactPage()
	const auto told = harness::whyNoMessage(*talking.view);
	if (told.empty()) return;
	const auto start = PageCore(talking.options, "https", ".localhost").startUrl;
	check(told.find("[" + start + "]") != std::string::npos, "its address when it loads again is unchanged",
	    "ours " + start + ", told " + told);
}

void testMessages() {
	Page page;
	page.files["/frame.html"] =
	    "<script>parent.postMessage(new Uint8Array([70]), '*'); parent.postMessage('frame ready', '*')</script>";
	check(page.open(), "page opens without a parent");
	check(page.messages.size() == 1, "nothing but the page's message");

	page.run("received.length = 0");
	std::string all;
	for (int i = 0; i < 256; ++i) all += char(i);
	page.send("");
	page.send("x");
	page.send(all);
	same(page.run("received.map((e) => e.data.byteLength).join()"), "0,1,256", "sizes to the page");
	same(page.run("new Uint8Array(received[2].data).every((v, i) => v === i)"), "true", "bytes to the page");
	same(page.run("received.every((e) => e.source === window.parent && e.origin === window.origin &&"
	              " e.data.constructor === ArrayBuffer && e instanceof MessageEvent)"),
	    "true", "source, origin, ArrayBuffer of the page's own kind");
	page.messages.clear();
	page.run("(received[2].source.postMessage(received[2].data, received[2].origin), 0)");
	check(waitFor([&] { return page.has(all); }), "a reply through event.source and event.origin arrives");

	page.messages.clear();
	page.run("(() => { const b = new Uint8Array([1,2,3,4,5,6,7,8]).buffer;"
	         " for (const m of [b, new Uint8Array(b, 2, 3), new DataView(b, 6), new Uint16Array(b, 2, 1), new "
	         "ArrayBuffer(0)])"
	         " window.parent.postMessage(m, '*'); window.postMessage(b, '*', [b]) })()");
	waitFor([&] { return page.messages.size() >= 6; });
	std::string sizes;
	for (const auto &m : page.messages)
		sizes += std::to_string(m.size()) + (m.empty() ? "" : ":" + std::to_string(int(m[0]))) + " ";
	same(sizes, "8:1 3:3 2:7 2:3 0 8:1 ", "ArrayBuffer, views and transferred ones to the plugin");

	page.messages.clear();
	same(
	    page.run(
	        "new Promise((done) => { const seen = []; window.addEventListener('message', (e) => {"
	        " if (!e.isTrusted) return;"
	        " seen.push(e.data instanceof ArrayBuffer ? 'binary' : e.data.a ? e.data.a.constructor === Array : e.data);"
	        " if (e.data === 'end') done(seen.join()) });"
	        " window.postMessage('text', '*'); window.postMessage({a: [1]}, '*');"
	        " window.postMessage(new ArrayBuffer(2), '*'); window.postMessage('end', '*') })"),
	    "text,true,end", "the page keeps its other messages, and doesn't get its binary ones back");
	page.messages.clear();
	page.run("(window.dispatchEvent(new MessageEvent('message',"
	         " {data: new Uint8Array([9]).buffer, source: window, origin: window.origin})), 0)");
	same(page.run("new Promise((done) => { window.addEventListener('message', (e) => e.data === 'frame ready' && "
	              "done('ready'));"
	              " const f = document.createElement('iframe'); f.src = '/frame.html'; document.body.append(f) })"),
	    "ready", "a frame in the page loads");
	harness::pump(100);
	check(page.messages.empty(), "strings, objects, made-up events and frames' messages don't reach the plugin");

	std::string big(3000000, 0);
	for (size_t i = 0; i < big.size(); ++i) big[i] = char(i * 13 >> 3);
	page.run("received.length = 0");
	page.send(big);
	page.run("(window.parent.postMessage(received[0].data, '*'), 0)");
	check(waitFor([&] { return page.has(big); }), "3 MB there and back");

	page.messages.clear();
	page.run("received.length = 0");
	for (int i = 0; i < 2000; ++i) page.send("n" + std::to_string(i));
	same(page.run("received.length + ' ' + received.every((e, i) => new TextDecoder().decode(e.data) === 'n' + i)"),
	    "2000 true", "2000 messages in order");
	page.messages.clear();
	page.run("(() => { for (let i = 0; i < 2000; ++i) say('p' + i) })()");
	waitFor([&] { return page.messages.size() >= 2000; });
	bool ordered = page.messages.size() == 2000;
	for (size_t i = 0; ordered && i < 2000; ++i) ordered = page.messages[i] == "p" + std::to_string(i);
	check(ordered, "2000 messages to the plugin in order");

	Page early; // sent before the page is there: kept until it listens
	early.files["/index.html"] = "<!doctype html><script type=module>window.addEventListener('message', (e) =>"
	                             " e.data.byteLength && window.parent.postMessage(e.data, '*'))</script>";
	early.view = PageView::create(early.options);
	check(early.send("early") && waitFor([&] { return early.has("early"); }), "a message sent before the page listens");

	page.messages.clear();
	if (harness::kill(*page.view)) {
		page.send("run:'back'");
		same(page.answer(), "back", "a message sent as the page's process ends reaches the page that follows");
	} else skip("the page's process can't be ended here");

	page.messages.clear();
	page.run("(setTimeout(() => location.reload()), 0)");
	check(waitFor([&] { return page.has("hello"); }), "the page can reload");
	same(page.run("1 + 1"), "2", "messages work after that");
}

void testPrivileges() {
	Page page;
	check(page.open(), "page opens");
	same(page.run("typeof window.webkit?.messageHandlers?.wclap + ' ' + typeof window.chrome?.webview"),
	    "undefined undefined", "no way to native code in the page");
	same(page.run("(() => { const f = document.createElement('iframe'); document.body.append(f);"
	              " const fresh = new Set(Object.getOwnPropertyNames(f.contentWindow));"
	              " return Object.getOwnPropertyNames(window).filter((n) =>"
	              " !fresh.has(n) && !/^(0|say|received|event|webkit|chrome)$/.test(n)).join() })()"),
	    "", "no names of ours in the page");
}

// The script as in WebView2, where it shares the page's world, with a page that replaces what it can
void testSharedWorld() {
	void *parent = harness::openParent(300, 200);
	Page page;
	const std::string transport = "{post: (text) => { log[log.length] = text }, listen: () => {}, events: true}";
	page.files["/index.html"] =
	    "<!doctype html><script>window.log = []; window.seen = []; window.errors = [];"
	    "for (const type of ['keydown', 'keyup']) addEventListener(type, (e) =>"
	    " e.isTrusted && seen.push(type === 'keydown' ? 'kd,32,0' : 'ku,32,0'), true);"
	    "addEventListener('error', (e) => errors.push(e.message + ' ' + e.lineno))</script><script>" +
	    PageCore::script(transport) +
	    "</script><script>"
	    "Object.defineProperty(KeyboardEvent.prototype, 'keyCode', {get: () => 13});"
	    "Array.prototype.toString = () => 'd,13,0';"
	    "window.setTimeout = (f) => { f(); f(); f() }</script>" +
	    kPage;
	page.open();
	page.view->attach(parent);
	page.view->setVisible(true);
	const std::string keys =
	    "(() => { let all = ''; for (const t of log) if (t[0] === 'k') all += t + ' '; return all })()";
	page.run("(document.dispatchEvent(new KeyboardEvent('keydown', {key: 'x', keyCode: 88})), 0)");
	same(page.run(keys), "", "made-up keys aren't reported");
	// Chromium drops keys as long as it holds back a page's first picture, so press until the page itself has seen one.
	// What it has seen, the script must report.
	const std::string whole = "(/kd,32,0.*ku,32,0/.test(seen.join()) + '')";
	bool canPress = true;
	int presses = 0;
	do {
		canPress = harness::pressInPage(*page.view, parent, ' ');
		++presses;
	} while (canPress && page.run(whole) != "true" && presses < 15);
	if (!canPress) skip("keys");
	else {
		harness::pump(1500);
		const auto reported = page.run(keys);
		const auto why =
		    page.run("'the page saw [' + seen.join(' ') + '], the script said [' + log.join('|') + '], errors ['"
		             " + errors.join('|') + '], ' + document.visibilityState + ', focus ' + document.hasFocus()") +
		    ", presses " + std::to_string(presses);
		if (presses > 1) std::printf("     keys came late: %s\n", why.c_str());
		same(page.run(whole), "true", "the page sees a key: " + why);
		same(reported, page.run("seen.join(' ') + ' '"),
		    "the keys that were pressed are reported, each once, whatever the page replaced: " + why);
	}

	// a browser that doesn't let go of its object
	const std::string refusing =
	    "(() => { 'use strict'; const sent = []; const window = {chrome: Object.freeze({webview: {postMessage: (t) =>"
	    " sent.push(t), addEventListener: () => {}}})}; window.parent = window;"
	    " const {post, listen} = " +
	    std::string(PageCore::webView2Transport) + "; listen(() => {}); post('m'); return sent.join() })()";
	same(page.run(refusing), "n,m", "messages work if WebView2 keeps its object in the page");
	page.view.reset();
	harness::closeParent(parent);
}

void testOrigins() {
	{
		Page a("com.example.a"), b("com.example.b"), a2("com.example.a");
		check(a.open() && b.open() && a2.open(), "three pages of two plugins at once");
		const auto first = a.run("location.origin");
		check(first != b.run("location.origin") && first.find("com.example.a") != std::string::npos,
		    "an origin for each plugin", first);
		same(a.run("(localStorage.clear(), localStorage.setItem('k', 'of a'), localStorage.getItem('k'))"), "of a",
		    "localStorage works");
		b.run("localStorage.removeItem('k')");
		same(b.run("localStorage.getItem('k')"), "null", "another plugin doesn't see it");
		std::string seen;
		for (int i = 0; i < 100 && (seen = a2.run("localStorage.getItem('k')")) != "of a"; ++i) harness::pump(50);
		same(seen, "of a", "the plugin's other instance does");
		same(a.run("new Promise((done) => { const r = indexedDB.open('db', 1);"
		           " r.onupgradeneeded = () => r.result.createObjectStore('s');"
		           " r.onsuccess = () => done('ok'); r.onerror = () => done(String(r.error)) })"),
		    "ok", "IndexedDB works");
		same(b.run("indexedDB.databases().then((d) => d.length)"), "0", "and is separate");
	}
	Page later("com.example.a");
	later.open();
	same(later.run("localStorage.getItem('k')"), "of a", "storage stays when the GUI is closed");
	later.run("localStorage.clear()");
}

void testWindows() {
	void *one = harness::openParent(640, 480), *two = harness::openParent(640, 480);
	Page page;
	check(page.open(), "page opens");
	check(harness::hasParent(*page.view, nullptr), "no parent yet");
	check(page.view->attach(one) && harness::hasParent(*page.view, one), "attached");
	page.view->setVisible(true);
	page.view->setSize(500, 300);
	check(waitFor([&] { return harness::sizeOf(*page.view) == harness::Size{500, 300}; }, 3000), "sized");
	same(page.run(
	         "new Promise((done) => { const at = Date.now(), look = () => { const s = innerWidth + 'x' + innerHeight;"
	         " const pixels = innerWidth * devicePixelRatio + 'x' + innerHeight * devicePixelRatio;"
	         " const right = s === '500x300' || pixels === '500x300';"
	         " right || Date.now() - at > 5000 ? done(right ? 'right' : s) : setTimeout(look, 20) }; look() })"),
	    "right", "the page has that size");
	page.view->setVisible(false);
	check(!harness::isVisible(*page.view), "hidden");
	page.view->setVisible(true);
	check(harness::isVisible(*page.view), "shown again");
	page.run("window.kept = 42");
	page.view->detach();
	check(harness::hasParent(*page.view, nullptr), "detached");
	same(page.run("window.kept"), "42", "the page lives on without a parent");
	check(page.view->attach(two) && harness::hasParent(*page.view, two), "attached to another window");
	same(page.run("window.kept"), "42", "with its state");
	check(page.view->attach(one) && harness::hasParent(*page.view, one), "moved without detaching");
	same(page.run("window.kept"), "42", "with its state again");
	check(!page.view->attach(nullptr), "no parent, no attaching");
	page.view.reset();

	int alive = 0;
	for (int i = 0; i < 12; ++i) {
		Page again("com.example.again" + std::to_string(i % 3));
		if (i % 2) again.open(); // the others go while they load
		else again.view = PageView::create(again.options);
		again.view->attach(i % 3 ? one : two);
		alive += i % 2 && again.run("7") == "7";
		if (i % 4 == 0) harness::pump(20);
	}
	check(alive == 6, "opened and closed 12 times", std::to_string(alive));

	Page closing;
	closing.onMessage = [&](const std::string &) { closing.view.reset(); };
	closing.view = PageView::create(closing.options);
	closing.view->attach(one);
	check(waitFor([&] { return !closing.view; }), "closed from inside its own message");

	Page fetching;
	fetching.options.fetch = [&](const std::string &) -> std::optional<PageResource> {
		fetching.view.reset();
		return PageResource{{'x'}, "text/html"};
	};
	fetching.view = PageView::create(fetching.options);
	check(waitFor([&] { return !fetching.view; }), "closed from inside a request");
	harness::pump(200);

#if !defined(_WIN32) && !defined(__APPLE__) // a host that destroys its window before it closes the GUI
	Page left("com.example.left"), beside("com.example.beside");
	left.open(), beside.open();
	beside.view->attach(one);
	for (int i = 0; i < 3; ++i) {
		void *gone = harness::openParent(300, 200);
		left.view->attach(gone);
		left.view->setVisible(true);
		if (i) left.run("window.kept = 43"); // else while it is being shown
		harness::closeParent(gone);
		if (i == 2) left.view->setSize(200, 100);
		harness::pump(500);
		check(harness::hasParent(*left.view, nullptr), "the host's window is gone, and we are out of it");
	}
	same(left.run("window.kept"), "43", "the page lives on");
	same(beside.run("7"), "7", "as do those in other windows");
	check(left.view->attach(two) && harness::hasParent(*left.view, two), "and can go to another one");
	harness::closeParent(two);
	left.view.reset(); // at once
	harness::pump(200);
	two = nullptr;
#endif
	if (two) harness::closeParent(two);
	harness::closeParent(one);
}

void testIsolation() {
	Page plain;
	plain.open();
	same(plain.run("window.crossOriginIsolated + ' ' + typeof SharedArrayBuffer"), "false undefined",
	    "not isolated unless asked");
	Page page;
	page.options.crossOriginIsolated = true;
	page.files["/worker.js"] = "onmessage = (e) => { Atomics.store(new Int32Array(e.data), 0, 5); postMessage(0) }";
	page.open();
	same(page.run("fetch('/worker.js').then((r) => ['opener-policy', 'embedder-policy', 'resource-policy'].map((n) => "
	              "r.headers.get('cross-origin-' + n)).join())"),
	    "same-origin,require-corp,same-origin", "the headers for it");
	if (!harness::isolates())
		return skip("cross-origin isolation: this system ignores the headers of pages that aren't from the web");
	same(page.run("window.crossOriginIsolated"), "true", "cross-origin isolated");
	same(page.run("new Promise((done) => { const b = new SharedArrayBuffer(8), w = new Worker('/worker.js');"
	              " w.onmessage = () => done(new Int32Array(b)[0]); w.onerror = (e) => done('error ' + e.message);"
	              " w.postMessage(b) })"),
	    "5", "SharedArrayBuffer shared with a worker");
}

void testDialogs(bool canReplaceFileDialog) {
	void *parent = harness::openParent(640, 480);
	Page page;
	std::vector<std::string> links, asked;
	std::vector<fs::path> chosen;
	fs::path target;
	bool multiple = false, later = false;
	std::function<void(PageDialogs::Files)> openLater;
	auto &dialogs = page.options.dialogs;
	dialogs.openLink = [&](const std::string &url) { links.push_back(url); };
	dialogs.openFiles = [&](bool many, bool, std::function<void(PageDialogs::Files)> done) {
		multiple = many;
		if (later) openLater = done;
		else done(chosen);
	};
	dialogs.saveFile = [&](const std::string &name, std::function<void(fs::path)> done) {
		asked.push_back("save " + name);
		done(target);
	};
	std::optional<std::string> reply;
	dialogs.message = [&](PageDialogs::Kind kind, const std::string &text, const std::string &initial,
	                      std::function<void(std::optional<std::string>)> done) {
		asked.push_back(std::to_string(int(kind)) + text + "|" + initial);
		done(reply);
	};
	page.files["/other.html"] = kPage;
	page.files["/files.html"] = "x";
	page.open();
	page.view->attach(parent);
	page.view->setVisible(true);

	reply = "typed \xc3\xa9";
	same(page.run("(alert('one'), confirm('two') + prompt('three', 'first'))"), "truetyped \xc3\xa9",
	    "alert, confirm, prompt answered");
	check(asked == std::vector<std::string>{"0one|", "1two|", "2three|first"}, "with their texts");
	reply = {};
	harness::input(*page.view);
	same(page.run("confirm('') + '/' + prompt('')"), "false/null", "cancelled");
	harness::pump(1100); // no other dialog right after a refusal

	const std::string pick = "(() => { const i = document.createElement('input'); i.type = 'file'; i.multiple = MANY;"
	                         " i.onchange = async () => say('=' + (await Promise.all([...i.files].map(async (f) =>"
	                         " f.name + ':' + await f.text()))).join()); i.oncancel = () => say('=cancelled');"
	                         " document.body.append(i); i.click() })()";
	if (canReplaceFileDialog) {
		std::ofstream(temporary / "in one.txt", std::ios::binary) << "first";
		std::ofstream(temporary / "two.txt", std::ios::binary) << "second";
		chosen = {temporary / "in one.txt", temporary / "two.txt"};
		same(page.click(replaced(pick, "MANY", "true")), "in one.txt:first,two.txt:second", "file input");
		check(multiple, "asked for several");
		chosen = {temporary / "two.txt"};
		same(page.click(replaced(pick, "MANY", "false")), "two.txt:second", "file input for one");
		check(!multiple, "asked for one");
		chosen.clear();
		same(page.click(replaced(pick, "MANY", "false")), "cancelled", "file input cancelled");
		harness::pump(1100);
	} else skip("file input: the system's dialog can't be replaced here");

	auto content = [](const fs::path &file) {
		std::ifstream stream(file, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(stream), {});
	};
	target = temporary / "saved here.bin";
	std::ofstream(target, std::ios::binary) << "something longer that was there before";
	const std::string save = "(() => { const a = document.createElement('a');"
	                         " a.href = URL.createObjectURL(new Blob([new Uint8Array([0, 1, 255, 10, 13])]));"
	                         " a.download = 'my file.bin'; document.body.append(a); a.click() })()";
	asked.clear();
	page.clickOnly(save);
	check(waitFor([&] { return content(target) == std::string("\0\1\xff\n\r", 5); }),
	    "a blob is saved where the user says, over an old file");
	check(asked == std::vector<std::string>{"save my file.bin"}, "with the page's file name",
	    asked.empty() ? "" : asked[0]);
	target = temporary / "served.txt";
	page.clickOnly("(() => { const a = document.createElement('a'); a.href = '/files.html';"
	               " a.download = 'x.html'; document.body.append(a); a.click() })()");
	check(waitFor([&] { return content(target) == "x"; }), "a served file is saved");
	target.clear();
	asked.clear();
	page.clickOnly(save);
	waitFor([&] { return !asked.empty(); });
	same(page.run("'alive'"), "alive", "saving cancelled");
	harness::pump(1100);

	// what can't be saved leaves what is there as it was
	target = temporary / "folder";
	fs::create_directories(target);
	std::ofstream(target / "inside.txt") << "kept";
	asked.clear();
	page.clickOnly(save);
	check(waitFor([&] { return asked.size() > 1; }), "a file that can't be saved is reported");
	check(asked.size() > 1 && asked[1][0] == '0' && asked[1].find("folder") != std::string::npos, "with its name",
	    asked.empty() ? "" : asked.back());
	same(content(target / "inside.txt"), "kept", "a folder in its place stays");
	target = temporary / "old.txt";
	std::ofstream(target) << "old";
	asked.clear();
	page.clickOnly("(() => { const a = document.createElement('a'); a.href = '/missing.txt';"
	               " a.download = ''; document.body.append(a); a.click() })()");
	check(waitFor([&] { return asked.size() > 1; }), "nor one that isn't there");
	same(content(target), "old", "the old file stays");

	const auto downloads = [](const std::vector<std::pair<std::string, std::string>> &links) {
		std::string js = "(() => { const a = document.createElement('a'); document.body.append(a);";
		for (const auto &[name, href] : links) js += "a.download = '" + name + "'; a.href = " + href + "; a.click();";
		return js + " })()";
	};
	const auto blob = [](const std::string &text) { return "URL.createObjectURL(new Blob(['" + text + "']))"; };
	const std::string served = "'/files.html'";
#ifndef _WIN32
	// links, and who may read a file
	const auto mode = [](const fs::path &file) { return int(fs::status(file).permissions()) & 07777; };
	const auto real = temporary / "folder" / "real.txt", way = temporary / "folder" / "way.txt";
	std::ofstream(real) << "old";
	fs::permissions(real, fs::perms::owner_read | fs::perms::owner_write | fs::perms::set_uid | fs::perms::set_gid);
	fs::create_symlink("real.txt", way);
	for (const bool isBlob : {true, false}) {
		const std::string what = isBlob ? "a blob" : "a served file", wanted = isBlob ? "new" : "x";
		target = way;
		asked.clear();
		page.requests.push_back("nothing");
		page.clickOnly(downloads({{"way.txt", isBlob ? blob("new") : served}}));
		check(waitFor([&] { return content(real) == wanted; }) && fs::is_symlink(way),
		    what + " goes where a link leads",
		    "holds \"" + content(real) + "\", last served " + page.requests.back() + ", asked " +
		        std::to_string(asked.size()) + ": " + (asked.empty() ? "" : asked.back()));
		harness::pump(1500); // time for a second one, see PageDownloads
		check(asked.size() == 1, "and is asked for once", std::to_string(asked.size()));
		check(mode(real) == 0600, "to be read by the same people", std::to_string(mode(real)));
	}
	{ // a large one, and before it is complete a small one to the same place
		target = way;
		asked.clear();
		page.clickOnly(downloads({{"large", "URL.createObjectURL(new Blob([new Uint8Array(200 << 20)]))"}}));
		check(waitFor([&] { return !asked.empty(); }), "a large file is on its way");
		page.clickOnly(downloads({{"small", served}}));
		check(waitFor([&] { return content(real) == "x"; }), "a small one to the same place is there");
		harness::pump(4000);
		check(fs::file_size(real) == 1, "and stays, as the user chose it last", std::to_string(fs::file_size(real)));
		check(asked == std::vector<std::string>{"save large", "save small"}, "without a message");
	}
	target = temporary / "folder" / "nowhere.txt";
	fs::create_symlink("gone/nowhere", target);
	for (const auto &href : {blob("new"), served}) {
		asked.clear();
		page.clickOnly(downloads({{"nowhere.txt", href}}));
		check(waitFor([&] { return asked.size() > 1; }) && asked[1].find("leads nowhere") != std::string::npos,
		    "a link that leads nowhere is reported", asked.empty() ? "" : asked.back());
	}
	if (const char *small = std::getenv("WEBVIEW_TEST_SMALL_VOLUME")) { // of about 1 MB
		target = fs::path{small} / "big.bin";
		asked.clear();
		page.clickOnly(downloads({{"big.bin", "URL.createObjectURL(new Blob([new Uint8Array(8 << 20)]))"}}));
		check(waitFor([&] { return asked.size() > 1; }) && asked[1].find("couldn") != std::string::npos &&
		          asked[1].find("999") == std::string::npos,
		    "no room is reported", asked.empty() ? "" : asked.back());
		std::printf("   %s\n", asked.back().c_str());
		check(!fs::exists(target), "and leaves no half file");
	} else skip("no room: needs WEBVIEW_TEST_SMALL_VOLUME");
#endif
	{ // several files of one click, the first dialog still open
		std::vector<std::pair<std::string, std::function<void(fs::path)>>> open;
		const auto usual =
		    std::exchange(dialogs.saveFile, [&](const std::string &name, std::function<void(fs::path)> done) {
			    open.emplace_back(name, std::move(done));
		    });
		Page several;
		several.options.dialogs = dialogs;
		several.files["/files.html"] = "x";
		several.files["/other.txt"] = "y";
		several.open();
		several.view->attach(parent);
		several.view->setVisible(true);
		const auto folder = temporary / "folder";
		reply = {};
		links.clear();
		several.clickOnly("(() => { confirm('Really?'); window.open('https://example.com/help'); })()");
		harness::pump(300);
		harness::run(*several.view,
		    downloads({{"a.wav", blob("a")}, {"b.mid", blob("b")}, {"c.txt", served}, {"d.txt", "'/other.txt'"}}));
		waitFor([&] { return !open.empty(); });
		harness::pump(700);
		check(open.size() == 1, "four files, one dialog", std::to_string(open.size()));
		std::string names;
		for (size_t i = 0; i < 4 && waitFor([&] { return open.size() > i; }, 5000); ++i) {
			names += open[i].first + " ";
			open[i].second(folder / open[i].first);
		}
		// the web view decides in which order they start
		check(names.size() == 24 && names.find("a.wav") != std::string::npos &&
		          names.find("b.mid") != std::string::npos && names.find("c.txt") != std::string::npos &&
		          names.find("d.txt") != std::string::npos,
		    "then the others, after a no to a question", names);
		check(waitFor(
		          [&] {
			          return content(folder / "a.wav") == "a" && content(folder / "b.mid") == "b" &&
			                 content(folder / "c.txt") == "x" && content(folder / "d.txt") == "y";
		          },
		          5000),
		    "all of them saved");
		open.clear();
		harness::pump(1100);
		const auto before = asked.size();
		several.clickOnly(downloads({{"a", blob("a")}, {"b", blob("b")}}));
		waitFor([&] { return !open.empty(); });
		harness::pump(500);
		if (!open.empty()) open[0].second({});
		harness::pump(500);
		check(open.size() == 1, "cancelling one drops the others", std::to_string(open.size()));
		harness::pump(6000);
		check(open.size() == 1 && asked.size() == before + 1 &&
		          asked.back().find("wasn't saved either") != std::string::npos,
		    "they don't come later, but may be an earlier click's: said once", asked.empty() ? "" : asked.back());
		several.clickOnly(downloads({{"c", blob("c")}}));
		check(waitFor([&] { return open.size() == 2; }, 5000), "the next click works");
		if (open.size() == 2) open[1].second({});
		harness::pump(1100);
		open.clear();
		// as large as real ones: WebKit needs a moment until it has them
		for (const std::string size : {"100000", "3000000", "50 << 20"}) {
			std::string js = "(() => { for (const name of ['m', 'n']) { const a = document.createElement('a');"
			                 " a.download = name; a.href = URL.createObjectURL(new Blob([new Uint8Array(" +
			                 size + ")])); document.body.append(a); a.click() } })()";
			several.clickOnly(js);
			std::string got;
			for (size_t i = 0; i < 2 && waitFor([&] { return open.size() > i; }, 10000); ++i) {
				got += open[i].first;
				open[i].second(folder / open[i].first);
			}
			const auto length = [&](const char *name) {
				std::error_code none;
				return fs::exists(folder / name, none) ? fs::file_size(folder / name, none) : 0;
			};
			check(waitFor([&] { return length("m") > 99999 && length("m") == length("n"); }, 10000) && got.size() == 2,
			    "two files of " + size, got);
			harness::pump(1200);
			check(open.size() == 2, "each asked for once", std::to_string(open.size()));
			fs::remove(folder / "m"), fs::remove(folder / "n");
			open.clear();
		}
		several.clickOnly("(() => { const a = document.createElement('a'); a.download = 'loose';"
		                  " a.href = URL.createObjectURL(new Blob(['x'])); a.click() })()");
		check(waitFor([&] { return open.size() == 1; }, 5000), "a link outside of the document");
		if (!open.empty()) open[0].second({});
		harness::pump(1100);
		open.clear();
		asked.clear();
		const auto takenBack =
		    "(() => { for (const name of ['p', 'q']) { const a = document.createElement('a'); a.download = name;"
		    " a.href = URL.createObjectURL(new Blob([name])); document.body.append(a); a.click();"
		    " URL.revokeObjectURL(a.href) } })()";
		several.clickOnly(takenBack);
		size_t answered = 0;
		waitFor(
		    [&] { // a message waits until the dialog is closed
			    if (open.size() > answered) open[answered].second(folder / open[answered].first), ++answered;
			    return open.size() + asked.size() == 2;
		    },
		    10000);
		harness::pump(300);
		check(open.size() + asked.size() == 2, "a file the page takes back before it is read is saved or reported",
		    asked.empty() ? std::to_string(open.size()) : asked[0]);
		several.view.reset();
		dialogs.saveFile = usual;
	}
	{
		std::vector<std::pair<std::string, std::function<void(fs::path)>>> open;
		Page many;
		many.options.dialogs = dialogs;
		many.options.dialogs.notice = [told = many.notices](const std::string &text) { told->push_back(text); };
		many.options.dialogs.saveFile = [&](const std::string &name, std::function<void(fs::path)> done) {
			open.emplace_back(name, std::move(done));
		};
		many.files["/files.html"] = "x";
		many.open();
		many.view->attach(parent);
		many.view->setVisible(true);
		const auto folder = temporary / "folder";
		std::vector<std::pair<std::string, std::string>> twelve;
		for (int i = 0; i < 12; ++i) twelve.emplace_back("f" + std::to_string(i), blob("x"));
		asked.clear();
		many.clickOnly(downloads(twelve));
		std::string names;
		for (size_t i = 0; i < 8 && waitFor([&] { return open.size() > i; }, 10000); ++i) {
			names += open[i].first + " ";
			open[i].second(folder / open[i].first);
		}
		harness::pump(1500);
		check(open.size() == 8 && names.find("download") == std::string::npos, "twelve files at once: eight, by name",
		    names);
		check(asked.size() == 1 && asked[0].find("and 3 more") != std::string::npos, "and one message for the others",
		    asked.empty() ? "" : asked[0]);
		for (const auto &href : {blob("x"), served}) {
			open.clear();
			many.clickOnly(downloads({{"../../.x\\u202Ey", href}}));
			waitFor([&] { return !open.empty(); }, 5000);
			same(open.empty() ? "" : open[0].first, "xy", "a dialog gets a harmless name");
			if (!open.empty()) open[0].second({});
			harness::pump(1100);
		}
#ifndef _WIN32
		if (harness::finishesWithoutView()) { // it fails when nobody is there any more
			open.clear();
			many.clickOnly(downloads({{"late", blob("x")}}));
			waitFor([&] { return !open.empty(); }, 5000);
			if (!open.empty()) open[0].second(folder / "late");
			fs::create_directories(folder / "late");
			many.view.reset();
			check(waitFor([&] { return !many.notices->empty(); }, 5000) &&
			          many.notices->at(0).find("late") != std::string::npos,
			    "a file that fails after the view is closed is reported");
		} else skip("a download ends with its view");
#endif
	}
#ifndef _WIN32 // where WebView2 writes the files
	{          // a message that waits behind a dialog when the view is closed
		Page two;
		std::vector<std::function<void(fs::path)>> open;
		two.options.dialogs.saveFile = [&](const std::string &, std::function<void(fs::path)> done) {
			open.push_back(std::move(done));
		};
		two.files["/files.html"] = "x";
		two.open();
		two.view->attach(parent);
		two.view->setVisible(true);
		two.clickOnly(downloads({{"first", served}, {"second", served}}));
		waitFor([&] { return !open.empty(); }, 5000);
		harness::pump(300);
		if (!open.empty()) open[0](temporary / "folder"); // can't be written to
		check(open.size() == 2 && two.notices->empty(), "the next dialog is open", std::to_string(open.size()));
		two.view.reset();
		check(two.notices->size() == 1 && two.notices->at(0).find("couldn") != std::string::npos,
		    "the message that waited for it is shown without the view", std::to_string(two.notices->size()));
	}
#endif
#ifdef __APPLE__
	{ // the view is in no window
		Page alone;
		alone.options.dialogs.saveFile = [&](const std::string &, std::function<void(fs::path)> done) {
			done(temporary / "folder" / "late");
		};
		alone.open();
		alone.clickOnly(downloads({{"alone", blob("x")}}));
		check(waitFor([&] { return !alone.notices->empty(); }, 5000), "a message without a window is not dropped");
	}
#endif
#ifndef _WIN32                                 // where WebView2 fetches the file
	for (const bool isThere : {true, false}) { // the plugin closes the view when it is asked for the file to save
		Page closing;
		const auto file = temporary / "folder" / "closing";
		std::ofstream(file) << "old";
		closing.options.dialogs.saveFile = [&](const std::string &, std::function<void(fs::path)> done) { done(file); };
		closing.options.fetch = [&, isThere](const std::string &path) -> std::optional<PageResource> {
			if (path == "/index.html") return PageResource{{kPage, kPage + std::strlen(kPage)}, ""};
			closing.view.reset();
			if (!isThere) return {};
			return PageResource{{'n', 'e', 'w'}, ""};
		};
		closing.open();
		closing.view->attach(parent);
		closing.view->setVisible(true);
		closing.clickOnly(downloads({{"closing", served}}));
		waitFor([&] { return !closing.view; }, 5000);
		harness::pump(200);
		if (isThere) check(content(file) == "new", "a served file is saved although the view closes", content(file));
		else
			check(content(file) == "old" && closing.notices->size() == 1, "or the user hears that it isn't",
			    std::to_string(closing.notices->size()));
	}
#endif
	{ // half a character: some systems have no UTF-8 for it
		Page half;
		half.options.dialogs = dialogs;
		std::vector<std::string> names;
		half.options.dialogs.saveFile = [&](const std::string &name, std::function<void(fs::path)> done) {
			names.push_back(name);
			done(temporary / "folder" / "half");
		};
		half.files["/x"] = "x";
		half.open();
		half.view->attach(parent);
		half.view->setVisible(true);
		asked.clear();
		reply = "";
		same(half.run("(alert('a\\uD800b'), prompt('\\uDC00', '\\uD800'), 'alive')"), "alive",
		    "a message with half a character");
		check(asked.size() == 2, "is shown", std::to_string(asked.size()));
		harness::run(*half.view, downloads({{"\\uD800", "'data:,1'"}}));
		same(half.run("'alive'"), "alive", "a file nobody clicked for");
		harness::pump(1500); // the answers above allow it one
		for (const auto &href : {blob("x"), std::string{"'/x'"}, std::string{"'/%E0%80%AF%F4%90%80%80?\\uD800'"}}) {
			names.clear();
			half.clickOnly(downloads({{"a\\uD800b.txt", href}}));
			check(waitFor([&] { return !names.empty(); }, 5000) && names[0].front() == 'a' &&
			          names[0].find("b.txt") != std::string::npos,
			    "a file name with one", names.empty() ? "" : names[0]);
			harness::pump(200);
		}
		names.clear();
		half.clickOnly(downloads({{"", "'/%E0%80%AF%F4%90%80%80'"}}));
		check(waitFor([&] { return !names.empty(); }, 5000) && names[0] == "download", "an address that is no text",
		    names.empty() ? "" : names[0]);
		reply = {};
	}
	{ // the second click's file is cancelled while the first one's is being made
		Page two;
		two.options.dialogs = dialogs;
		std::vector<std::pair<std::string, std::function<void(fs::path)>>> open;
		two.options.dialogs.saveFile = [&](const std::string &name, std::function<void(fs::path)> done) {
			open.emplace_back(name, std::move(done));
		};
		two.open();
		two.view->attach(parent);
		two.view->setVisible(true);
		two.clickOnly("setTimeout(() => " + downloads({{"slow", blob("x")}}) + ", 3000)");
		two.clickOnly(downloads({{"quick", blob("x")}}));
		waitFor([&] { return !open.empty(); }, 5000);
		if (!open.empty()) open[0].second({});
		check(waitFor([&] { return open.size() == 2 && open[1].first == "slow"; }, 8000),
		    "another click's file still comes");
		two.clickOnly(downloads({{"beside", blob("x")}}));
		harness::pump(1000);
		if (open.size() == 2) open[1].second({});
		check(waitFor([&] { return open.size() == 3 && open[2].first == "beside"; }, 5000),
		    "also one clicked beside a dialog that is cancelled");
		if (open.size() == 3) open[2].second({});
		harness::pump(1100);
		if (harness::holdKey(*two.view)) { // pressed, and released in another window
			open.clear();
			two.clickOnly("0");
			harness::run(*two.view, downloads({{"k", blob("x")}}));
			waitFor([&] { return !open.empty(); }, 5000);
			for (int i = 0; i < 4 && !open.empty(); ++i) { // no click is left
				open.back().second({});
				harness::pump(1100);
				const auto before = open.size();
				harness::run(*two.view, downloads({{"k" + std::to_string(i), blob("x")}}));
				harness::pump(800);
				if (open.size() == before) break;
			}
			const auto before = open.size();
			harness::holdKey(*two.view);
			harness::run(*two.view, downloads({{"key", blob("x")}}));
			check(waitFor([&] { return open.size() > before; }, 5000),
			    "the same key counts again after the focus was away");
			if (open.size() > before) open.back().second({});
			harness::pump(1100);
		}
	}
	{ // two exports, both done after the second click
		Page both;
		both.options.dialogs = dialogs;
		std::vector<std::function<void(fs::path)>> open;
		both.options.dialogs.saveFile = [&](const std::string &, std::function<void(fs::path)> done) {
			open.push_back(std::move(done));
		};
		both.open();
		both.view->attach(parent);
		both.view->setVisible(true);
		asked.clear();
		both.clickOnly("0");
		both.clickOnly(downloads({{"a", blob("x")}}) + ";" + downloads({{"b", blob("x")}}));
		waitFor([&] { return !open.empty(); }, 5000);
		harness::pump(1000);
		if (!open.empty()) open[0]({});
		check(
		    waitFor([&] { return !asked.empty(); }, 5000) && asked[0].find("wasn't saved either") != std::string::npos,
		    "one is cancelled, and the user hears of the other", asked.empty() ? "" : asked[0]);
	}
	if (harness::noticesWithoutWindow()) {
		Page alone;
		alone.open();
		for (int i = 0; i < 8; ++i) harness::run(*alone.view, downloads({{"n", blob("x")}})), harness::pump(1000);
		check(alone.notices->size() == 1, "one message of the system without input",
		    std::to_string(alone.notices->size()));
		harness::input(*alone.view);
		check(waitFor([&] { return alone.notices->size() == 2; }, 7000), "and the next after some");
	}
	for (const bool isRefused : {true, false}) { // the host closes the view when it hears of a file that isn't saved
		Page closing;
		const std::string own(1000, 'x');
		size_t alive = 0;
		closing.options.dialogs.saveFile = [&](const std::string &, std::function<void(fs::path)> done) {
			done(temporary / "folder");
		};
		closing.options.dialogs.notice = [&closing, &alive, own](const std::string &) {
			closing.view.reset();
			alive = size_t(std::count(own.begin(), own.end(), 'x'));
		};
		closing.open();
		if (harness::noticesWithoutWindow()) {
			if (isRefused) harness::run(*closing.view, downloads({{"n", blob("x")}}));
			else closing.clickOnly(downloads({{"n", blob("x")}}));
			check(waitFor([&] { return alive == 1000; }, 5000), "closed from inside its notice");
		}
	}
	{
		PageOptions options; // `message` belongs to the view's host, which may be gone
		options.dialogs.message = [](auto, const auto &, const auto &, auto) { check(false, "not called"); };
		const auto page = std::make_shared<PageCore>(options, "wclap", "");
		check(!page->notice("x"), "without a function for notices the system shows them");
	}
	{
		Page made; // nobody clicked here
		made.options.dialogs = dialogs;
		made.options.pluginName = "Test Synth";
		made.open();
		made.view->attach(parent);
		made.view->setVisible(true);
		asked.clear();
		for (int i = 0; i < 3; ++i) harness::run(*made.view, save), harness::pump(300);
		check(asked.size() == 1 && asked[0].find("\"my file.bin\"") == 1 &&
		          asked[0].find("from Test Synth") != std::string::npos,
		    "a file nobody clicked for: said once", asked.empty() ? "" : asked[0]);
		check(waitFor([&] { return asked.size() == 2; }, 8000) && asked[1].find("from Test Synth") != std::string::npos,
		    "and the others a little later", asked.empty() ? "" : asked.back());
		if (harness::canShowBoxes()) { // the last one's view closes before its message is due
			made.options.dialogs.notice = {};
			made.open();
			made.view->attach(parent);
			made.view->setVisible(true);
			asked.clear();
			harness::run(*made.view, save);
			check(waitFor([&] { return asked.size() == 1; }, 5000), "a message in the window");
			harness::run(*made.view, save);
			harness::pump(1500);
			const auto before = std::chrono::steady_clock::now();
			made.view.reset();
			const auto took = std::chrono::duration<double>(std::chrono::steady_clock::now() - before).count();
			const auto text = harness::closeBox("Test Synth");
			check(text.find("\"my file.bin\"") == 0, "and the system's without it", text);
			check(took < 2, "which the view doesn't wait for", std::to_string(took) + " s");
		} else skip("the system's own message box: it would be seen");
		Page flood; // and asks for many
		flood.options.dialogs = dialogs;
		flood.open();
		flood.view->attach(parent);
		flood.view->setVisible(true);
		asked.clear();
		harness::run(*flood.view,
		    "(() => { for (let i = 0; i < 100; ++i) { const a = document.createElement('a');"
		    " a.download = 'x'; a.href = 'data:,' + i; document.body.append(a); a.click() } })()");
		harness::pump(7000);
		check(asked.size() == 1 && asked[0].find(" more from") != std::string::npos, "a hundred files: said once",
		    std::to_string(asked.size()) + (asked.empty() ? "" : asked[0]));
	}
	reply = {};
	fs::remove_all(temporary / "folder");
	harness::pump(1100);

	size_t files = 0;
	for ([[maybe_unused]] const auto &file : fs::directory_iterator(temporary)) ++files;
	check(files == (canReplaceFileDialog ? 5 : 3), "nothing else is left over", std::to_string(files));
	for (const auto *name : {"saved here.bin", "served.txt"}) {
		if (const int mark = harness::quarantined((temporary / name).string()); mark < 0) skip("quarantine");
		else check(mark == 1, std::string("marked as from a page: ") + name);
	}

	auto link = [&](const std::string &js) {
		links.clear();
		page.clickOnly(js);
		waitFor([&] { return !links.empty(); }, 1500);
		harness::pump(50);
		const std::string got = links.empty() ? "" : links[0];
		const auto here = page.run("location.pathname");
		return got + (links.size() > 1 ? " twice" : "") + (here == "/index.html" ? "" : " and left to " + here);
	};
	auto anchor = [&](const std::string &href, const std::string &to) {
		return "(() => { const a = document.createElement('a'); a.href = '" + href + "'; a.target = '" + to +
		       "'; document.body.append(a); a.click() })()";
	};
	same(link(anchor("https://example.com/a?b=c#d", "")), "https://example.com/a?b=c#d", "link opens in the browser");
	same(link(anchor("https://example.com/new", "_blank")), "https://example.com/new", "link for a new window too");
	same(link("(() => { window.open('https://example.com/open') })()"), "https://example.com/open", "window.open too");
	same(link(anchor("mailto:a@example.com", "")), "mailto:a@example.com", "mailto");
	same(link(anchor("file:///etc/passwd", "")), "", "no file: links");
	links.clear();
	page.clickOnly("(() => { for (let i = 0; i < 5; ++i) { const a = document.createElement('a');"
	               " a.href = 'https://example.com/' + i; document.body.append(a); a.click();"
	               " window.open('https://example.com/w' + i) } })()");
	harness::pump(1000);
	check(links.size() == 1, "one link for a click, not ten", std::to_string(links.size()));
	links.clear();
	asked.clear();
	harness::run(*page.view, anchor("https://example.com/made-up", ""));
	if (canReplaceFileDialog) harness::run(*page.view, replaced(pick, "MANY", "false"));
	harness::pump(1000);
	check(links.empty() && asked.empty(), "a click the page makes itself opens nothing", links.empty() ? "" : links[0]);
	page.messages.clear();
	harness::input(*page.view);
	page.run("(() => { for (let i = 0; i < 20; ++i) alert(i) })()");
	check(asked.size() == 3, "20 messages in a row: three are shown", std::to_string(asked.size()));
	if (harness::tellsFrames()) {
		asked.clear();
		page.run(
		    "new Promise((done) => { const f = document.createElement('iframe'); f.onload = done; f.srcdoc = `<script>"
		    "onmessage = () => { alert('frame'); for (const to of ['', '_blank']) { const a ="
		    " document.createElement('a'); a.href = 'https://example.com/frame'; a.target = to;"
		    " document.body.append(a); a.click() } }<\\/script>`; document.body.append(f); window.inner = f })");
		page.clickOnly("inner.contentWindow.postMessage('go', '*')");
		harness::pump(1000);
		check(links.empty() && asked.empty(), "a frame in the page asks for nothing", links.empty() ? "" : links[0]);
	} else skip("frames: the web view doesn't tell them apart");
	if (harness::hasClipboardToItself()) {
		const std::string copy = "(() => { const t = document.createElement('textarea'); t.value = 'copied';"
		                         " document.body.append(t); t.select(); const done = document.execCommand('copy');"
		                         " t.remove(); return done })()";
		harness::pump(6000);
		same(page.run(copy), "false", "a page can't copy on its own");
		same(page.click("say('=' + " + copy + ")"), "true", "but on a click");
		same(page.click("navigator.clipboard.writeText('x').then(() => say('=ok'), (e) => say('=' + e))"), "ok",
		    "with the new function, too");
	} else skip("clipboard: the user's");
	links.clear();
	harness::pump(6000); // a click counts for some seconds
	page.run("(window.open('https://example.com/popup'), 0)");
	harness::pump(500);
	check(links.empty(), "no window.open without a click");
	page.run("(location.href = 'https://example.com/away', 0)");
	harness::pump(500);
	same(page.run("location.pathname"), "/index.html", "the page can't take the window elsewhere");
	page.messages.clear();
	page.run("(setTimeout(() => { location.href = '/other.html' }), 0)");
	check(waitFor([&] { return page.has("hello"); }), "but to its own pages");
	same(page.run("location.pathname"), "/other.html", "which work");

	if (canReplaceFileDialog) { // closed while a dialog is open
		later = true;
		page.clickOnly(replaced(pick, "MANY", "false"));
		check(waitFor([&] { return bool(openLater); }), "a file dialog is open");
		page.view.reset();
		harness::pump(50);
		if (openLater) openLater({temporary / "two.txt"});
		check(true, "closed with an open dialog, answered later");
	}
	page.view.reset();

	// each dialog's function may close the view it was called for
	for (const std::string what : {"link", "save", "message", "files"}) {
		if (what == "files" && !canReplaceFileDialog) continue;
		Page closing;
		const std::vector<char> own(1000, 'x'); // what the function brings along must live until it returns
		size_t alive = 0;
		const auto close = [&closing, &alive, own] {
			closing.view.reset();
			alive = size_t(std::count(own.begin(), own.end(), 'x'));
		};
		auto &d = closing.options.dialogs;
		d.openLink = [close](const std::string &) { close(); };
		d.saveFile = [close](const std::string &, const std::function<void(fs::path)> &done) {
			close();
			done("/nowhere/at all");
		};
		d.message = [close](PageDialogs::Kind, const std::string &, const std::string &,
		                const std::function<void(std::optional<std::string>)> &done) {
			close();
			done("late");
		};
		d.openFiles = [close](bool, bool, const std::function<void(PageDialogs::Files)> &done) {
			close();
			done({});
		};
		closing.open();
		closing.view->attach(parent);
		closing.clickOnly(what == "link"      ? anchor("https://example.com/x", "")
		                  : what == "save"    ? save
		                  : what == "message" ? "alert('x')"
		                                      : replaced(pick, "MANY", "false"));
		waitFor([&] { return alive > 0; }, 5000);
		harness::pump(200);
		check(alive == 1000 && !closing.view, "closed from inside its dialog: " + what);
	}
	harness::closeParent(parent);
}

void testLook() {
	void *parent = harness::openParent(300, 200);
	Page page;
	page.files["/index.html"] =
	    std::string(kPage) +
	    "<div id=box style='width:100px;height:60px;overflow:auto'><div style='height:900px'></div></div>"
	    "<input id=field><button id=button>b</button><div style='height:3000px'></div>";
	page.open();
	page.view->attach(parent);
	page.view->setSize(300, 200);
	page.view->setVisible(true);
	same(page.run("box.clientWidth + ' ' + (innerWidth - document.documentElement.clientWidth)"), "100 0",
	    "no room taken by scroll bars");
	same(page.run("(box.scrollTop = 50, box.scrollTop)"), "50", "parts of the page still scroll");
	same(page.run("getComputedStyle(document.documentElement).overflowY"), "hidden", "the page as a whole doesn't");
	same(page.run("(() => { let seen = 0; box.addEventListener('contextmenu', () => ++seen);"
	              " const e = new MouseEvent('contextmenu', {bubbles: true, cancelable: true}); box.dispatchEvent(e);"
	              " return seen + ' ' + e.defaultPrevented })()"),
	    "1 true", "context menu: the page hears of it, the browser's doesn't come");

	if (const int clear = harness::transparent(*page.view); clear < 0) skip("transparent background");
	else check(clear == 1, "transparent background");
	if (const int lock = harness::grantsPointerLock(*page.view); lock < 0) skip("pointer lock: needs a real click");
	else check(lock == 1, "pointer lock is granted when the system asks");

	page.run("(window.keys = [], window.use = false, window.takes = 0,"
	         " addEventListener('keydown', (e) => { keys.push(e.key); if (use) e.preventDefault();"
	         " for (const end = performance.now() + takes; performance.now() < end;); }),"
	         " addEventListener('keyup', (e) => use && e.preventDefault()), 0)");
	const int space = harness::unusedKeys(*page.view, parent, ' ');
	if (space < 0) {
		skip("keys for the host: " + harness::whyNoKeys());
		page.run("(keys.length = 0, 0)");
		if (harness::pressInPage(*page.view, parent, ' ')) {
			same(page.run("keys.join()"), " ", "the page gets the space bar");
			page.run("(field.focus(), 0)");
			harness::pressInPage(*page.view, parent, 'a');
			same(page.run("field.value"), "a", "and a text field what is typed");
		}
	} else {
		check(space == 2, "the host gets the space bar if the page doesn't use it", std::to_string(space));
		same(page.run("keys.join()"), " ", "after the page has seen it");
		page.run("window.use = true");
		check(harness::unusedKeys(*page.view, parent, ' ') == 0, "not if the page uses it");
		page.run("(window.use = false, field.focus(), 0)");
		const int typed = harness::unusedKeys(*page.view, parent, 'a'); // a key's release is nobody's
		check(typed <= 1, "not what is typed into a text field", std::to_string(typed));
		same(page.run("field.value"), "a", "which gets it");
		page.run("(field.blur(), 0)");
		const int after = harness::unusedKeys(*page.view, parent, ' ');
		check(after == 2, "again after leaving the field",
		    std::to_string(after) + " (" + harness::keyOrder() + "), the page saw " +
		        page.run("keys.join('|') + ' in ' + document.activeElement.tagName"));
		if (harness::keyOrder().empty()) skip("keys for a slow page: the system has to say that they are still down");
		else {
			page.run("window.takes = 700"); // longer than the key is down
			harness::unusedKeys(*page.view, parent, ' ');
			same(harness::keyOrder(), "du", "the host gets both from a slow page, too");
			page.run("window.use = true");
			harness::unusedKeys(*page.view, parent, ' ');
			same(harness::keyOrder(), "", "and none that it uses");
			page.run("(window.use = false, window.takes = 0)");
			harness::unusedKeys(*page.view, parent, ' ');
			same(harness::keyOrder(), "du", "nor later");
		}
	}
	page.view.reset();
	harness::closeParent(parent);
}

} // namespace

// page-view-test [library with copy-test, "" for none] [only this part]
int main(int argc, char **argv) {
	const auto now = std::chrono::system_clock::now().time_since_epoch().count();
	temporary = fs::temp_directory_path() / ("wclap-webview-test-" + std::to_string(now));
	fs::create_directories(temporary);
	testCore();
	testVisit();
	testKeys();
	testLimits();
	if (!harness::start()) {
		std::printf("FAIL no display\n");
		return 1;
	}
#ifdef _WIN32
	const bool fileDialog = false;
#else
	const bool fileDialog = true;
#endif
	const std::string library = argc > 1 ? argv[1] : "", only = argc > 2 ? argv[2] : "";
	auto part = [&](const char *name, const std::function<void()> &test) {
		if (!only.empty() && only != name) return;
		std::printf("-- %s (%.1f s)\n", name, seconds());
		std::fflush(stdout);
		test();
	};
	part("files", testFiles);
	part("messages", testMessages);
	part("privileges", testPrivileges);
	part("sharedworld", testSharedWorld);
	part("origins", testOrigins);
	part("windows", testWindows);
	part("isolation", testIsolation);
	part("dialogs", [&] {
		if (harness::canInput()) testDialogs(fileDialog);
		else skip("dialogs: need a person's click");
	});
	part("look", testLook);
	part("copies", [&] {
		if (library.empty()) return skip("two copies of the code: only macOS shares class names");
		void *parent = harness::openParent(300, 200);
		check(harness::copies(library, parent) == 1, "two copies of the code in one process, no class in common");
		harness::closeParent(parent);
	});
	std::error_code ignored;
	fs::remove_all(temporary, ignored);
	std::printf("%d passed, %d failed, %d skipped\n", passed, failed, skipped);
	return failed ? 1 : 0;
}

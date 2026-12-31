#include "page-core.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>

namespace wclap_bridge {

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

bool startsWith(std::string_view text, std::string_view start) {
	return text.size() >= start.size() &&
	       std::equal(start.begin(), start.end(), text.begin(), [](char a, char b) { return lower(a) == lower(b); });
}

int hexDigit(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

// "scheme:" at the start, or nothing
std::string_view schemeOf(std::string_view url) {
	for (size_t i = 0; i < url.size(); ++i) {
		const char c = lower(url[i]);
		if (c == ':') return i ? url.substr(0, i + 1) : std::string_view{};
		if (!(c >= 'a' && c <= 'z') && !(i && ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))) break;
	}
	return {};
}

// scheme://authority of a URL that has one
std::string_view originOf(std::string_view url) {
	const auto scheme = schemeOf(url);
	if (scheme.empty() || url.substr(scheme.size(), 2) != "//") return {};
	const auto end = url.find_first_of("/?#", scheme.size() + 2);
	return url.substr(0, end);
}

bool isOrigin(std::string_view url, std::string_view origin) {
	const auto own = originOf(url);
	return !own.empty() && own.size() == origin.size() && startsWith(own, origin);
}

// What a URL can't contain, percent-encoded; what is encoded stays as it is
std::string encodeUrl(std::string_view url) {
	std::string encoded;
	for (const char c : url) {
		const auto byte = static_cast<unsigned char>(c);
		if (byte > 0x20 && byte < 0x7f && std::string_view{"\"<>[\\]^`{|}"}.find(c) == std::string_view::npos) {
			encoded += c;
			continue;
		}
		char hex[4];
		std::snprintf(hex, sizeof(hex), "%%%02X", byte);
		encoded += hex;
	}
	return encoded;
}

// Base64. A page that doesn't listen (or hangs) mustn't fill the memory, nor one that talks too much.
constexpr size_t kMaxWaiting = 64 * 1024 * 1024, kMaxFromPage = 64 * 1024 * 1024;

} // namespace

std::string pageHostName(std::string_view pluginId) {
	std::string host;
	for (const char c : pluginId.substr(0, 180)) {
		const char l = lower(c);
		const bool valid = (l >= 'a' && l <= 'z') || (l >= '0' && l <= '9') || l == '-' || l == '.';
		host += valid ? l : '-';
	}
	std::string cleaned;
	for (size_t start = 0; start <= host.size();) { // label by label: not empty, not too long, no "-" at the ends
		const auto end = std::min(host.find('.', start), host.size());
		auto label = std::string_view{host}.substr(start, std::min<size_t>(end - start, 60));
		while (!label.empty() && label.front() == '-') label.remove_prefix(1);
		while (!label.empty() && label.back() == '-') label.remove_suffix(1);
		if (!label.empty()) cleaned.append(cleaned.empty() ? "" : ".").append(label);
		start = end + 1;
	}
	if (!cleaned.empty() && cleaned == pluginId) return cleaned;
	uint64_t hash = 0xcbf29ce484222325; // FNV-1a: ids that look alike now still differ
	for (const char c : pluginId) hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3;
	char label[24];
	std::snprintf(label, sizeof(label), "id%016llx", static_cast<unsigned long long>(hash));
	return cleaned.empty() ? label : cleaned + "." + label;
}

std::string pageMimeType(std::string_view path) {
	path = path.substr(0, path.find_first_of("?#"));
	const auto dot = path.find_last_of("./");
	std::string extension;
	if (dot != std::string_view::npos && path[dot] == '.')
		std::transform(path.begin() + ptrdiff_t(dot) + 1, path.end(), std::back_inserter(extension), lower);
	static constexpr std::pair<std::string_view, const char *> types[] = {
	    {"html", "text/html"},
	    {"htm", "text/html"},
	    {"js", "text/javascript"},
	    {"mjs", "text/javascript"},
	    {"css", "text/css"},
	    {"json", "application/json"},
	    {"map", "application/json"},
	    {"wasm", "application/wasm"},
	    {"txt", "text/plain"},
	    {"md", "text/markdown"},
	    {"csv", "text/csv"},
	    {"xml", "text/xml"},
	    {"svg", "image/svg+xml"},
	    {"png", "image/png"},
	    {"jpg", "image/jpeg"},
	    {"jpeg", "image/jpeg"},
	    {"gif", "image/gif"},
	    {"webp", "image/webp"},
	    {"avif", "image/avif"},
	    {"bmp", "image/bmp"},
	    {"ico", "image/x-icon"},
	    {"woff", "font/woff"},
	    {"woff2", "font/woff2"},
	    {"ttf", "font/ttf"},
	    {"otf", "font/otf"},
	    {"wav", "audio/wav"},
	    {"mp3", "audio/mpeg"},
	    {"ogg", "audio/ogg"},
	    {"opus", "audio/ogg"},
	    {"flac", "audio/flac"},
	    {"m4a", "audio/mp4"},
	    {"aac", "audio/aac"},
	    {"mid", "audio/midi"},
	    {"midi", "audio/midi"},
	    {"mp4", "video/mp4"},
	    {"webm", "video/webm"},
	    {"pdf", "application/pdf"},
	    {"zip", "application/zip"},
	};
	for (const auto &[known, type] : types)
		if (extension == known) return type;
	return "application/octet-stream";
}

static constexpr char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string encodeBase64(const void *data, size_t size) {
	const auto *bytes = static_cast<const unsigned char *>(data);
	std::string text((size + 2) / 3 * 4, '=');
	auto out = text.begin();
	for (size_t i = 0; i < size; i += 3) {
		const size_t left = size - i;
		const uint32_t bits =
		    uint32_t(bytes[i]) << 16 | (left > 1 ? uint32_t(bytes[i + 1]) << 8 : 0) | (left > 2 ? bytes[i + 2] : 0);
		for (size_t c = 0; c < 4; ++c, ++out)
			if (c <= left) *out = kBase64[bits >> (18 - 6 * c) & 63];
	}
	return text;
}

bool decodeBase64(std::string_view text, std::vector<unsigned char> &data) {
	static const auto values = [] {
		std::array<signed char, 256> table;
		table.fill(-1);
		for (int i = 0; i < 64; ++i) table[static_cast<unsigned char>(kBase64[i])] = static_cast<signed char>(i);
		return table;
	}();
	data.clear();
	if (text.size() % 4) return false;
	while (!text.empty() && text.back() == '=') text.remove_suffix(1);
	data.reserve(text.size() / 4 * 3 + 2);
	uint32_t bits = 0;
	int count = 0;
	for (const char c : text) {
		const int value = values[static_cast<unsigned char>(c)];
		if (value < 0) return false;
		bits = bits << 6 | uint32_t(value);
		if ((count += 6) < 8) continue;
		count -= 8;
		data.push_back(static_cast<unsigned char>(bits >> count));
	}
	return true;
}

std::optional<std::string> decodePagePath(std::string_view requestPath) {
	requestPath = requestPath.substr(0, requestPath.find_first_of("?#"));
	std::string path;
	for (size_t i = 0; i < requestPath.size(); ++i) {
		char c = requestPath[i];
		if (c == '%' && i + 2 < requestPath.size()) {
			const int high = hexDigit(requestPath[i + 1]), low = hexDigit(requestPath[i + 2]);
			if (high >= 0 && low >= 0) {
				c = char(high * 16 + low);
				i += 2;
			}
		}
		if (c == '\0' || c == '\\') return {};
		path += c;
	}
	if (("/" + path + "/").find("/../") != std::string::npos) return {};
	return path;
}

std::optional<std::filesystem::path> pageSaveTarget(const std::filesystem::path &target, std::string &why) {
	std::error_code error;
	const auto there = std::filesystem::symlink_status(target, error);
	// not found, or not to be seen: then writing tells why
	if (!std::filesystem::exists(there)) return target;
	const auto file = std::filesystem::is_symlink(there) ? std::filesystem::canonical(target, error) : target;
	if (std::filesystem::is_symlink(there) && error) why = "It is a link that leads nowhere.";
	else if (std::filesystem::is_regular_file(file, error)) return file;
	else why = "There is something of that name that isn't a file.";
	return {};
}

std::string pageDialogText(std::string_view text, size_t most) {
	size_t end = std::min<size_t>(text.size(), most), lines = 0;
	for (size_t i = 0; i < end; ++i)
		if (text[i] == '\n' && ++lines == 30) end = i;
	if (end == text.size()) return std::string{text};
	while (end && (text[end] & 0xc0) == 0x80) --end; // not inside a character
	return std::string{text.substr(0, end)} + "\xe2\x80\xa6";
}

std::string pageFileName(std::string_view name) {
	name.remove_prefix(name.find_last_of("/\\") + 1); // npos + 1 is 0
	if (name.size() > 4096) name.remove_prefix(name.size() - 4096);
	std::string clean;
	for (size_t i = 0; i < name.size();) {
		const auto first = static_cast<unsigned char>(name[i]);
		const size_t length = first < 0x80 ? 1 : first >= 0xf0 ? 4 : first >= 0xe0 ? 3 : 2;
		char32_t c = length == 1 ? first : first & (0x7f >> length);
		bool valid = first < 0x80 || (first >= 0xc2 && first < 0xf5);
		for (size_t k = 1; k < length && valid; ++k) {
			valid = i + k < name.size() && (name[i + k] & 0xc0) == 0x80;
			if (valid) c = c << 6 | (name[i + k] & 0x3f);
		}
		// not in more bytes than it needs, which could hide a slash
		valid = valid && c <= 0x10ffff && (length < 3 || c >= (length == 3 ? 0x800u : 0x10000u));
		if (!valid) {
			++i;
			continue;
		}
		const auto in = [c](char32_t from, char32_t to) { return c >= from && c <= to; };
		// control characters, and those that turn the direction of the text or can't be seen
		const bool hidden = in(0, 0x1f) || in(0x7f, 0x9f) || c == 0xad || c == 0x61c || c == 0x180e ||
		                    in(0x200b, 0x200c) || in(0x200e, 0x200f) || in(0x2028, 0x202e) || in(0x2060, 0x206f) ||
		                    in(0xd800, 0xdfff) || c == 0xfeff || in(0xfff0, 0xfffb) || in(0xe0000, 0xe0fff);
		// empty places, which could hide what comes after them: one space for all in a row
		const bool blank = c == ' ' || c == 0xa0 || c == 0x34f || in(0x115f, 0x1160) || c == 0x1680 ||
		                   in(0x17b4, 0x17b5) || in(0x2000, 0x200a) || c == 0x202f || c == 0x205f || c == 0x2800 ||
		                   c == 0x3000 || c == 0x3164 || c == 0xffa0;
		const bool atStart = clean.empty() || clean.back() == ' ' || clean.back() == '.';
		const bool joins = c == 0x200d || in(0xfe00, 0xfe0f); // shows nothing by itself
		if (c < 0x80 && std::string_view{"<>:\"|?*"}.find(char(c)) != std::string_view::npos)
			clean += '_'; // for Windows
		else if (blank) {
			if (!clean.empty() && clean.back() != ' ') clean += ' ';
		} else if (joins && atStart) {
		} else if (!hidden) clean.append(name.substr(i, length));
		i += length;
	}
	// a leading dot hides a file, and Windows drops dots and spaces at the end
	clean.erase(0, clean.find_first_not_of(". "));
	const auto trimEnd = [&clean] { clean.erase(clean.find_last_not_of(". ") + 1); };
	trimEnd();
	if (constexpr size_t most = 200; clean.size() > most) { // room for more on every system. The extension stays
		const auto dot = clean.rfind('.');
		const auto extension = dot != std::string::npos && clean.size() - dot <= 16 ? clean.substr(dot) : "";
		size_t end = most - extension.size();
		while (end && (clean[end] & 0xc0) == 0x80) --end; // not inside a character
		clean = clean.substr(0, end) + extension;
		trimEnd();
	}
	// Windows' devices, with any extension
	auto base = clean.substr(0, clean.find('.'));
	base.erase(base.find_last_not_of(' ') + 1);
	for (auto &c : base)
		if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
	bool device = base == "CON" || base == "PRN" || base == "AUX" || base == "NUL" || base == "CONIN$" ||
	              base == "CONOUT$" || base == "CLOCK$";
	if (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) {
		const auto number = base.substr(3);
		device = (number.size() == 1 && number[0] >= '0' && number[0] <= '9') || number == "\xc2\xb9" ||
		         number == "\xc2\xb2" || number == "\xc2\xb3"; // superscript digits count, too
	}
	return device ? "_" + clean : clean;
}

PageCore::PageCore(PageOptions o, const std::string &scheme, const std::string &hostSuffix)
    : options(std::move(o)), origin(scheme + "://" + pageHostName(options.pluginId) + hostSuffix) {
	std::string start = encodeUrl(options.start);
	if (const auto scheme = schemeOf(start).size()) {
		std::transform(start.begin(), start.begin() + ptrdiff_t(scheme), start.begin(), lower); // as web views have it
		startUrl = start;
		startOrigin = originOf(start);
	} else {
		const auto path = std::string_view{start}.substr(std::min(start.find_first_not_of('/'), start.size()));
		startUrl = origin + "/" + std::string{path};
		startOrigin = origin;
	}
}

bool PageCore::isServed(std::string_view url) const { return isOrigin(url, origin); }

bool PageCore::isOwnPage(std::string_view url) const {
	if (startOrigin.empty()) return startsWith(startUrl, "data:") && startsWith(url, "data:");
	return isServed(url) || isOrigin(url, startOrigin);
}

bool PageCore::isOwnExactPage(std::string_view url) const {
	const auto page = [](std::string_view address) { return address.substr(0, address.find('#')); };
	return isOwnPage(url) && (!startsWith(url, "data:") || page(url) == page(startUrl));
}

bool PageCore::isOwnMessage(std::string_view source, const PageVisit &visit) const {
	return isOwnPage(source) || (startsWith(startUrl, "data:") && source == "about:blank" && visit.isStartPage());
}

bool PageCore::isExternal(std::string_view url) {
	return startsWith(url, "https://") || startsWith(url, "http://") || startsWith(url, "mailto:");
}

PageResponse PageCore::respond(const std::string &url, const std::string &rangeHeader) const {
	PageResponse response;
	std::string path;
	std::optional<PageResource> resource;
	if (isServed(url)) {
		path = url.substr(origin.size(), url.find('#') - origin.size());
		if (path.empty() || path[0] != '/') path.insert(0, "/");
		try { // nothing may be thrown into the web view
			if (options.fetch) resource = options.fetch(path);
		} catch (const std::exception &) { resource.reset(); }
	}
	auto &headers = response.headers;
	// each start gets the files as they are now: plugins are updated, and served at no cost
	headers.emplace_back("Cache-Control", "no-store");
	if (options.crossOriginIsolated) {
		headers.emplace_back("Cross-Origin-Opener-Policy", "same-origin");
		headers.emplace_back("Cross-Origin-Embedder-Policy", "require-corp");
		headers.emplace_back("Cross-Origin-Resource-Policy", "same-origin");
	}
	if (!resource) {
		response.status = 404;
		response.contentType = "text/plain";
	} else {
		response.contentType = resource->mimeType.empty() ? pageMimeType(path) : resource->mimeType;
		response.body = std::move(resource->data);
		const auto &type = response.contentType;
		const bool text = startsWith(type, "text/") || startsWith(type, "application/json");
		if (text && type.find(';') == std::string::npos) response.contentType += "; charset=utf-8";
		headers.emplace_back("Accept-Ranges", "bytes");
	}
	// audio and video elements read parts: "bytes=first-" or "bytes=first-last"
	const size_t size = response.body.size();
	size_t first = 0, last = size - 1;
	if (response.status == 200 && size && startsWith(rangeHeader, "bytes=")) {
		const char *at = rangeHeader.data() + 6, *end = rangeHeader.data() + rangeHeader.size();
		const auto from = std::from_chars(at, end, first);
		bool valid = from.ec == std::errc{} && from.ptr != end && *from.ptr == '-';
		if (valid && from.ptr + 1 != end) {
			const auto to = std::from_chars(from.ptr + 1, end, last);
			valid = to.ec == std::errc{} && to.ptr == end && last >= first;
			last = std::min(last, size - 1);
		}
		if (valid && first < size) {
			response.status = 206;
			headers.emplace_back("Content-Range",
			    "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(size));
			auto &body = response.body;
			body.erase(body.begin() + ptrdiff_t(last) + 1, body.end());
			body.erase(body.begin(), body.begin() + ptrdiff_t(first));
		}
	}
	headers.emplace_back("Content-Type", response.contentType);
	headers.emplace_back("Content-Length", std::to_string(response.body.size()));
	return response;
}

void PageCore::receiveFromScript(std::string_view text) {
	if (closed || text.empty()) return;
	const auto self = shared_from_this(); // the callback may close us
	const char kind = text[0];
	text.remove_prefix(1);
	if (kind == 'm') {
		std::vector<unsigned char> data;
		if (options.receive && text.size() <= kMaxFromPage && decodeBase64(text, data))
			options.receive(data.data(), data.size());
	} else if (kind == 'd') {
		const auto line = text.find('\n');
		downloads.emplace_back(
		    text.substr(0, line), line == std::string_view::npos ? "" : pageFileName(text.substr(line + 1)));
		if (downloads.size() > kMostNames) downloads.pop_front();
	} else if (kind == 'u' && userInput) {
		userInput(text == "0");
	} else if (kind == 'e') {
		editing = text == "1";
	} else if (kind == 'k' && unusedKey) { // "<d or u>,<key code>,<modifiers>"
		int code = 0, modifiers = 0;
		if (std::sscanf(std::string{text}.c_str(), "%*c,%d,%d", &code, &modifiers) == 2)
			unusedKey(text[0] == 'd', code, modifiers);
	}
}

bool PageCore::isDownload(std::string_view url) const {
	const PageAddress address{url};
	return std::any_of(downloads.begin(), downloads.end(), [&](const auto &link) { return link.first == address; });
}

std::string PageCore::takeDownloadName(std::string_view url, std::string_view suggested) {
	const PageAddress address{url};
	const auto link =
	    std::find_if(downloads.begin(), downloads.end(), [&](const auto &one) { return one.first == address; });
	std::string name;
	if (link != downloads.end()) {
		name = link->second;
		downloads.erase(link);
	}
	if (name.empty()) name = pageFileName(suggested);
	if (name.empty() && !PageDownloads::isOurs(url)) name = pageFileName(decodePagePath(url).value_or(""));
	return name.empty() ? "download" : name;
}

std::string PageCore::notAskedToSave(const std::string &fileName, int more, bool cancelled) const {
	const auto &name = options.pluginName.empty() ? options.pluginId : options.pluginName;
	const auto files = "\"" + pageDialogText(fileName, 100) + "\"" +
	                   (more ? " and " + std::to_string(more) + " more" : "") + " from " + pageDialogText(name, 100) +
	                   (more ? " weren't" : " wasn't") + " saved";
	if (cancelled) return files + " either. If you still want " + (more ? "them" : "it") + ", export again.";
	return files + ". Click in the plugin's window and export again, at most " +
	       std::to_string(PageRequests::savesPerInput) +
	       " files at once. If it takes over a minute, click there again meanwhile.";
}

bool PageCore::notice(const std::string &text) const {
	const auto call = options.dialogs.notice; // a copy, and nothing of ours after it: it may close us
	if (!call) return false;
	call(text);
	return true;
}

bool PageCore::queue(const void *data, size_t size) {
	if (closed || std::this_thread::get_id() != thread) return false;
	auto text = encodeBase64(data, size);
	if (waitingSize + text.size() > kMaxWaiting && !waiting.empty()) return false;
	waitingSize += text.size();
	waiting.push_back(std::move(text));
	return true;
}

std::vector<std::string> PageCore::takeQueue() {
	waitingSize = 0;
	underway = std::exchange(waiting, {});
	return underway;
}

void PageCore::resend() {
	for (const auto &text : underway) waitingSize += text.size();
	underway.insert(underway.end(), std::make_move_iterator(waiting.begin()), std::make_move_iterator(waiting.end()));
	waiting = std::exchange(underway, {});
}

// WebView2 has no worlds apart: our script comes first, keeps the way to us for itself and takes it from the page. If
// that is refused, the page can talk to us as well: nothing it can say there gives it more than its messages do, since
// Windows is asked about keys and clicks.
const char *const PageCore::webView2Transport = R"js((() => {
		const chrome = window.chrome, native = chrome.webview
		const post = native.postMessage.bind(native), on = native.addEventListener.bind(native)
		if (window.parent === window) Reflect.deleteProperty(chrome, 'webview')
		return {
			post,
			listen: (receive) => {
				on('message', (event) => receive([event.data]))
				post('n')
			},
			events: true,
		}
	})())js";

std::string PageCore::script(const std::string &transport) {
	static constexpr std::string_view body = R"js(
	if (window.parent !== window) return
	const {post, listen, events} = transport
	// In WebView2 the page shares this script's world and can replace every function in it. So what is used after the
	// start is taken now. `method` makes f(object, ...arguments) of object.f(...arguments).
	const {atob, btoa, setTimeout, console, Uint8Array, ArrayBuffer, MessageEvent, document} = window
	const {isView} = ArrayBuffer, {fromCharCode} = String, {apply} = Reflect
	const method = Function.prototype.bind.bind(Function.prototype.call)
	const getter = (type, name) => method(Object.getOwnPropertyDescriptor(type.prototype, name).get)
	const charCodeAt = method(String.prototype.charCodeAt), subarray = method(Uint8Array.prototype.subarray)
	const dispatch = method(EventTarget.prototype.dispatchEvent), stop = method(Event.prototype.stopImmediatePropagation)
	const dataOf = getter(MessageEvent, 'data'), sourceOf = getter(MessageEvent, 'source')

	// The plugin -> the page: a message event as if from window.parent, which is this window here
	const receive = (messages) => {
		for (let m = 0; m < messages.length; ++m) {
			const chars = atob(messages[m]), bytes = new Uint8Array(chars.length)
			for (let i = 0; i < chars.length; ++i) bytes[i] = charCodeAt(chars, i)
			dispatch(window, new MessageEvent('message', {data: bytes.buffer, origin: window.origin, source: window}))
		}
	}
	// Not before the page can listen: when its scripts have run, or it says something itself
	let listening = false
	const start = () => {
		if (!listening) listen(receive)
		listening = true
	}
	document.addEventListener('DOMContentLoaded', start)

	// The page -> the plugin: window.parent.postMessage(ArrayBuffer or a view of one). Only the page's own, real messages;
	// they end here, as they would if the parent were another window. Everything else is left to the page.
	window.addEventListener('message', (event) => {
		const data = dataOf(event), view = isView(data)
		if (!event.isTrusted || sourceOf(event) !== window || !(view || data instanceof ArrayBuffer)) return
		stop(event)
		start()
		const bytes = view ? new Uint8Array(data.buffer, data.byteOffset, data.byteLength) : new Uint8Array(data)
		if (bytes.length > 48 * 1024 * 1024) return console.error('The message is too long for the plugin')
		let chars = ''
		for (let i = 0; i < bytes.length; i += 0x2000) chars += apply(fromCharCode, null, subarray(bytes, i, i + 0x2000))
		post('m' + btoa(chars))
	}, true)

	// A plugin's window, not a browser's: no scroll bars, no "Reload" menu (the page can draw its own)
	const style = document.createElement('style')
	style.textContent = 'html{overflow:hidden}*{scrollbar-width:none!important}::-webkit-scrollbar{display:none!important}'
	const addStyle = () => {
		if (!document.documentElement) return false
		document.documentElement.prepend(style)
		return true
	}
	if (!addStyle()) new MutationObserver((_, observer) => { if (addStyle()) observer.disconnect() }).observe(document, {childList: true})
	window.addEventListener('contextmenu', (event) => event.preventDefault())

	// A click on a download, which not every web view tells: address and name
	window.addEventListener('click', (event) => {
		const link = event.composedPath().find((e) => e.localName === 'a' && e.hasAttribute('download'))
		// half characters (lone surrogates) can't be passed on
		if (link) post('d' + link.href + '\n' + link.download.replace(/[\ud800-\udfff]/gu, '\ufffd'))
	}, true)

	// Whether typing goes into a text field
	const isText = (e) => !!e && (e.isContentEditable || e.localName === 'textarea' ||
		(e.localName === 'input' && !/^(button|checkbox|color|file|image|radio|range|reset|submit)$/.test(e.type)))
	const focused = () => post('e' + (isText(document.activeElement) ? 1 : 0))
	window.addEventListener('focusin', focused, true)
	window.addEventListener('focusout', () => post('e0'), true)

	if (events) {
		const typeOf = getter(Event, 'type'), prevented = getter(Event, 'defaultPrevented')
		const code = getter(KeyboardEvent, 'keyCode'), composing = getter(KeyboardEvent, 'isComposing')
		const shift = getter(KeyboardEvent, 'shiftKey'), ctrl = getter(KeyboardEvent, 'ctrlKey')
		const alt = getter(KeyboardEvent, 'altKey'), repeat = getter(KeyboardEvent, 'repeat')

		const input = (event) => { if (event.isTrusted && !(typeOf(event) === 'keydown' && repeat(event))) post(typeOf(event) === 'pointerup' ? 'u0' : 'u1') }
		for (const type of ['pointerdown', 'pointerup', 'keydown']) window.addEventListener(type, input, true)

		const uses = (e, key) => { // may ask the page's own functions: it could use the key anyway
			if (!e || !e.closest) return false
			if (isText(e) || e.localName === 'select') return true
			if (e.localName === 'input' && /^(radio|range)$/.test(e.type) && /^(Arrow|Page|Home|End)/.test(key)) return true
			return (key === ' ' || key === 'Enter') && !!e.closest('a[href],button,input,summary')
		}
		const unused = (event) => {
			if (!event.isTrusted) return
			const target = event.composedPath()[0], key = event.key
			const what = (typeOf(event) === 'keydown' ? 'kd,' : 'ku,') + code(event) + ',' +
				(shift(event) | ctrl(event) << 1 | alt(event) << 2 | repeat(event) << 3)
			setTimeout(() => { // after the page's own listeners
				// releases always: they go to whoever got the press
				if (typeOf(event) === 'keyup' || !(prevented(event) || composing(event) || uses(target, key))) post(what)
			})
		}
		window.addEventListener('keydown', unused, true)
		window.addEventListener('keyup', unused, true)
	}
})()
)js";
	return "(() => {\n\t'use strict'\n\tconst transport = " + transport + body.data();
}

} // namespace wclap_bridge

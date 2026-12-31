// Shows a hosted plugin's web page (clap.webview) in a native view: WKWebView, WebView2 or WebKitGTK.
//
// Main thread only: every function here is called on the thread that created the view, and every callback arrives on
// it. Nothing here is for the audio thread.
//
// The page is third-party code. It gets its own origin, its files, and messages; no native functions.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wclap_bridge {

struct PageResource {
	std::vector<unsigned char> data;
	std::string mimeType; // empty: from the path's extension
};

// What the page may ask the user. Empty functions mean the system's own dialogs; a host (or a test) can replace them.
// Each request is answered exactly once through `done`, at once or later. Answers after the view is gone are ignored.
struct PageDialogs {
	enum class Kind { alert, confirm, prompt };
	using Files = std::vector<std::filesystem::path>; // empty: cancelled
	// Not on Windows: WebView2 has no way to replace its file dialog
	std::function<void(bool multiple, bool folders, std::function<void(Files)> done)> openFiles;
	std::function<void(const std::string &suggestedName, std::function<void(std::filesystem::path)> done)> saveFile;
	// `done` gets nothing if cancelled, else the text (a prompt's) or an empty string
	std::function<void(Kind, const std::string &text, const std::string &defaultAnswer,
	    std::function<void(std::optional<std::string>)> done)>
	    message;
	// A file couldn't be saved, and there is no window any more to say so in. May come after the view is gone, so it
	// must not need anything of the view's. That is why it isn't `message`: if only that is replaced, the system shows
	// this one (not on Windows). A function that does nothing keeps it quiet.
	std::function<void(const std::string &text)> notice;
	std::function<void(const std::string &url)> openLink; // http, https and mailto, in the default browser
};

struct PageOptions {
	std::string pluginId;   // the page's origin is made from this: pages of different plugins share no storage
	std::string pluginName; // for dialogs
	// Where to start: a path (with ?query and #fragment) served by `fetch`, or an absolute URL
	std::string start;
	// The file for a request: a percent-encoded path starting with "/", with its query. Nothing: 404.
	// Whoever answers decodes it and keeps it inside its folder.
	std::function<std::optional<PageResource>(const std::string &path)> fetch;
	// A binary message from the page
	std::function<void(const unsigned char *data, size_t size)> receive;
	// Serve the page with the headers that make it cross-origin isolated (SharedArrayBuffer). It then can't load
	// anything from other sites that doesn't agree to it.
	bool crossOriginIsolated = false;
	PageDialogs dialogs;
};

class PageView {
public:
	// Null if the system has no web view. The page starts loading at once, without a parent.
	static std::unique_ptr<PageView> create(PageOptions options);
	// Closes the page's dialogs. May be called from inside a callback.
	virtual ~PageView() = default;

	// CLAP's window API here, e.g. CLAP_WINDOW_API_COCOA
	static const char *windowApi();
	// Linux: runs GTK's event loop for a moment, for hosts that have none. Elsewhere nothing.
	static void pump();

	// Into the host's NSView, HWND or X11 window; again to move to another one
	virtual bool attach(void *parent) = 0;
	virtual void detach() = 0;
	// macOS: points. Windows, X11: pixels.
	virtual void setSize(uint32_t width, uint32_t height) = 0;
	virtual void setVisible(bool visible) = 0;

	// To the page, as an ArrayBuffer in a MessageEvent. Kept until the page can listen. False if too much is waiting.
	virtual bool send(const void *data, size_t size) = 0;

	// WKWebView *, ICoreWebView2 * (null until it has started) or WebKitWebView *
	virtual void *engine() const = 0;
};

} // namespace wclap_bridge

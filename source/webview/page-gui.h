// clap.gui on top of PageView, for the bridge: the window a host gets for a plugin that only has a page.
// Main thread only, like the extension itself. Only send() may be called on others: the view isn't theirs, and gets
// nothing from them.
#pragma once

#include "page-view.h"

#include <clap/clap.h>
#include <clap/ext/draft/webview.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace wclap_bridge {

class PageGui {
public:
	// The host's own clap.webview, if it has one: then it may show the page itself
	void init(const clap_host *h) {
		host = h;
		hostWebview = static_cast<const clap_host_webview *>(host->get_extension(host, CLAP_EXT_WEBVIEW));
	}

	bool isApiSupported(const char *api, bool floating) const {
		return !floating && (is(api, PageView::windowApi()) || (hostWebview && is(api, CLAP_WINDOW_API_WEBVIEW)));
	}
	bool getPreferredApi(const char **api, bool *floating) const {
		*api = PageView::windowApi();
		*floating = false;
		return true;
	}

	bool create(const char *api, bool floating, PageOptions options) {
		if (!isApiSupported(api, floating)) return false;
		destroy();
		if (is(api, CLAP_WINDOW_API_WEBVIEW)) return true;
		view = PageView::create(std::move(options));
		if (!view) return false;
		viewThread = std::this_thread::get_id();
		view->setSize(width, height);
		return true;
	}
	// The view goes last: its end can call back
	void destroy() {
		viewThread = std::thread::id{};
		auto closing = std::exchange(view, nullptr);
	}
	bool isOpen() const { return view != nullptr; }

	bool getSize(uint32_t *w, uint32_t *h) const {
		*w = width;
		*h = height;
		return true;
	}
	bool setSize(uint32_t w, uint32_t h) {
		width = w;
		height = h;
		if (view) view->setSize(w, h);
		return true;
	}
	bool getResizeHints(clap_gui_resize_hints *hints) const {
		*hints = {true, true, false, 1, 1};
		return true;
	}
	bool setParent(const clap_window *window) {
		if (is(window->api, CLAP_WINDOW_API_WEBVIEW)) return !view;
		return view && is(window->api, PageView::windowApi()) && view->attach(window->ptr);
	}
	bool setVisible(bool visible) {
		if (view) view->setVisible(visible);
		return true;
	}

	// To the page, wherever it is shown. False if it is nowhere.
	bool send(const void *data, uint32_t size) {
		const auto owner = viewThread.load();
		if (owner == std::this_thread::get_id()) return view->send(data, size);
		if (owner != std::thread::id{}) return false;
		return hostWebview && hostWebview->send(host, data, size);
	}

private:
	const clap_host *host = nullptr;
	const clap_host_webview *hostWebview = nullptr;
	std::unique_ptr<PageView> view;
	std::atomic<std::thread::id> viewThread{}; // while there is a view
	uint32_t width = 400, height = 250;        // for plugins that don't say

	static bool is(const char *a, const char *b) { return !std::strcmp(a, b); }
};

} // namespace wclap_bridge

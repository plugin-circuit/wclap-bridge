// A plugin's binary with our code in it: opens a page and returns its view's class name ("" if it didn't work)
#include "page-view.h"

#import <WebKit/WebKit.h>
#import <objc/runtime.h>

extern "C" __attribute__((visibility("default"))) const char *webview_copy_test(void *parent, void (*pump)(int)) {
	static std::string name;
	static std::unique_ptr<wclap_bridge::PageView> view; // stays open while the next copy runs
	static bool received = false;
	wclap_bridge::PageOptions options;
	options.pluginId = "com.example.copy";
	options.start = "/";
	options.fetch = [](const std::string &) {
		const std::string page = "<script>window.parent.postMessage(new ArrayBuffer(3), '*')</script>";
		return wclap_bridge::PageResource{{page.begin(), page.end()}, "text/html"};
	};
	options.receive = [](const unsigned char *, size_t size) { received = size == 3; };
	view = wclap_bridge::PageView::create(std::move(options));
	view->attach(parent);
	for (int i = 0; i < 2000 && !received; ++i) pump(5);
	if (received) name = class_getName([(__bridge WKWebView *)view->engine() class]);
	return name.c_str();
}

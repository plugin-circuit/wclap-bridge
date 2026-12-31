#include "harness.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <filesystem>
#include <csignal>
#include <cstdio>
#include <set>
#include <sys/xattr.h>
#include <unistd.h>
#include <vector>

@interface HarnessHostView : NSView
@property int keys;
@property std::string order;
@property NSTimeInterval pressed; // when
@end
@implementation HarnessHostView
- (void)keyDown:(NSEvent *)event {
	++self.keys;
	self.order += "d";
	self.pressed = NSProcessInfo.processInfo.systemUptime;
}
- (void)keyUp:(NSEvent *)event {
	++self.keys;
	self.order += "u";
}
- (BOOL)acceptsFirstResponder {
	return YES;
}
@end

// Keys, also those WebKit gives back, go to the key window, which ours never is
@interface HarnessApplication : NSApplication
@end
@implementation HarnessApplication
- (void)sendEvent:(NSEvent *)event {
	if (event.type == NSEventTypeKeyDown) [event.window.firstResponder keyDown:event];
	else if (event.type == NSEventTypeKeyUp) [event.window.firstResponder keyUp:event];
	else [super sendEvent:event];
}
@end

namespace harness {

static std::vector<NSWindow *> windows;
static WKWebView *web(PageView &view) { return (__bridge WKWebView *)view.engine(); }

bool start() {
	[HarnessApplication sharedApplication];
	[NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
	return true;
}
void *openParent(int width, int height) { // never ordered in
	auto *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, width, height)
	                                           styleMask:NSWindowStyleMaskTitled
	                                             backing:NSBackingStoreBuffered
	                                               defer:NO];
	window.releasedWhenClosed = NO;
	window.contentView = [[HarnessHostView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
	windows.push_back(window);
	return (__bridge void *)window.contentView;
}
void closeParent(void *parent) {
	for (auto w = windows.begin(); w != windows.end(); ++w)
		if ((__bridge void *)(*w).contentView == parent) {
			[*w close];
			windows.erase(w);
			return;
		}
}
void pump(int milliseconds) {
	@autoreleasepool {
		[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:milliseconds / 1000.0]];
		while (NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
		                                           untilDate:nil
		                                              inMode:NSDefaultRunLoopMode
		                                             dequeue:YES])
			[NSApp sendEvent:event];
	}
}
void input(PageView &view) {
	auto *page = web(view);
	for (const auto type : {NSEventTypeLeftMouseDown, NSEventTypeLeftMouseUp}) {
		auto *event = [NSEvent mouseEventWithType:type
		                                 location:NSMakePoint(2, 2)
		                            modifierFlags:0
		                                timestamp:NSProcessInfo.processInfo.systemUptime
		                             windowNumber:page.window.windowNumber
		                                  context:nil
		                              eventNumber:0
		                               clickCount:1
		                                 pressure:1];
		if (type == NSEventTypeLeftMouseDown) [page mouseDown:event];
		else [page mouseUp:event];
	}
}
bool canInput() { return true; }
bool finishesWithoutView() { return true; }
bool noticesWithoutWindow() { return true; }
bool canShowBoxes() { return false; }
std::string closeBox(const std::string &) { return ""; }
bool holdKey(PageView &) { return false; }
bool kill(PageView &view) {
	const SEL process = NSSelectorFromString(@"_webProcessIdentifier");
	if (![web(view) respondsToSelector:process]) return false;
	const auto number = reinterpret_cast<pid_t (*)(id, SEL)>(objc_msgSend)(web(view), process);
	return number > 1 && ::kill(number, SIGKILL) == 0;
}
bool tellsFrames() { return true; }
bool hasClipboardToItself() { return false; }
int quarantined(const std::string &file) {
	return getxattr(file.c_str(), "com.apple.quarantine", nullptr, 0, 0, 0) > 0;
}
void run(PageView &view, const std::string &js) { // WebKit takes an app's script for a click
	[web(view) evaluateJavaScript:@(js.c_str()) completionHandler:nil];
}
bool hasParent(PageView &view, void *parent) { return web(view).superview == (__bridge NSView *)parent; }
Size sizeOf(PageView &view) { return {int(web(view).frame.size.width), int(web(view).frame.size.height)}; }
bool isVisible(PageView &view) { return !web(view).hidden; }

bool isolates() { return false; }

static std::string lastKeys;
int unusedKeys(PageView &view, void *parent, char key) {
	auto *host = (__bridge HarnessHostView *)parent;
	host.keys = 0;
	host.order = "";
	host.pressed = 0;
	const auto start = NSProcessInfo.processInfo.systemUptime;
	[host.window makeFirstResponder:web(view)];
	NSString *text = [NSString stringWithFormat:@"%c", key];
	for (const auto type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
		auto *event = [NSEvent keyEventWithType:type
		                               location:NSZeroPoint
		                          modifierFlags:0
		                              timestamp:NSProcessInfo.processInfo.systemUptime
		                           windowNumber:host.window.windowNumber
		                                context:nil
		                             characters:text
		            charactersIgnoringModifiers:text
		                              isARepeat:NO
		                                keyCode:key == ' ' ? 49 : 0]; // space, A
		[NSApp sendEvent:event];
		pump(300);
	}
	for (int i = 0; i < 100 && host.keys < 2; ++i) pump(20); // WebKit gives them back when the page has seen them
	lastKeys = host.order;
	if (const auto took = host.pressed - start; took > 0.3)
		std::printf("     '%c' came back after %.0f ms, the release was sent before\n", key, took * 1000);
	return host.keys;
}
std::string keyOrder() { return lastKeys; }

int transparent(PageView &view) {
	__block int result = 0;
	__block bool done = false;
	[web(view)
	    takeSnapshotWithConfiguration:nil
	                completionHandler:^(NSImage *image, NSError *) {
		                auto *bitmap = image ? [NSBitmapImageRep imageRepWithData:image.TIFFRepresentation] : nil;
		                if (bitmap)
			                result =
			                    [bitmap colorAtX:bitmap.pixelsWide - 3 y:bitmap.pixelsHigh - 3].alphaComponent < 0.01;
		                done = true;
	                }];
	for (int i = 0; i < 500 && !done; ++i) pump(10);
	return result;
}

int grantsPointerLock(PageView &view) { // asks as WebKit does after a real click
	const SEL ask = NSSelectorFromString(@"_webViewDidRequestPointerLock:completionHandler:");
	NSObject *delegate = (NSObject *)web(view).UIDelegate;
	if (![delegate respondsToSelector:ask]) return 0;
	__block int granted = 0;
	const auto call =
	    reinterpret_cast<void (*)(id, SEL, WKWebView *, void (^)(BOOL))>([delegate methodForSelector:ask]);
	call(delegate, ask, web(view), ^(BOOL yes) { granted = yes; });
	return granted;
}

int copies(const std::string &library, void *parent) {
	// a second file, or the system would give us the first again
	const auto copy =
	    std::filesystem::temp_directory_path() / ("wclap-webview-copy-" + std::to_string(getpid()) + ".so");
	std::filesystem::copy_file(library, copy, std::filesystem::copy_options::overwrite_existing);
	std::set<std::string> classes;
	bool work = true;
	for (const auto &file : {std::filesystem::path{library}, copy}) {
		void *loaded = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
		using Test = const char *(*)(void *, void (*)(int));
		const auto test = loaded ? reinterpret_cast<Test>(dlsym(loaded, "webview_copy_test")) : nullptr;
		const std::string name = test ? test(parent, pump) : "";
		work = work && !name.empty();
		classes.insert(name);
	}
	std::filesystem::remove(copy);
	return work && classes.size() == 2;
}

std::string whyNoKeys() { return "needs a person"; }
bool pressInPage(PageView &view, void *parent, char key) { return unusedKeys(view, parent, key) >= 0; }
std::string whyNoMessage(PageView &) { return ""; }

} // namespace harness

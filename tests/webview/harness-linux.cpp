// Run it with xvfb-run: a display of its own that nobody sees
#include "harness.h"

#include <gdk/gdkx.h>
#include <gtk/gtk.h>
#include <gtk/gtkx.h>
#include <webkit2/webkit2.h>

#include <chrono>
#include <thread>

namespace harness {

static Display *host; // like a host's: a connection of its own, without GTK
static WebKitWebView *web(PageView &view) { return static_cast<WebKitWebView *>(view.engine()); }
static ::Window windowOf(PageView &view) {
	auto *plug = gtk_widget_get_parent(GTK_WIDGET(web(view)));
	return plug ? GDK_WINDOW_XID(gtk_widget_get_window(plug)) : 0;
}

bool start() {
	host = XOpenDisplay(nullptr);
	return host != nullptr;
}
void *openParent(int width, int height) {
	const auto window =
	    XCreateSimpleWindow(host, DefaultRootWindow(host), 0, 0, unsigned(width), unsigned(height), 0, 0, 0x2040ff);
	XSelectInput(host, window, KeyPressMask | KeyReleaseMask);
	XMapWindow(host, window);
	XSync(host, False);
	return reinterpret_cast<void *>(uintptr_t(window));
}
void closeParent(void *parent) {
	XDestroyWindow(host, reinterpret_cast<uintptr_t>(parent));
	XSync(host, False);
}
void pump(int milliseconds) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
	do {
		PageView::pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	} while (std::chrono::steady_clock::now() < end);
}
void input(PageView &view) {
	auto *widget = GTK_WIDGET(web(view));
	auto *mouse = gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_display_get_default()));
	for (const auto type : {GDK_BUTTON_PRESS, GDK_BUTTON_RELEASE}) {
		auto *event = gdk_event_new(type);
		event->button.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(widget)));
		event->button.x = 2;
		event->button.y = gtk_widget_get_allocated_height(widget) - 2;
		event->button.button = 1;
		gdk_event_set_device(event, mouse);
		gtk_widget_event(widget, event);
		gdk_event_free(event);
	}
}
bool canInput() { return true; }
bool finishesWithoutView() { return true; }
bool noticesWithoutWindow() { return false; }
bool canShowBoxes() { return false; }
std::string closeBox(const std::string &) { return ""; }
bool holdKey(PageView &view) {
	auto *widget = GTK_WIDGET(web(view));
	auto *gdk = gtk_widget_get_window(widget);
	auto *press = gdk_event_new(GDK_KEY_PRESS);
	press->key.window = GDK_WINDOW(g_object_ref(gdk));
	press->key.keyval = GDK_KEY_F9;
	press->key.hardware_keycode = 75;
	press->key.time = GDK_CURRENT_TIME;
	gdk_event_set_device(press, gdk_seat_get_keyboard(gdk_display_get_default_seat(gdk_display_get_default())));
	gtk_widget_event(widget, press);
	gdk_event_free(press);
	auto *away = gdk_event_new(GDK_FOCUS_CHANGE);
	away->focus_change.window = GDK_WINDOW(g_object_ref(gdk));
	away->focus_change.in = FALSE;
	gtk_widget_event(widget, away);
	gdk_event_free(away);
	return true;
}
bool kill(PageView &view) {
	webkit_web_view_terminate_web_process(web(view));
	return true;
}
bool tellsFrames() { return false; }
bool hasClipboardToItself() { return true; } // the virtual display's
int quarantined(const std::string &) { return -1; }
void run(PageView &view, const std::string &js) { // WebKit takes an app's script for a click
	webkit_web_view_evaluate_javascript(web(view), js.c_str(), -1, nullptr, nullptr, nullptr, nullptr, nullptr);
}
bool hasParent(PageView &view, void *parent) {
	const auto window = windowOf(view);
	if (!window || !parent) return !window && !parent;
	XSync(GDK_DISPLAY_XDISPLAY(gdk_display_get_default()), False);
	::Window root, above, *children = nullptr;
	unsigned count;
	XQueryTree(host, window, &root, &above, &children, &count);
	if (children) XFree(children);
	return above == reinterpret_cast<uintptr_t>(parent);
}
static XWindowAttributes attributes(PageView &view) {
	XWindowAttributes a{};
	XSync(GDK_DISPLAY_XDISPLAY(gdk_display_get_default()), False);
	XGetWindowAttributes(host, windowOf(view), &a);
	return a;
}
Size sizeOf(PageView &view) { return {attributes(view).width, attributes(view).height}; }
bool isVisible(PageView &view) { return attributes(view).map_state == IsViewable; }
bool isolates() { return false; }

static std::string lastKeys;
std::string keyOrder() { return lastKeys; }
int unusedKeys(PageView &view, void *, char key) {
	auto *gdk = gdk_display_get_default();
	auto *plug = gtk_widget_get_parent(GTK_WIDGET(web(view)));
	gtk_widget_grab_focus(GTK_WIDGET(web(view)));
	XEvent received;
	while (XCheckMaskEvent(host, KeyPressMask | KeyReleaseMask, &received)) {}
	lastKeys.clear();
	const auto receive = [&](int milliseconds) {
		pump(milliseconds);
		XSync(host, False);
		while (XCheckMaskEvent(host, KeyPressMask | KeyReleaseMask, &received))
			lastKeys += received.type == KeyPress ? 'd' : 'u';
	};
	for (const auto type : {GDK_KEY_PRESS, GDK_KEY_RELEASE}) {
		auto *event = gdk_event_new(type);
		event->key.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(plug)));
		event->key.send_event = FALSE;
		event->key.time = guint32(g_get_monotonic_time() / 1000); // each its own, as from the X server
		event->key.keyval = guint(key);
		event->key.string = g_strdup_printf("%c", key);
		event->key.length = 1;
		GdkKeymapKey *keys = nullptr;
		int found = 0;
		if (gdk_keymap_get_entries_for_keyval(gdk_keymap_get_for_display(gdk), guint(key), &keys, &found) && found)
			event->key.hardware_keycode = guint16(keys[0].keycode);
		g_free(keys);
		gdk_event_set_device(event, gdk_seat_get_keyboard(gdk_display_get_default_seat(gdk)));
		gtk_main_do_event(event);
		gdk_event_free(event);
		receive(300);
	}
	for (int i = 0; i < 100 && lastKeys.size() < 2; ++i) receive(20); // as on macOS
	return int(lastKeys.size());
}

int transparent(PageView &view) {
	struct Result {
		int value = 0;
		bool done = false;
	} result;
	webkit_web_view_get_snapshot(
	    web(view), WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_TRANSPARENT_BACKGROUND, nullptr,
	    +[](GObject *object, GAsyncResult *finished, gpointer data) {
		    auto &r = *static_cast<Result *>(data);
		    r.done = true;
		    auto *surface = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(object), finished, nullptr);
		    if (!surface) return;
		    cairo_surface_flush(surface);
		    const int x = cairo_image_surface_get_width(surface) - 3, y = cairo_image_surface_get_height(surface) - 3;
		    r.value =
		        cairo_image_surface_get_data(surface)[y * cairo_image_surface_get_stride(surface) + x * 4 + 3] == 0;
		    cairo_surface_destroy(surface);
	    },
	    &result);
	for (int i = 0; i < 500 && !result.done; ++i) pump(10);
	return result.value;
}
int grantsPointerLock(PageView &) { return -1; }
int copies(const std::string &, void *) { return -1; }

std::string whyNoKeys() { return "needs a person"; }
bool pressInPage(PageView &view, void *parent, char key) { return unusedKeys(view, parent, key) >= 0; }
std::string whyNoMessage(PageView &) { return ""; }

} // namespace harness

// PageView on Linux: WebKitGTK (4.1, from 2.40) in a GtkPlug, X11 only (Wayland hosts use XWayland).
//
// Hosts give us plain windows that don't speak XEmbed: showing ours and bringing the keyboard to it, which that
// protocol leaves to the host, is up to us.
#include "page-core.h"

#include <gdk/gdkx.h>
#include <gtk/gtk.h>
#include <gtk/gtkx.h>
#include <webkit2/webkit2.h>

#include <algorithm>
#include <fstream>
#include <set>

namespace wclap_bridge {

namespace {

constexpr const char *kScheme = "wclap";
constexpr const char *kHandler = "wclap";
constexpr const char *kOwner = "wclap-page-view";

Display *display() { return GDK_DISPLAY_XDISPLAY(gdk_display_get_default()); }

// A host may destroy its window, and ours in it, before it tells us. An X error nobody expects ends the process.
struct IgnoreErrors {
	GdkDisplay *const gdk = gdk_display_get_default();
	IgnoreErrors() { gdk_x11_display_error_trap_push(gdk); }
	~IgnoreErrors() {
		XSync(GDK_DISPLAY_XDISPLAY(gdk), False);
		gdk_x11_display_error_trap_pop_ignored(gdk);
	}
};

std::string take(char *text) {
	std::string copy = text ? text : "";
	g_free(text);
	return copy;
}

class LinuxPageView final : public PageView {
public:
	explicit LinuxPageView(PageOptions options)
	    : core(std::make_shared<PageCore>(std::move(options), kScheme, "")), dialogs(core->options.dialogs) {
		// Our script and its way to us live in a world of their own: the page sees neither
		scripts = webkit_user_content_manager_new();
		webkit_user_content_manager_register_script_message_handler_with_reply(scripts, kHandler, kHandler);
		connect(
		    scripts, "script-message-with-reply-received::wclap",
		    +[](WebKitUserContentManager *, JSCValue *message, WebKitScriptMessageReply *reply,
		         LinuxPageView *self) -> gboolean {
			    self->scriptMessage(message, reply);
			    return TRUE;
		    });
		// Messages to the page are the replies to "n": webkit_web_view_evaluate_javascript would count as a click each
		// time
		const auto source = PageCore::script(R"js({
		post: (text) => window.webkit.messageHandlers.wclap.postMessage(text),
		listen: async (receive) => {
			for (let messages; (messages = await window.webkit.messageHandlers.wclap.postMessage('n'));) receive(messages)
		},
	})js");
		auto *script = webkit_user_script_new_for_world(source.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
		    WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, kHandler, nullptr, nullptr);
		webkit_user_content_manager_add_script(scripts, script);
		webkit_user_script_unref(script);

		view = WEBKIT_WEB_VIEW(
		    g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", context(), "user-content-manager", scripts, nullptr));
		g_object_ref_sink(view);
		g_object_set_data(G_OBJECT(view), kOwner, this);
		webkit_settings_set_javascript_can_access_clipboard(webkit_web_view_get_settings(view), TRUE);
		const GdkRGBA nothing{0, 0, 0, 0};
		webkit_web_view_set_background_color(view, &nothing);

		connect(
		    view, "decide-policy",
		    +[](WebKitWebView *, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type,
		         LinuxPageView *self) -> gboolean { return self->decide(decision, type); });
		connect(
		    view, "create", +[](WebKitWebView *, WebKitNavigationAction *action, LinuxPageView *self) -> GtkWidget * {
			    if (webkit_navigation_action_is_user_gesture(action)) // window.open
				    self->openLink(webkit_uri_request_get_uri(webkit_navigation_action_get_request(action)));
			    return nullptr;
		    });
		connect(
		    view, "load-failed", +[](WebKitWebView *, WebKitLoadEvent, char *, GError *, LinuxPageView *) -> gboolean {
			    return TRUE;
		    }); // no error page
		connect(
		    view, "context-menu",
		    +[](WebKitWebView *, WebKitContextMenu *, GdkEvent *, WebKitHitTestResult *, LinuxPageView *) -> gboolean {
			    return TRUE;
		    });
		connect(
		    view, "permission-request",
		    +[](WebKitWebView *, WebKitPermissionRequest *request, LinuxPageView *) -> gboolean {
			    if (!WEBKIT_IS_POINTER_LOCK_PERMISSION_REQUEST(request)) return FALSE;
			    webkit_permission_request_allow(request);
			    return TRUE;
		    });
		connect(
		    view, "web-process-terminated",
		    +[](WebKitWebView *, WebKitWebProcessTerminationReason, LinuxPageView *self) {
			    const auto now = g_get_monotonic_time();
			    if (now - std::exchange(self->lastCrash, now) > 10 * G_USEC_PER_SEC)
				    self->load(); // not again and again
		    });
		connect(
		    view, "button-press-event", +[](GtkWidget *, GdkEvent *, LinuxPageView *self) -> gboolean {
			    self->takeKeyboard();
			    return FALSE;
		    });
		// WebKit holds a key back until the page has seen it, and lets it through if that didn't use it. It doesn't do
		// so with releases: they go to whoever got the press.
		g_signal_connect_after(view, "key-press-event",
		    G_CALLBACK(+[](GtkWidget *, GdkEventKey *event, LinuxPageView *self) -> gboolean {
			    self->hostKeys.insert(event->hardware_keycode);
			    self->toHost(event);
			    return TRUE;
		    }),
		    this);
		connect(
		    view, "key-release-event", +[](GtkWidget *, GdkEventKey *event, LinuxPageView *self) -> gboolean {
			    if (self->hostKeys.erase(event->hardware_keycode)) self->toHost(event);
			    return FALSE;
		    });
		if (dialogs.openFiles)
			connect(
			    view, "run-file-chooser",
			    +[](WebKitWebView *, WebKitFileChooserRequest *request, LinuxPageView *self) -> gboolean {
				    self->openFiles(request);
				    return TRUE;
			    });
		if (dialogs.message)
			connect(
			    view, "script-dialog",
			    +[](WebKitWebView *, WebKitScriptDialog *dialog, LinuxPageView *self) -> gboolean {
				    return self->message(dialog);
			    });
		gtk_widget_show(GTK_WIDGET(view));
		load();
	}

	~LinuxPageView() override {
		core->closed = true;
		const IgnoreErrors ignore;
		answerPoll({});
		requests.cancelAll();
		g_object_set_data(G_OBJECT(view), kOwner, nullptr);
		g_signal_handlers_disconnect_by_data(view, this);
		g_signal_handlers_disconnect_by_data(scripts, this);
		webkit_web_view_stop_loading(view);
		detach();
		gtk_widget_destroy(GTK_WIDGET(view));
		g_object_unref(view);
		g_object_unref(scripts);
	}

	bool attach(void *parent) override {
		if (!parent) return false;
		const IgnoreErrors ignore;
		detach();
		host = reinterpret_cast<uintptr_t>(parent);
		plug = gtk_plug_new(host);
		connect(
		    plug, "delete-event", +[](GtkWidget *, GdkEvent *, LinuxPageView *self) -> gboolean {
			    self->detach(); // the host destroyed the window; the page stays
			    return TRUE;
		    });
		gtk_window_set_default_size(GTK_WINDOW(plug), width, height);
		gtk_container_add(GTK_CONTAINER(plug), GTK_WIDGET(view));
		gtk_widget_realize(plug);
		resize();
		if (visible) show();
		return true;
	}
	void detach() override {
		if (!plug) return;
		const IgnoreErrors ignore;
		auto *old = std::exchange(plug, nullptr);
		g_signal_handlers_disconnect_by_data(old, this);
		gtk_container_remove(GTK_CONTAINER(old), GTK_WIDGET(view));
		gtk_widget_destroy(old);
	}
	void setSize(uint32_t w, uint32_t h) override {
		width = int(std::clamp(w, 1u, 32767u)); // X11's limits
		height = int(std::clamp(h, 1u, 32767u));
		if (plug) resize();
	}
	void setVisible(bool show_) override {
		visible = show_;
		if (!plug) return;
		if (visible) return show();
		const IgnoreErrors ignore;
		XUnmapWindow(display(), window());
	}
	void *engine() const override { return view; }

	bool send(const void *data, size_t size) override {
		if (!core->queue(data, size)) return false;
		if (poll) flush();
		return true;
	}

private:
	const std::shared_ptr<PageCore> core;
	const PageDialogs &dialogs;
	PageRequests requests;
	WebKitUserContentManager *scripts = nullptr;
	WebKitWebView *view = nullptr;
	GtkWidget *plug = nullptr; // around the view while there is a parent
	::Window host = 0;
	int width = 400, height = 300;
	bool visible = true;
	std::set<guint16> hostKeys; // pressed ones the host got
	gint64 lastCrash = -G_MAXINT64 / 2;
	WebKitScriptMessageReply *poll = nullptr; // the page waits for messages
	JSCContext *pollContext = nullptr;

	template <class Result, class... Args>
	void connect(gpointer object, const char *signal, Result (*callback)(Args...)) {
		g_signal_connect(object, signal, G_CALLBACK(callback), this);
	}

	// One for all pages of this copy of the code, as instances of a plugin share their storage. Never freed.
	static WebKitWebContext *context() {
		static WebKitWebContext *const shared = [] {
			const auto data = take(g_build_filename(g_get_user_data_dir(), "wclap-bridge", "webview", nullptr));
			const auto cache = take(g_build_filename(g_get_user_cache_dir(), "wclap-bridge", "webview", nullptr));
			auto *manager = webkit_website_data_manager_new(
			    "base-data-directory", data.c_str(), "base-cache-directory", cache.c_str(), nullptr);
			auto *made = webkit_web_context_new_with_website_data_manager(manager);
			g_object_unref(manager);
			webkit_web_context_register_uri_scheme(made, kScheme, serve, nullptr, nullptr);
			auto *security = webkit_web_context_get_security_manager(made);
			webkit_security_manager_register_uri_scheme_as_secure(security, kScheme);
			webkit_security_manager_register_uri_scheme_as_cors_enabled(security, kScheme);
			g_signal_connect(made, "download-started",
			    G_CALLBACK(+[](WebKitWebContext *, WebKitDownload *download, gpointer) {
				    g_signal_connect(download, "decide-destination", G_CALLBACK(decideDestination), nullptr);
			    }),
			    nullptr);
			return made;
		}();
		return shared;
	}
	static LinuxPageView *ownerOf(WebKitWebView *web) {
		return web ? static_cast<LinuxPageView *>(g_object_get_data(G_OBJECT(web), kOwner)) : nullptr;
	}

	void load() { webkit_web_view_load_uri(view, core->startUrl.c_str()); }

	static void serve(WebKitURISchemeRequest *request, gpointer) {
		g_object_ref(request);
		PageResponse response;
		response.status = 404;
		if (auto *owner = ownerOf(webkit_uri_scheme_request_get_web_view(request))) {
			const auto keep = owner->core; // the plugin may close us in there
			auto *sent = webkit_uri_scheme_request_get_http_headers(request);
			const char *range = sent ? soup_message_headers_get_one(sent, "Range") : nullptr;
			response = keep->respond(webkit_uri_scheme_request_get_uri(request), range ? range : "");
			if (keep->closed) return g_object_unref(request);
		}
		auto *bytes = g_bytes_new(response.body.data(), response.body.size());
		auto *stream = g_memory_input_stream_new_from_bytes(bytes);
		auto *answer = webkit_uri_scheme_response_new(stream, gint64(response.body.size()));
		webkit_uri_scheme_response_set_status(answer, guint(response.status), nullptr);
		webkit_uri_scheme_response_set_content_type(answer, response.contentType.c_str());
		auto *headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
		for (const auto &[name, value] : response.headers)
			soup_message_headers_append(headers, name.c_str(), value.c_str());
		webkit_uri_scheme_response_set_http_headers(answer, headers); // takes them
		webkit_uri_scheme_request_finish_with_response(request, answer);
		g_object_unref(request);
		g_object_unref(answer);
		g_object_unref(stream);
		g_bytes_unref(bytes);
	}

	// --- messages ---

	void answerPoll(const std::vector<std::string> &messages) {
		if (!poll) return;
		JSCValue *value = nullptr;
		if (messages.empty()) value = jsc_value_new_null(pollContext);
		else {
			auto *list = g_ptr_array_new_with_free_func(g_object_unref);
			for (const auto &text : messages) g_ptr_array_add(list, jsc_value_new_string(pollContext, text.c_str()));
			value = jsc_value_new_array_from_garray(pollContext, list);
			g_ptr_array_unref(list);
		}
		webkit_script_message_reply_return_value(poll, value);
		g_object_unref(value);
		webkit_script_message_reply_unref(std::exchange(poll, nullptr));
		g_clear_object(&pollContext);
	}
	void flush() { answerPoll(core->takeQueue()); }

	void scriptMessage(JSCValue *message, WebKitScriptMessageReply *reply) {
		const auto text = jsc_value_is_string(message) ? take(jsc_value_to_string(message)) : "";
		if (text == "n") {
			answerPoll({}); // the document before
			poll = webkit_script_message_reply_ref(reply);
			pollContext = JSC_CONTEXT(g_object_ref(jsc_value_get_context(message)));
			if (core->hasQueue()) flush();
			return;
		}
		auto *nothing = jsc_value_new_null(jsc_value_get_context(message));
		webkit_script_message_reply_return_value(reply, nothing);
		g_object_unref(nothing);
		const auto keep = core; // the plugin may close us in there
		keep->receiveFromScript(text);
	}

	// --- where the page may go ---

	void openLink(const char *url) {
		if (!PageCore::isExternal(url)) return;
		if (dialogs.openLink) dialogs.openLink(url);
		else g_app_info_launch_default_for_uri(url, nullptr, nullptr);
	}

	gboolean decide(WebKitPolicyDecision *decision, WebKitPolicyDecisionType type) {
		if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
			if (webkit_response_policy_decision_is_mime_type_supported(WEBKIT_RESPONSE_POLICY_DECISION(decision)))
				return FALSE;
			webkit_policy_decision_download(decision);
			return TRUE;
		}
		auto *action =
		    webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
		const std::string url = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
		const bool clicked = webkit_navigation_action_is_user_gesture(action);
		if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) {
			webkit_policy_decision_ignore(decision);
			if (clicked) openLink(url.c_str());
			return TRUE;
		}
		if (core->isServed(url) && core->isDownload(url)) { // WebKit's downloads know nothing of our scheme
			webkit_policy_decision_ignore(decision);
			saveServed(url);
			return TRUE;
		}
		if (core->isOwnPage(url)) return FALSE;
		for (const auto *inner : {"about:", "blob:", "data:"}) // frames; WebKit itself refuses data: for the window
			if (url.rfind(inner, 0) == 0) return FALSE;
		// WebKitGTK doesn't tell which frame this is for, so other sites don't get into frames either
		webkit_policy_decision_ignore(decision);
		if (clicked) openLink(url.c_str());
		return TRUE;
	}

	// --- requests to the user: the system's dialogs come from WebKit itself, except for saving ---

	static gboolean decideDestination(WebKitDownload *download, char *suggested, gpointer) {
		auto *owner = ownerOf(webkit_download_get_web_view(download));
		if (!owner) {
			webkit_download_cancel(download);
			return TRUE;
		}
		g_object_ref(download);
		owner->saveFile(suggested ? suggested : "download", [download](std::filesystem::path file) {
			if (file.empty()) webkit_download_cancel(download);
			else {
				webkit_download_set_allow_overwrite(download, TRUE); // the user agreed
				webkit_download_set_destination(download, file.c_str());
			}
			g_object_unref(download);
		});
		return TRUE;
	}

	void saveServed(const std::string &url) {
		saveFile(core->takeDownloadName(url), [page = core, url](std::filesystem::path file) {
			if (file.empty() || page->closed) return;
			const auto response = page->respond(url, "");
			if (response.status != 200) return;
			std::ofstream stream(file, std::ios::binary);
			stream.write(reinterpret_cast<const char *>(response.body.data()), std::streamsize(response.body.size()));
		});
	}

	void saveFile(const std::string &name, std::function<void(std::filesystem::path)> answer) {
		if (dialogs.saveFile) return dialogs.saveFile(name, requests.add<std::filesystem::path>(std::move(answer)));
		auto *dialog = gtk_file_chooser_native_new(nullptr, nullptr, GTK_FILE_CHOOSER_ACTION_SAVE, nullptr, nullptr);
		gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), name.c_str());
		gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
		using Finish = std::function<void(std::filesystem::path)>;
		auto *finish = new Finish(requests.add<std::filesystem::path>(std::move(answer), [dialog] {
			gtk_native_dialog_destroy(GTK_NATIVE_DIALOG(dialog));
			g_object_unref(dialog); // and with it `finish`
		}));
		g_signal_connect_data(
		    dialog, "response", G_CALLBACK(+[](GtkNativeDialog *self, int response, Finish *done) {
			    std::filesystem::path file;
			    if (response == GTK_RESPONSE_ACCEPT) file = take(gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(self)));
			    const auto call = *done;
			    g_object_unref(self);
			    call(std::move(file));
		    }),
		    finish, +[](gpointer done, GClosure *) { delete static_cast<Finish *>(done); }, GConnectFlags(0));
		gtk_native_dialog_show(GTK_NATIVE_DIALOG(dialog));
	}

	void openFiles(WebKitFileChooserRequest *request) {
		g_object_ref(request);
		dialogs.openFiles(webkit_file_chooser_request_get_select_multiple(request), false,
		    requests.add<PageDialogs::Files>([request](PageDialogs::Files files) {
			    std::vector<const char *> names;
			    for (const auto &file : files) names.push_back(file.c_str());
			    names.push_back(nullptr);
			    if (files.empty()) webkit_file_chooser_request_cancel(request);
			    else webkit_file_chooser_request_select_files(request, names.data());
			    g_object_unref(request);
		    }));
	}

	gboolean message(WebKitScriptDialog *dialog) {
		using Answer = std::optional<std::string>;
		const auto type = webkit_script_dialog_get_dialog_type(dialog);
		if (type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM) return FALSE;
		const auto kind = type == WEBKIT_SCRIPT_DIALOG_ALERT     ? PageDialogs::Kind::alert
		                  : type == WEBKIT_SCRIPT_DIALOG_CONFIRM ? PageDialogs::Kind::confirm
		                                                         : PageDialogs::Kind::prompt;
		const char *initial =
		    kind == PageDialogs::Kind::prompt ? webkit_script_dialog_prompt_get_default_text(dialog) : nullptr;
		webkit_script_dialog_ref(dialog);
		dialogs.message(kind, webkit_script_dialog_get_message(dialog), initial ? initial : "",
		    requests.add<Answer>([dialog, kind](Answer answer) {
			    if (kind == PageDialogs::Kind::confirm)
				    webkit_script_dialog_confirm_set_confirmed(dialog, answer.has_value());
			    if (kind == PageDialogs::Kind::prompt && answer)
				    webkit_script_dialog_prompt_set_text(dialog, answer->c_str());
			    webkit_script_dialog_unref(dialog); // the last one ends it
		    }));
		return TRUE;
	}

	// --- the window ---

	::Window window() const { return GDK_WINDOW_XID(gtk_widget_get_window(plug)); }

	void resize() {
		const IgnoreErrors ignore;
		gtk_window_resize(GTK_WINDOW(plug), width, height);
		gdk_window_resize(gtk_widget_get_window(plug), width, height);
	}
	void show() {
		const IgnoreErrors ignore;
		gtk_widget_show(plug);
		XMapWindow(display(), window());
	}

	void takeKeyboard() {
		if (!plug) return;
		const IgnoreErrors ignore;
		XSetInputFocus(display(), window(), RevertToParent, CurrentTime);
		constexpr long windowActivate = 1, focusIn = 4; // XEmbed's; GtkPlug waits for them
		for (const long what : {windowActivate, focusIn}) {
			XEvent event{};
			event.xclient.type = ClientMessage;
			event.xclient.window = window();
			event.xclient.message_type = XInternAtom(display(), "_XEMBED", False);
			event.xclient.format = 32;
			event.xclient.data.l[0] = CurrentTime;
			event.xclient.data.l[1] = what;
			XSendEvent(display(), window(), False, NoEventMask, &event);
		}
		gtk_widget_grab_focus(GTK_WIDGET(view));
	}

	void toHost(const GdkEventKey *key) {
		if (!plug) return;
		const IgnoreErrors ignore;
		const bool down = key->type == GDK_KEY_PRESS;
		XEvent event{};
		event.xkey.type = down ? KeyPress : KeyRelease;
		event.xkey.window = host;
		event.xkey.root = DefaultRootWindow(display());
		event.xkey.time = key->time;
		event.xkey.state = key->state & 0xffff;
		event.xkey.keycode = key->hardware_keycode;
		event.xkey.same_screen = True;
		XSendEvent(
		    display(), host, True, down ? KeyPressMask : KeyReleaseMask, &event); // or the next around it that listens
	}
};

} // namespace

std::unique_ptr<PageView> PageView::create(PageOptions options) {
	static const bool ready = [] {
		gdk_set_allowed_backends("x11");
		return gtk_init_check(nullptr, nullptr) && GDK_IS_X11_DISPLAY(gdk_display_get_default());
	}();
	if (!ready) return nullptr;
	return std::make_unique<LinuxPageView>(std::move(options));
}
const char *PageView::windowApi() { return "x11"; }
void PageView::pump() {
	if (g_main_depth() > 0) return; // the host runs GTK's loop
	for (int i = 0; i < 200 && g_main_context_iteration(nullptr, FALSE); ++i) {}
}

} // namespace wclap_bridge

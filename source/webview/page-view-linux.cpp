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

std::string string(const char *text) { return text ? text : ""; }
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
		const GdkRGBA nothing{0, 0, 0, 0};
		webkit_web_view_set_background_color(view, &nothing);

		connect(
		    view, "decide-policy",
		    +[](WebKitWebView *, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type,
		         LinuxPageView *self) -> gboolean { return self->decide(decision, type); });
		connect(
		    view, "create", +[](WebKitWebView *, WebKitNavigationAction *action, LinuxPageView *self) -> GtkWidget * {
			    if (webkit_navigation_action_is_user_gesture(action)) // window.open
				    self->openLink(string(webkit_uri_request_get_uri(webkit_navigation_action_get_request(action))));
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
			    self->answerPoll({}); // nobody is there: what is sent from now on waits
			    self->core->resend();
			    const auto now = g_get_monotonic_time();
			    if (now - std::exchange(self->lastCrash, now) > 10 * G_USEC_PER_SEC)
				    self->load(); // not again and again
		    });
		connect(
		    view, "button-press-event", +[](GtkWidget *, GdkEvent *, LinuxPageView *self) -> gboolean {
			    self->takeKeyboard();
			    return FALSE;
		    });
		// WebKit calls a page's own click() a user gesture, too, if it is asked soon after one. These come from the
		// system only.
		for (const auto *input : {"button-press-event", "button-release-event", "touch-event", "key-press-event"})
			connect(
			    view, input, +[](GtkWidget *, GdkEvent *event, LinuxPageView *self) -> gboolean {
				    self->tookInput(event);
				    return FALSE;
			    });
		// WebKit holds a key back until the page has seen it, and lets it through if that didn't use it: PageKeys
		connect(
		    view, "key-press-event", +[](GtkWidget *, GdkEventKey *event, LinuxPageView *self) -> gboolean {
			    if (!self->keys.isBack(*event)) self->keys.press(event->hardware_keycode, *event);
			    return FALSE;
		    });
		g_signal_connect_after(view, "key-press-event",
		    G_CALLBACK(+[](GtkWidget *, GdkEventKey *event, LinuxPageView *self) -> gboolean {
			    self->toHost(event);
			    if (const auto release = self->keys.back(*event)) self->toHost(*release);
			    return TRUE;
		    }),
		    this);
		connect(
		    view, "key-release-event", +[](GtkWidget *, GdkEventKey *event, LinuxPageView *self) -> gboolean {
			    self->heldKey = -1;
			    if (self->keys.release(event->hardware_keycode, *event)) self->toHost(event);
			    return FALSE;
		    });
		connect(
		    view, "focus-out-event", +[](GtkWidget *, GdkEvent *, LinuxPageView *self) -> gboolean {
			    self->heldKey = -1; // its release goes elsewhere
			    return FALSE;
		    });
		connect(
		    view, "run-file-chooser",
		    +[](WebKitWebView *, WebKitFileChooserRequest *request, LinuxPageView *self) -> gboolean {
			    return self->openFiles(request);
		    });
		connect(
		    view, "script-dialog", +[](WebKitWebView *, WebKitScriptDialog *dialog, LinuxPageView *self) -> gboolean {
			    return self->ask(dialog);
		    });
		requests.savingCancelled = [this](int click) {
			checkLater(); // there may be some to tell of
			return downloads.drop(click);
		};
		gtk_widget_show(GTK_WIDGET(view));
		load();
		all.insert(this);
	}

	~LinuxPageView() override {
		all.erase(this);
		core->closed = true;
		const IgnoreErrors ignore;
		answerPoll({});
		requests.cancelAll([this](const std::string &name, int more, bool cancelled) {
			notice(*core, core->notAskedToSave(name, more, cancelled));
		});
		if (checking) g_source_remove(checking);
		g_object_set_data(G_OBJECT(view), kOwner, nullptr);
		g_signal_handlers_disconnect_by_data(view, this);
		g_signal_handlers_disconnect_by_data(scripts, this);
		webkit_web_view_stop_loading(view);
		detach();
		// Closed from inside one of its signals, WebKit still needs the view when that returns. The last reference ends
		// it; only functions of GLib and GTK are called then, as this code may be unloaded.
		if (g_signal_get_invocation_hint(view))
			g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, G_SOURCE_FUNC(gtk_false), view, g_object_unref);
		else {
			gtk_widget_destroy(GTK_WIDGET(view));
			g_object_unref(view);
		}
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
		connect(
		    plug, "destroy", +[](GtkWidget *, LinuxPageView *self) { // by GTK, which would end the page, too
			    self->leave();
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
		gtk_widget_destroy(leave());
	}
	// If a host destroys its window before it tells us, GTK would write to ours, and an X error ends the process
	static void detachDestroyed() {
		for (auto *one : std::set<LinuxPageView *>{all}) {
			if (!all.count(one) || !one->plug) continue;
			bool isThere = false;
			{
				const IgnoreErrors ignore;
				XWindowAttributes attributes;
				isThere = XGetWindowAttributes(display(), one->window(), &attributes);
			}
			if (!isThere) one->detach();
		}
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
	static inline std::set<LinuxPageView *> all;

	GtkWidget *leave() { // the plug
		auto *old = std::exchange(plug, nullptr);
		g_signal_handlers_disconnect_by_data(old, this);
		gtk_container_remove(GTK_CONTAINER(old), GTK_WIDGET(view));
		return old;
	}

	const std::shared_ptr<PageCore> core;
	const PageDialogs &dialogs;
	PageRequests requests;
	using Ask = PageRequests::Ask;
	using Answer = std::optional<std::string>;
	WebKitUserContentManager *scripts = nullptr;
	WebKitWebView *view = nullptr;
	GtkWidget *plug = nullptr; // around the view while there is a parent
	::Window host = 0;
	int width = 400, height = 300;
	bool visible = true;
	struct Key { // what the host gets of a key's event
		GdkEventType type;
		guint32 time;
		guint state;
		guint16 hardware_keycode;
		Key(const GdkEventKey &event)
		    : type(event.type), time(event.time), state(event.state), hardware_keycode(event.hardware_keycode) {}
		bool operator==(const Key &) const = default;
	};
	PageKeys<Key> keys;
	int heldKey = -1;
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
			response = keep->respond(string(webkit_uri_scheme_request_get_uri(request)), string(range));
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
			core->arrived();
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

	void openLink(const std::string &url) {
		if (!PageCore::isExternal(url) || !requests.allows(Ask::link)) return;
		if (const auto open = dialogs.openLink) open(url); // a copy: it may close us
		else g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr);
	}

	gboolean decide(WebKitPolicyDecision *decision, WebKitPolicyDecisionType type) {
		if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
			if (webkit_response_policy_decision_is_mime_type_supported(WEBKIT_RESPONSE_POLICY_DECISION(decision)))
				return FALSE;
			if (requests.savesLeft(downloads.count())) webkit_policy_decision_download(decision);
			else {
				webkit_policy_decision_ignore(decision);
				auto *request = webkit_response_policy_decision_get_request(WEBKIT_RESPONSE_POLICY_DECISION(decision));
				refuse(core->takeDownloadName(string(webkit_uri_request_get_uri(request))));
			}
			return TRUE;
		}
		auto *action =
		    webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
		const auto url = string(webkit_uri_request_get_uri(webkit_navigation_action_get_request(action)));
		const bool clicked = webkit_navigation_action_is_user_gesture(action);
		if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) {
			webkit_policy_decision_ignore(decision);
			if (clicked) openLink(url);
			return TRUE;
		}
		if (core->isDownload(url)) {
			const bool served = core->isServed(url); // WebKit's downloads know nothing of our scheme
			if (served || PageDownloads::isOurs(url)) {
				const auto wanted = requests.claim(core->takeDownloadName(url), downloads.count());
				const bool ignore = served || !wanted.click;
				if (ignore) webkit_policy_decision_ignore(decision);
				if (!wanted.click) refuse(wanted.name);
				else if (served) saveServed(url, wanted);
				else {
					downloads.clicked(url, wanted);
					checkLater();
				}
				return ignore;
			}
		}
		if (core->isOwnPage(url)) return FALSE;
		for (const auto *inner : {"about:", "blob:", "data:"}) // frames; WebKit itself refuses data: for the window
			if (url.rfind(inner, 0) == 0) return FALSE;
		// WebKitGTK doesn't tell which frame this is for, so other sites don't get into frames either
		webkit_policy_decision_ignore(decision);
		if (clicked) openLink(url);
		return TRUE;
	}

	// --- requests to the user: the system's dialogs come from WebKit itself, except for saving ---

	// Files are written beside the old one and take its place in one step when they are complete.
	struct Download {
		PageSave save; // the place
		std::filesystem::path file;
		std::string error;
		std::shared_ptr<const PageCore> page;
	};
	static std::filesystem::path besides(const std::filesystem::path &target) {
		return target.parent_path() /
		       ("." + target.filename().string() + "." + std::to_string(g_random_int()) + ".part");
	}
	// Who may read a file stays as it was
	static void keepPermissions(const std::filesystem::path &file, const std::filesystem::path &old) {
		std::error_code none;
		const auto status = std::filesystem::status(old, none);
		if (std::filesystem::exists(status))
			std::filesystem::permissions(file, status.permissions() & std::filesystem::perms::all, none); // no setuid
	}
	static std::string putInPlace(const std::filesystem::path &file, const std::filesystem::path &target) {
		std::error_code error, ignored;
		keepPermissions(file, target);
		std::filesystem::rename(file, target, error); // refuses a folder
		if (error) std::filesystem::remove(file, ignored);
		return error ? error.message() : "";
	}
	static std::string whyNotSaved(const std::filesystem::path &target, const std::string &why) {
		return "\"" + take(g_filename_display_name(target.filename().c_str())) + "\" couldn't be saved." +
		       (why.empty() ? "" : "\n" + why);
	}
	void notSaved(const std::filesystem::path &target, const std::string &why) {
		const auto text = whyNotSaved(target, why);
		requests.tell([this, text] { showAlert(text); }, [this, text] { notice(*core, text); });
	}
	void showAlert(const std::string &text) {
		if (const auto show = dialogs.message) // a copy: it may close us
			return show(PageDialogs::Kind::alert, text, "", requests.add<Answer>(Ask::alert, [](Answer) {}));
		auto *dialog = alertWith(text);
		using Finish = std::function<void(Answer)>;
		auto *finish = new Finish(requests.add<Answer>(
		    Ask::alert, [](Answer) {}, [dialog] { gtk_widget_destroy(dialog); })); // and with it `finish`
		g_signal_connect_data(
		    dialog, "response", G_CALLBACK(+[](GtkWidget *self, int, Finish *done) {
			    const auto call = *done;
			    gtk_widget_destroy(self);
			    call({});
		    }),
		    finish, +[](gpointer done, GClosure *) { delete static_cast<Finish *>(done); }, GConnectFlags(0));
		gtk_widget_show(dialog);
	}

	static GtkWidget *alertWith(const std::string &text) {
		return gtk_message_dialog_new(
		    nullptr, GtkDialogFlags(0), GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE, "%s", text.c_str());
	}
	// When the view is gone: nobody waits for it
	static void notice(const PageCore &page, const std::string &text) {
		if (page.notice(text)) return;
		auto *dialog = alertWith(text);
		g_signal_connect(dialog, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
		gtk_widget_show(dialog);
	}

	static constexpr const char *kAgain = "wclap-again";
	PageDownloads downloads;
	guint checking = 0;
	void checkLater() {
		if (!checking)
			checking = g_timeout_add(PageDownloads::again, G_SOURCE_FUNC(+[](LinuxPageView *self) -> gboolean {
				self->check();
				return FALSE;
			}),
			    this);
	}
	void refuse(const std::string &name) {
		requests.refuse(name);
		if (requests.waitsRefused()) checkLater();
	}
	void check() {
		std::vector<std::string> missing, lost;
		downloads.check(missing, lost);
		for (const auto &name : lost) requests.refuse(name);
		checking = 0;
		if (downloads.count() || requests.waitsRefused()) checkLater();
		for (const auto &url : missing) {
			auto *download = webkit_web_view_download_uri(view, url.c_str());
			g_object_set_data(G_OBJECT(download), kAgain, download);
			g_object_unref(download); // WebKit keeps it until it is done
		}
		if (requests.hasRefused())
			requests.tellRefused([this](const std::string &name, int more, bool cancelled) {
				showAlert(core->notAskedToSave(name, more, cancelled));
				return true;
			}); // may close us
	}
	static std::string addressOf(WebKitDownload *download) {
		auto *request = webkit_download_get_request(download);
		return request ? string(webkit_uri_request_get_uri(request)) : "";
	}
	static gboolean decideDestination(WebKitDownload *download, char *suggested, gpointer) {
		auto *owner = ownerOf(webkit_download_get_web_view(download));
		const auto url = addressOf(download);
		std::optional<PageFile> wanted;
		if (owner) {
			const bool again = g_object_get_data(G_OBJECT(download), kAgain);
			const auto known =
			    owner->downloads.has(url) || again ? "" : owner->core->takeDownloadName(url, string(suggested));
			wanted = owner->downloads.take(url, again, {known});
		}
		if (!wanted) {
			webkit_download_cancel(download);
			return TRUE;
		}
		g_object_ref(download);
		owner->saveFile(*wanted, [download, page = owner->core](std::filesystem::path target) {
			std::string why;
			const auto behind = pageSaveTarget(target, why);
			if (target.empty() || !behind) {
				auto *view = ownerOf(webkit_download_get_web_view(download));
				if (!behind && view) view->notSaved(target, why);
				webkit_download_cancel(download);
			} else {
				auto *saving = new Download{PageSave{*behind}, besides(*behind), "", page};
				g_signal_connect(download, "failed", G_CALLBACK(+[](WebKitDownload *, GError *error, Download *d) {
					d->error = string(error->message);
				}),
				    saving);
				// comes after "failed", too
				g_signal_connect_data(
				    download, "finished", G_CALLBACK(+[](WebKitDownload *self, Download *d) {
					    std::error_code ignored;
					    const auto &target = d->save.target;
					    if (d->error.empty() && !d->save.isReplaced()) d->error = putInPlace(d->file, target);
					    else std::filesystem::remove(d->file, ignored);
					    if (d->save.isReplaced()) return;
					    if (d->error.empty()) return d->save.isThere();
					    if (auto *view = ownerOf(webkit_download_get_web_view(self))) view->notSaved(target, d->error);
					    else notice(*d->page, whyNotSaved(target, d->error));
				    }),
				    saving, +[](gpointer d, GClosure *) { delete static_cast<Download *>(d); }, GConnectFlags(0));
				webkit_download_set_destination(download, saving->file.c_str());
			}
			g_object_unref(download);
		});
		return TRUE;
	}

	void saveServed(const std::string &url, const PageFile &wanted) {
		saveFile(wanted, [this, page = core, url](std::filesystem::path target) {
			if (target.empty()) return;
			// The plugin may close us in there: the user has chosen a place, and gets the file or a message even so
			const auto response = page->respond(url, "");
			const auto failed = [&](const std::string &why) {
				if (page->closed) notice(*page, whyNotSaved(target, why));
				else notSaved(target, why);
			};
			if (response.status != 200) return failed("");
			std::string why;
			const auto behind = pageSaveTarget(target, why);
			if (!behind) return failed(why);
			const auto file = besides(*behind);
			std::ofstream stream(file, std::ios::binary);
			if (stream) keepPermissions(file, *behind); // `errno` stays otherwise
			stream.write(reinterpret_cast<const char *>(response.body.data()), std::streamsize(response.body.size()));
			stream.close();
			std::error_code ignored;
			auto error = stream ? putInPlace(file, *behind) : std::string{g_strerror(errno)};
			if (!stream) std::filesystem::remove(file, ignored);
			if (!error.empty()) failed(error);
			else PageSave{*behind}.isThere();
		});
	}

	void saveFile(const PageFile &wanted, std::function<void(std::filesystem::path)> answer) {
		const auto file = wanted.click ? wanted : requests.claim(wanted.name, downloads.count());
		if (file.click)
			return requests.saveFor(
			    file, [=, this, name = file.name] { showSaveDialog(name, answer); }, [=] { answer({}); });
		answer({});
		refuse(wanted.name);
	}
	void showSaveDialog(const std::string &name, std::function<void(std::filesystem::path)> answer) {
		if (const auto save = dialogs.saveFile) return save(name, requests.add(Ask::save, std::move(answer)));
		auto *dialog = gtk_file_chooser_native_new(nullptr, nullptr, GTK_FILE_CHOOSER_ACTION_SAVE, nullptr, nullptr);
		gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), name.c_str());
		gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
		using Finish = std::function<void(std::filesystem::path)>;
		auto *finish = new Finish(requests.add(Ask::save, std::move(answer), [dialog] {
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

	gboolean openFiles(WebKitFileChooserRequest *request) {
		if (!requests.allows(Ask::openFiles)) {
			webkit_file_chooser_request_cancel(request);
			return TRUE;
		}
		const auto open = dialogs.openFiles; // a copy: it may close us
		if (!open) return FALSE;             // WebKit's own
		g_object_ref(request);
		open(webkit_file_chooser_request_get_select_multiple(request), false,
		    requests.add<PageDialogs::Files>(Ask::openFiles, [request](PageDialogs::Files files) {
			    std::vector<const char *> names;
			    for (const auto &file : files) names.push_back(file.c_str());
			    names.push_back(nullptr);
			    if (files.empty()) webkit_file_chooser_request_cancel(request);
			    else webkit_file_chooser_request_select_files(request, names.data());
			    g_object_unref(request);
		    }));
		return TRUE;
	}

	gboolean ask(WebKitScriptDialog *dialog) {
		const auto type = webkit_script_dialog_get_dialog_type(dialog);
		if (type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM) { // a page can't keep the user
			webkit_script_dialog_confirm_set_confirmed(dialog, TRUE);
			return TRUE;
		}
		if (!requests.allows(Ask::message)) return TRUE; // which closes it, as if cancelled
		const auto show = dialogs.message;               // a copy: it may close us
		if (!show) return FALSE;                         // WebKit's own
		const auto kind = type == WEBKIT_SCRIPT_DIALOG_ALERT     ? PageDialogs::Kind::alert
		                  : type == WEBKIT_SCRIPT_DIALOG_CONFIRM ? PageDialogs::Kind::confirm
		                                                         : PageDialogs::Kind::prompt;
		const char *initial =
		    kind == PageDialogs::Kind::prompt ? webkit_script_dialog_prompt_get_default_text(dialog) : nullptr;
		webkit_script_dialog_ref(dialog);
		show(kind, string(webkit_script_dialog_get_message(dialog)), string(initial),
		    requests.add<Answer>(
		        kind == PageDialogs::Kind::alert ? Ask::alert : Ask::message, [dialog, kind](Answer answer) {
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

	// As a window manager would: GTK lays its content out when X11 reports the new size
	void resize() {
		const IgnoreErrors ignore;
		gtk_window_set_default_size(GTK_WINDOW(plug), width, height);
		XResizeWindow(display(), window(), unsigned(width), unsigned(height));
	}
	void show() {
		const IgnoreErrors ignore;
		gtk_widget_show(plug);
		XMapWindow(display(), window());
	}

	// The XEmbed protocol (freedesktop.org, "Messages sent from the embedder to the client"): the window around a
	// GtkPlug tells it that it is active and has the focus, or it draws no caret and gives its content no keys. A
	// host's window doesn't, so we do.
	void tellPlug(long message, long detail, Time when) {
		XEvent event{};
		auto &xembed = event.xclient;
		xembed.type = ClientMessage;
		xembed.window = window();
		xembed.message_type = gdk_x11_get_xatom_by_name("_XEMBED");
		xembed.format = 32;
		const long content[] = {long(when), message, detail, 0, 0};
		std::copy(std::begin(content), std::end(content), xembed.data.l);
		XSendEvent(display(), xembed.window, False, NoEventMask, &event);
	}
	void takeKeyboard() {
		if (!plug) return;
		enum { XEMBED_WINDOW_ACTIVATE = 1, XEMBED_FOCUS_IN = 4, XEMBED_FOCUS_CURRENT = 0 };
		const IgnoreErrors ignore;
		const Time when = gtk_get_current_event_time(); // of the click: a later change of focus wins
		gtk_widget_grab_focus(GTK_WIDGET(view));
		XSetInputFocus(display(), window(), RevertToParent, when);
		tellPlug(XEMBED_WINDOW_ACTIVATE, 0, when);
		tellPlug(XEMBED_FOCUS_IN, XEMBED_FOCUS_CURRENT, when);
	}

	void tookInput(const GdkEvent *event) {
		switch (event->type) {
		case GDK_KEY_PRESS:
			if (std::exchange(heldKey, event->key.hardware_keycode) == event->key.hardware_keycode) return; // repeats
			return requests.userInput();
		case GDK_BUTTON_PRESS: // for a double click there is another event besides
		case GDK_TOUCH_BEGIN:
			return requests.userInput();
		case GDK_BUTTON_RELEASE:
		case GDK_TOUCH_END:
			return requests.userInputEnds();
		default:
			return;
		}
	}

	void toHost(const GdkEventKey *event) { toHost(Key{*event}); }
	void toHost(const Key &key) {
		if (!plug) return;
		const IgnoreErrors ignore;
		const bool down = key.type == GDK_KEY_PRESS;
		XEvent event{};
		event.xkey.type = down ? KeyPress : KeyRelease;
		event.xkey.window = host;
		event.xkey.root = DefaultRootWindow(display());
		event.xkey.time = key.time;
		event.xkey.state = key.state & 0xffff;
		event.xkey.keycode = key.hardware_keycode;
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
	if (!gdk_display_get_default()) return;
	LinuxPageView::detachDestroyed(); // once: it asks the server for each page
	const IgnoreErrors ignore;        // one may also go right after that
	for (int i = 0; i < 200 && g_main_context_iteration(nullptr, FALSE); ++i) {}
}

} // namespace wclap_bridge

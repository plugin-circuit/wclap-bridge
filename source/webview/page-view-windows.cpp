// PageView on Windows: Edge's WebView2, whose runtime is part of Windows 11 and nearly every Windows 10.
//
// It starts asynchronously and lives in processes of its own: until it is there, everything asked for is remembered.
#include "page-core.h"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <WebView2.h>

#include <atomic>
#include <cmath>
#include <deque>

extern "C" IMAGE_DOS_HEADER __ImageBase; // this module, a DLL inside the host

namespace wclap_bridge {

namespace {

constexpr UINT kSaveFile = WM_APP + 1;

std::wstring wide(std::string_view text) {
	std::wstring result(size_t(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0)), 0);
	MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), int(result.size()));
	return result;
}
std::string narrow(std::wstring_view text) {
	std::string result(
	    size_t(WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr)), 0);
	WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), result.data(), int(result.size()), nullptr, nullptr);
	return result;
}
std::string take(LPWSTR text) { // from a COM function that leaves freeing it to us
	std::string result = text ? narrow(text) : "";
	CoTaskMemFree(text);
	return result;
}

template <class T>
class Com {
public:
	Com() = default;
	Com(T *other, bool addRef = true) : object(other) {
		if (object && addRef) object->AddRef();
	}
	Com(const Com &other) : Com(other.object) {}
	Com &operator=(Com other) {
		std::swap(object, other.object);
		return *this;
	}
	~Com() {
		if (object) object->Release();
	}
	T *operator->() const { return object; }
	T *get() const { return object; }
	explicit operator bool() const { return object; }
	T **out() {
		*this = {};
		return &object;
	}

private:
	T *object = nullptr;
};

// A COM event handler from a function
template <class Interface, class Invoke = decltype(&Interface::Invoke)>
class Handler;
template <class Interface, class... Args>
class Handler<Interface, HRESULT (STDMETHODCALLTYPE Interface::*)(Args...)> final : public Interface {
public:
	Handler(const IID &interfaceId, std::function<void(Args...)> f) : own(interfaceId), function(std::move(f)) {}
	HRESULT STDMETHODCALLTYPE Invoke(Args... args) override {
		function(args...);
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
	ULONG STDMETHODCALLTYPE Release() override {
		const ULONG left = --references;
		if (!left) delete this;
		return left;
	}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **object) override {
		if (!IsEqualIID(id, IID_IUnknown) && !IsEqualIID(id, own)) {
			*object = nullptr;
			return E_NOINTERFACE;
		}
		*object = static_cast<Interface *>(this);
		AddRef();
		return S_OK;
	}

private:
	const IID own;
	const std::function<void(Args...)> function;
	std::atomic<ULONG> references = 0;
};
template <class Interface, class Function>
Com<Interface> handler(const IID &interfaceId, Function function) {
	return {new Handler<Interface>(interfaceId, std::move(function))};
}

class WindowsPageView final : public PageView {
public:
	explicit WindowsPageView(PageOptions options)
	    // a name under localhost is a secure origin, and never looked up
	    : core(std::make_shared<PageCore>(std::move(options), "https", ".localhost")), dialogs(core->options.dialogs),
	      comReady(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
		static const bool registered = [] {
			WNDCLASSEXW c{};
			c.cbSize = sizeof(c);
			c.lpfnWndProc = procedure;
			c.hInstance = module();
			c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
			c.lpszClassName = kClass; // a class belongs to its module: other copies of this code don't meet it
			return RegisterClassExW(&c) != 0;
		}();
		if (registered)
			window = CreateWindowExW(
			    0, kClass, L"", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 400, 300, nullptr, nullptr, module(), nullptr);
		if (!window) return;
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
		core->unusedKey = [this](bool down, int key, int modifiers) { toHost(down, key, modifiers); };
		start();
	}

	~WindowsPageView() override {
		core->closed = true;
		requests.cancelAll();
		if (controller) controller->Close();
		if (window) {
			SetWindowLongPtrW(window, GWLP_USERDATA, 0);
			DestroyWindow(window);
		}
		web = {};
		controller = {};
		environment = {};
		if (comReady) CoUninitialize();
	}

	bool isOpen() const { return window != nullptr; }

	bool attach(void *parent) override {
		if (!parent || !IsWindow(static_cast<HWND>(parent))) return false;
		SetWindowLongPtrW(window, GWL_STYLE, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS | (visible ? WS_VISIBLE : 0));
		if (!SetParent(window, static_cast<HWND>(parent))) return false;
		SetWindowPos(window, nullptr, 0, 0, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		if (controller) controller->NotifyParentWindowPositionChanged();
		return true;
	}
	void detach() override {
		if (GetAncestor(window, GA_PARENT) == GetDesktopWindow()) return;
		ShowWindow(window, SW_HIDE);
		SetParent(window, nullptr);
		SetWindowLongPtrW(window, GWL_STYLE, WS_POPUP | WS_CLIPCHILDREN);
	}
	void setSize(uint32_t w, uint32_t h) override {
		width = int(w);
		height = int(h);
		SetWindowPos(window, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	}
	void setVisible(bool show) override {
		visible = show;
		if (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD) ShowWindow(window, show ? SW_SHOWNA : SW_HIDE);
		if (controller) controller->put_IsVisible(show);
	}
	void *engine() const override { return web.get(); }

	bool send(const void *data, size_t size) override {
		if (!core->queue(data, size)) return false;
		if (listening) flush();
		return true;
	}

private:
	static constexpr const wchar_t *kClass = L"WclapPageView";

	const std::shared_ptr<PageCore> core;
	const PageDialogs &dialogs;
	const bool comReady;
	PageRequests requests;
	HWND window = nullptr;
	int width = 400, height = 300;
	bool visible = true, listening = false, missing = false;
	double zoom = 1;
	Com<ICoreWebView2Environment> environment;
	Com<ICoreWebView2Controller> controller;
	Com<ICoreWebView2> web;
	ULONGLONG lastCrash = 0;
	struct Save {
		Com<ICoreWebView2DownloadStartingEventArgs> download;
		Com<ICoreWebView2Deferral> deferral;
	};
	std::deque<Save> saves;

	static HINSTANCE module() { return reinterpret_cast<HINSTANCE>(&__ImageBase); }

	// Hosts can set the page's zoom, also before WebView2 has started: with the window message of this name, the factor
	// times 1000 as WPARAM. It returns 1, which other windows don't, and with 0 changes nothing.
	static UINT zoomMessage() {
		static const UINT message = RegisterWindowMessageW(L"wclap-bridge.page-zoom");
		return message;
	}

	static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
		auto *self = reinterpret_cast<WindowsPageView *>(GetWindowLongPtrW(window, GWLP_USERDATA));
		if (self) {
			if (message == zoomMessage()) {
				if (w) self->zoom = double(w) / 1000;
				if (w && self->controller) self->controller->put_ZoomFactor(self->zoom);
				return 1;
			}
			switch (message) {
			case WM_SIZE:
				self->fit();
				break;
			case WM_MOVE:
				if (self->controller) self->controller->NotifyParentWindowPositionChanged();
				break;
			case WM_SETFOCUS:
				if (self->controller) self->controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
				return 0;
			case WM_PAINT:
				if (self->missing) return self->paintMissing();
				break;
			case WM_ERASEBKGND:
				if (!self->missing) return 1; // the page does it, or nobody: no flash of white
				break;
			case kSaveFile:
				self->askWhereToSave();
				return 0;
			default:
				break;
			}
		}
		return DefWindowProcW(window, message, w, l);
	}

	LRESULT paintMissing() {
		PAINTSTRUCT paint;
		HDC context = BeginPaint(window, &paint);
		RECT area;
		GetClientRect(window, &area);
		FillRect(context, &area, GetSysColorBrush(COLOR_WINDOW));
		SelectObject(context, GetStockObject(DEFAULT_GUI_FONT));
		InflateRect(&area, -16, -16);
		DrawTextW(context, L"This plugin's window needs the Microsoft Edge WebView2 Runtime.", -1, &area, DT_WORDBREAK);
		EndPaint(window, &paint);
		return 0;
	}

	void fit() {
		if (!controller) return;
		RECT area;
		GetClientRect(window, &area);
		controller->put_Bounds(area);
	}

	void start() {
		// The pages' storage: per user, not next to the host's program, where WebView2 would put it
		std::wstring folder;
		PWSTR local = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)))
			folder = std::wstring(local) + L"\\wclap-bridge\\WebView2";
		CoTaskMemFree(local);
		const auto page = core; // `this` may be gone when these come
		const auto created = handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
		    IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
		    [this, page](HRESULT, ICoreWebView2Environment *made) {
			    if (page->closed) return;
			    if (!made) return fail();
			    environment = made;
			    const auto controlled = handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
			        IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
			        [this, page](HRESULT, ICoreWebView2Controller *c) {
				        if (page->closed) {
					        if (c) c->Close();
				        } else if (c) begin(c);
				        else fail();
			        });
			    if (FAILED(environment->CreateCoreWebView2Controller(window, controlled.get()))) fail();
		    });
		if (FAILED(CreateCoreWebView2EnvironmentWithOptions(
		        nullptr, folder.empty() ? nullptr : folder.c_str(), nullptr, created.get())))
			fail();
	}
	void fail() {
		missing = true;
		InvalidateRect(window, nullptr, TRUE);
	}

	void begin(ICoreWebView2Controller *made) {
		controller = made;
		if (FAILED(controller->get_CoreWebView2(web.out())) || !web) return fail();
		Com<ICoreWebView2Controller2> transparent;
		if (SUCCEEDED(
		        controller->QueryInterface(IID_ICoreWebView2Controller2, reinterpret_cast<void **>(transparent.out()))))
			transparent->put_DefaultBackgroundColor({0, 0, 0, 0});

		Com<ICoreWebView2Settings> settings;
		web->get_Settings(settings.out());
		settings->put_AreDefaultContextMenusEnabled(FALSE);
		settings->put_AreDevToolsEnabled(FALSE);
		settings->put_AreHostObjectsAllowed(FALSE);
		settings->put_IsStatusBarEnabled(FALSE);
		settings->put_IsZoomControlEnabled(FALSE);
		settings->put_IsBuiltInErrorPageEnabled(FALSE);
		if (dialogs.message) settings->put_AreDefaultScriptDialogsEnabled(FALSE);
		Com<ICoreWebView2Settings3> more;
		if (SUCCEEDED(settings->QueryInterface(IID_ICoreWebView2Settings3, reinterpret_cast<void **>(more.out()))))
			more->put_AreBrowserAcceleratorKeysEnabled(FALSE); // F5, Ctrl+P

		listen();
		// There are no worlds apart here: our script comes first, keeps the way to us for itself and takes it from the
		// page
		const auto script = PageCore::script(R"js((() => {
		const native = window.chrome.webview, post = native.postMessage.bind(native), on = native.addEventListener.bind(native)
		if (window.parent === window) delete window.chrome.webview
		return {
			post,
			listen: (receive) => {
				on('message', (event) => receive([event.data]))
				post('n')
			},
			keys: true,
		}
	})())js");
		const auto page = core;
		web->AddScriptToExecuteOnDocumentCreated(
		    wide(script).c_str(), handler<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
		                              IID_ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler,
		                              [this, page](HRESULT, LPCWSTR) {
			                              if (!page->closed) load();
		                              })
		                              .get());
		controller->put_ZoomFactor(zoom);
		controller->put_IsVisible(visible);
		fit();
	}

	void load() { web->Navigate(wide(core->startUrl).c_str()); }

	void flush() {
		for (const auto &text : core->takeQueue()) web->PostWebMessageAsString(wide(text).c_str());
	}

	void listen() {
		EventRegistrationToken token;
		// Main frame only: other frames' messages go to their own frame objects, which we don't have
		web->add_WebMessageReceived(
		    handler<ICoreWebView2WebMessageReceivedEventHandler>(IID_ICoreWebView2WebMessageReceivedEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *event) {
			        LPWSTR source = nullptr, message = nullptr;
			        event->get_Source(&source);
			        if (!core->isOwnPage(take(source)) || FAILED(event->TryGetWebMessageAsString(&message))) return;
			        const auto text = take(message);
			        if (text == "n") {
				        listening = true;
				        return flush();
			        }
			        const auto keep = core; // the plugin may close us in there
			        keep->receiveFromScript(text);
		        })
		        .get(),
		    &token);

		web->AddWebResourceRequestedFilter(wide(core->origin + "/*").c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
		web->add_WebResourceRequested(
		    handler<ICoreWebView2WebResourceRequestedEventHandler>(IID_ICoreWebView2WebResourceRequestedEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2WebResourceRequestedEventArgs *event) { serve(event); })
		        .get(),
		    &token);

		web->add_NavigationStarting(
		    handler<ICoreWebView2NavigationStartingEventHandler>(IID_ICoreWebView2NavigationStartingEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *event) {
			        LPWSTR uri = nullptr;
			        event->get_Uri(&uri);
			        const auto url = take(uri);
			        if (core->isOwnPage(url)) {
				        listening = false; // until the new document says so
				        return;
			        }
			        event->put_Cancel(TRUE);
			        BOOL clicked = FALSE;
			        event->get_IsUserInitiated(&clicked);
			        if (clicked) openLink(url);
		        })
		        .get(),
		    &token);
		web->add_NewWindowRequested(
		    handler<ICoreWebView2NewWindowRequestedEventHandler>(IID_ICoreWebView2NewWindowRequestedEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2NewWindowRequestedEventArgs *event) {
			        event->put_Handled(TRUE);
			        LPWSTR uri = nullptr;
			        BOOL clicked = FALSE;
			        event->get_Uri(&uri);
			        event->get_IsUserInitiated(&clicked);
			        const auto url = take(uri);
			        if (clicked) openLink(url);
		        })
		        .get(),
		    &token);
		web->add_ProcessFailed(
		    handler<ICoreWebView2ProcessFailedEventHandler>(IID_ICoreWebView2ProcessFailedEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *event) {
			        COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
			        event->get_ProcessFailedKind(&kind);
			        if (kind != COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) return;
			        const auto now = GetTickCount64();
			        if (!lastCrash || now - lastCrash > 10000) load(); // not again and again
			        lastCrash = now;
		        })
		        .get(),
		    &token);

		if (dialogs.message)
			web->add_ScriptDialogOpening(
			    handler<ICoreWebView2ScriptDialogOpeningEventHandler>(IID_ICoreWebView2ScriptDialogOpeningEventHandler,
			        [this](ICoreWebView2 *, ICoreWebView2ScriptDialogOpeningEventArgs *event) { message(event); })
			        .get(),
			    &token);

		Com<ICoreWebView2_4> downloads;
		if (SUCCEEDED(web->QueryInterface(IID_ICoreWebView2_4, reinterpret_cast<void **>(downloads.out()))))
			downloads->add_DownloadStarting(
			    handler<ICoreWebView2DownloadStartingEventHandler>(IID_ICoreWebView2DownloadStartingEventHandler,
			        [this](ICoreWebView2 *, ICoreWebView2DownloadStartingEventArgs *event) {
				        event->put_Handled(TRUE); // without the browser's own window for it
				        Save save{event, {}};
				        event->GetDeferral(save.deferral.out());
				        saves.push_back(std::move(save));
				        PostMessageW(window, kSaveFile, 0, 0); // a dialog mustn't run inside an event of WebView2
			        })
			        .get(),
			    &token);
	}

	void serve(ICoreWebView2WebResourceRequestedEventArgs *event) {
		Com<ICoreWebView2WebResourceRequest> request;
		Com<ICoreWebView2HttpRequestHeaders> sent;
		event->get_Request(request.out());
		LPWSTR uri = nullptr, range = nullptr;
		request->get_Uri(&uri);
		if (SUCCEEDED(request->get_Headers(sent.out()))) sent->GetHeader(L"Range", &range);
		const auto keep = core; // the plugin may close us in there
		const auto made = environment;
		const auto url = take(uri), part = take(range);
		const auto response = keep->respond(url, part);
		std::string headers;
		for (const auto &[name, value] : response.headers) headers += name + ": " + value + "\r\n";
		const Com<IStream> body{SHCreateMemStream(response.body.data(), UINT(response.body.size())), false};
		Com<ICoreWebView2WebResourceResponse> answer;
		const auto *reason = response.status == 200   ? L"OK"
		                     : response.status == 206 ? L"Partial Content"
		                                              : L"Not Found";
		made->CreateWebResourceResponse(body.get(), response.status, reason, wide(headers).c_str(), answer.out());
		event->put_Response(answer.get());
	}

	void openLink(const std::string &url) {
		if (!PageCore::isExternal(url)) return;
		if (dialogs.openLink) dialogs.openLink(url);
		else ShellExecuteW(nullptr, L"open", wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	// --- requests to the user: the system's dialogs come from WebView2 itself, except for saving ---

	void askWhereToSave() {
		if (saves.empty()) return;
		const Save save = std::move(saves.front());
		saves.pop_front();
		LPWSTR proposed = nullptr;
		save.download->get_ResultFilePath(&proposed);
		const auto name = narrow(std::filesystem::path{wide(take(proposed))}.filename().native());
		const auto finish = requests.add<std::filesystem::path>([save](std::filesystem::path file) {
			if (file.empty()) save.download->put_Cancel(TRUE);
			else save.download->put_ResultFilePath(file.c_str());
			save.deferral->Complete();
		});
		if (dialogs.saveFile) return dialogs.saveFile(name, finish);
		// This runs messages until the user is done, and the host may close us meanwhile: nothing of ours after it
		std::filesystem::path file;
		Com<IFileSaveDialog> dialog;
		if (SUCCEEDED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileSaveDialog,
		        reinterpret_cast<void **>(dialog.out())))) {
			dialog->SetFileName(wide(name).c_str());
			Com<IShellItem> item;
			LPWSTR path = nullptr;
			if (SUCCEEDED(dialog->Show(GetAncestor(window, GA_ROOT))) && SUCCEEDED(dialog->GetResult(item.out())) &&
			    SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
				file = path;
			CoTaskMemFree(path);
		}
		finish(std::move(file));
	}

	void message(ICoreWebView2ScriptDialogOpeningEventArgs *event) {
		COREWEBVIEW2_SCRIPT_DIALOG_KIND type{};
		event->get_Kind(&type);
		if (type == COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD) {
			event->Accept();
			return;
		}
		const auto kind = type == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT     ? PageDialogs::Kind::alert
		                  : type == COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM ? PageDialogs::Kind::confirm
		                                                                    : PageDialogs::Kind::prompt;
		LPWSTR text = nullptr, initial = nullptr;
		event->get_Message(&text);
		event->get_DefaultText(&initial);
		const Com<ICoreWebView2ScriptDialogOpeningEventArgs> dialog{event};
		Com<ICoreWebView2Deferral> deferral;
		event->GetDeferral(deferral.out());
		using Answer = std::optional<std::string>;
		const auto question = take(text), proposal = take(initial);
		dialogs.message(kind, question, proposal, requests.add<Answer>([dialog, deferral](Answer answer) {
			if (answer) {
				dialog->put_ResultText(wide(*answer).c_str());
				dialog->Accept();
			}
			deferral->Complete();
		}));
	}

	// --- keys ---

	// WebView2 keeps the keys it gets. Those the page doesn't use go to the first window around us that isn't of this
	// module (a plugin that hosts plugins has windows in between), as if they had been pressed there.
	void toHost(bool down, int key, int modifiers) {
		HWND host = window;
		while (host && reinterpret_cast<HINSTANCE>(GetClassLongPtrW(host, GCLP_HMODULE)) == module())
			host = GetAncestor(host, GA_PARENT);
		if (!host || host == GetDesktopWindow()) return;
		const bool alt = modifiers & 4, repeat = modifiers & 8;
		LPARAM details = 1 | LPARAM(MapVirtualKeyW(UINT(key), MAPVK_VK_TO_VSC) & 0xff) << 16;
		if (alt) details |= LPARAM(1) << 29;
		if (repeat || !down) details |= LPARAM(1) << 30;
		if (!down) details |= LPARAM(1) << 31;
		PostMessageW(
		    host, down ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : (alt ? WM_SYSKEYUP : WM_KEYUP), WPARAM(key), details);
	}
};

} // namespace

std::unique_ptr<PageView> PageView::create(PageOptions options) {
	auto view = std::make_unique<WindowsPageView>(std::move(options));
	if (!view->isOpen()) return nullptr;
	return view;
}
const char *PageView::windowApi() { return "win32"; }
void PageView::pump() {}

} // namespace wclap_bridge

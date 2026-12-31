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
#include <set>

extern "C" IMAGE_DOS_HEADER __ImageBase; // this module, a DLL inside the host

namespace wclap_bridge {

namespace {

constexpr UINT kAskUser = WM_APP + 1;
constexpr UINT_PTR kRefused = 1; // timer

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
		window = CreateWindowExW(0, windowClass.name(), L"", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 400, 300, nullptr,
		    nullptr, module(), nullptr);
		if (!window) return;
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
		core->unusedKey = [this](bool down, int key, int modifiers) { unusedKey(down, key, modifiers); };
		requests.savingCancelled = [this](int) {
			SetTimer(window, kRefused, PageDownloads::again, nullptr); // there may be some to tell of
			return std::vector<std::string>{};
		};
		core->userInput = [this](bool ends) {
			if (!isUserHere()) return;
			if (ends) requests.userInputEnds();
			else requests.userInput();
		};
		start();
	}

	~WindowsPageView() override {
		core->closed = true;
		requests.cancelAll([this](const std::string &name, int more, bool cancelled) {
			notice(*core, core->notAskedToSave(name, more, cancelled));
		});
		questions.clear(); // refused as they go, while there is still COM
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
	// Our window class, there while there are views: Windows doesn't remove a DLL's classes with it, and the next one
	// at the same address would get a class whose procedure is gone. Each copy of this code has a name of its own.
	class WindowClass {
	public:
		WindowClass() {
			if (views()++) return;
			for (int i = 0; i < 100; ++i) { // more than one only if somebody else took the name
				swprintf(name(), kLength, L"WclapPageView_%p_%d", static_cast<const void *>(module()), i);
				WNDCLASSEXW c{};
				c.cbSize = sizeof(c);
				if (GetClassInfoExW(module(), name(), &c)) {
					if (c.lpfnWndProc == procedure) return; // ours, left over
					continue;
				}
				c = {};
				c.cbSize = sizeof(c);
				c.lpfnWndProc = procedure;
				c.hInstance = module();
				c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
				c.lpszClassName = name();
				if (RegisterClassExW(&c)) return;
			}
		}
		~WindowClass() {
			if (!--views()) UnregisterClassW(name(), module());
		}
		WindowClass(const WindowClass &) = delete;
		static wchar_t *name() {
			static wchar_t text[kLength] = L"";
			return text;
		}

	private:
		static constexpr size_t kLength = 64;
		static int &views() { // main thread only
			static int count = 0;
			return count;
		}
	};
	const WindowClass windowClass; // goes after the window

	const std::shared_ptr<PageCore> core;
	const PageDialogs &dialogs;
	const bool comReady;
	PageRequests requests;
	PageVisit visit;
	using Ask = PageRequests::Ask;
	using Answer = std::optional<std::string>;
	std::deque<std::function<void()>> questions; // for the user, each asked from a message of its own
	std::set<int> hostKeys;                      // pressed ones the host got
	HWND window = nullptr;
	int width = 400, height = 300;
	bool visible = true, listening = false, missing = false;
	double zoom = 1;
	Com<ICoreWebView2Environment> environment;
	Com<ICoreWebView2Controller> controller;
	Com<ICoreWebView2> web;
	ULONGLONG lastCrash = 0;
	DWORD lastInput = 0;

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
			case WM_TIMER:
				if (w != kRefused) break;
				KillTimer(self->window, kRefused);
				self->tellRefused();
				return 0;
			case kAskUser:
				if (!self->questions.empty()) {
					const auto question = std::move(self->questions.front());
					self->questions.pop_front();
					question();
				}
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
		settings->put_AreDefaultScriptDialogsEnabled(FALSE); // ours have limits
		Com<ICoreWebView2Settings3> more;
		if (SUCCEEDED(settings->QueryInterface(IID_ICoreWebView2Settings3, reinterpret_cast<void **>(more.out()))))
			more->put_AreBrowserAcceleratorKeysEnabled(FALSE); // F5, Ctrl+P

		listen();
		const auto script = PageCore::script(PageCore::webView2Transport);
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

	void load() {
		visit.open();
		web->Navigate(wide(core->startUrl).c_str());
	}

	// What is sent while the page's process ends, before ProcessFailed says so, is lost: WebView2 doesn't tell what
	// arrived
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
			        if (!core->isOwnMessage(take(source), visit) || FAILED(event->TryGetWebMessageAsString(&message)))
				        return;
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
			        if (core->isOwnExactPage(url)) {
				        UINT64 number = 0;
				        event->get_NavigationId(&number);
				        return visit.starts(number, url);
			        }
			        event->put_Cancel(TRUE);
			        BOOL clicked = FALSE;
			        event->get_IsUserInitiated(&clicked);
			        if (clicked) openLink(url);
		        })
		        .get(),
		    &token);
		// A new document, before any script in it, and nothing else: not a download, not a jump inside the page
		web->add_ContentLoading(
		    handler<ICoreWebView2ContentLoadingEventHandler>(IID_ICoreWebView2ContentLoadingEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2ContentLoadingEventArgs *event) {
			        UINT64 number = 0;
			        event->get_NavigationId(&number);
			        visit.loads(number);
			        listening = false; // until it says so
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
			        // only for the page itself, where the runtime tells whose window.open it was
			        Com<ICoreWebView2NewWindowRequestedEventArgs3> more;
			        Com<ICoreWebView2FrameInfo> frame;
			        if (SUCCEEDED(event->QueryInterface(
			                IID_ICoreWebView2NewWindowRequestedEventArgs3, reinterpret_cast<void **>(more.out()))) &&
			            SUCCEEDED(more->get_OriginalSourceFrameInfo(frame.out())) && frame) {
				        LPWSTR source = nullptr;
				        frame->get_Source(&source);
				        if (!core->isOwnMessage(take(source), visit)) return;
			        }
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
			        listening = false;
			        const auto now = GetTickCount64();
			        if (!lastCrash || now - lastCrash > 10000) load(); // not again and again
			        lastCrash = now;
		        })
		        .get(),
		    &token);

		web->add_ScriptDialogOpening(
		    handler<ICoreWebView2ScriptDialogOpeningEventHandler>(IID_ICoreWebView2ScriptDialogOpeningEventHandler,
		        [this](ICoreWebView2 *, ICoreWebView2ScriptDialogOpeningEventArgs *event) { askMessage(event); })
		        .get(),
		    &token);

		Com<ICoreWebView2_4> downloads;
		if (SUCCEEDED(web->QueryInterface(IID_ICoreWebView2_4, reinterpret_cast<void **>(downloads.out()))))
			downloads->add_DownloadStarting(
			    handler<ICoreWebView2DownloadStartingEventHandler>(IID_ICoreWebView2DownloadStartingEventHandler,
			        [this](ICoreWebView2 *, ICoreWebView2DownloadStartingEventArgs *event) {
				        event->put_Handled(TRUE); // without the browser's own window for it
				        askWhereToSave(event);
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

	// Whether the user did something in our window: the script in the page says so, but Windows has to agree. Each
	// input counts once, and also if we hear of it late, from a host that was busy.
	bool isUserHere() {
		LASTINPUTINFO last{sizeof(last), 0};
		if (GetForegroundWindow() != GetAncestor(window, GA_ROOT) || !GetLastInputInfo(&last)) return false;
		if (last.dwTime == lastInput || GetTickCount() - last.dwTime > 30000) return false;
		lastInput = last.dwTime;
		return true;
	}

	void openLink(const std::string &url) {
		if (!PageCore::isExternal(url) || !requests.allows(Ask::link)) return;
		if (const auto open = dialogs.openLink) open(url); // a copy: it may close us
		else ShellExecuteW(nullptr, L"open", wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	// --- requests to the user. The dialog for file inputs is WebView2's own and can't be replaced; Chromium has a
	// limit of its own for it (a user's gesture, one at a time) ---

	// WebView2's events must return before a dialog can run
	void later(std::function<void()> question) {
		questions.push_back(std::move(question));
		PostMessageW(window, kAskUser, 0, 0);
	}

	void askWhereToSave(ICoreWebView2DownloadStartingEventArgs *event) {
		const Com<ICoreWebView2DownloadStartingEventArgs> download{event};
		Com<ICoreWebView2Deferral> deferral;
		event->GetDeferral(deferral.out());
		LPWSTR proposed = nullptr;
		event->get_ResultFilePath(&proposed);
		const auto name = core->takeDownloadName("", take(proposed)); // the browser's folder goes
		const std::function<void(std::filesystem::path)> answer = [download, deferral](std::filesystem::path file) {
			if (file.empty()) download->put_Cancel(TRUE);
			else download->put_ResultFilePath(file.c_str());
			deferral->Complete();
		};
		if (requests.save(name, [=, this] { showSaveDialog(name, answer); }, [=] { answer({}); })) return;
		answer({});
		requests.refuse(name);
		waitForRefused(); // there may be more
	}
	void waitForRefused() {
		if (requests.waitsRefused()) SetTimer(window, kRefused, PageDownloads::again, nullptr);
	}
	void tellRefused() {
		waitForRefused(); // for those after these, or if it is too early
		if (!requests.hasRefused()) return;
		requests.tellRefused([this](const std::string &name, int more, bool cancelled) {
			showMessage(PageDialogs::Kind::alert, core->notAskedToSave(name, more, cancelled), "",
			    requests.add<Answer>(Ask::alert, [](Answer) {}));
			return true;
		});
	}
	void showSaveDialog(const std::string &name, std::function<void(std::filesystem::path)> answer) {
		later([this, name, finish = requests.add(Ask::save, std::move(answer))] {
			if (const auto save = dialogs.saveFile) return save(name, finish); // a copy: it may close us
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
		});
	}

	void askMessage(ICoreWebView2ScriptDialogOpeningEventArgs *event) {
		COREWEBVIEW2_SCRIPT_DIALOG_KIND type{};
		event->get_Kind(&type);
		if (type == COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD) { // a page can't keep the user
			event->Accept();
			return;
		}
		LPWSTR source = nullptr, text = nullptr, initial = nullptr;
		event->get_Uri(&source);
		if (!core->isOwnMessage(take(source), visit) || !requests.allows(Ask::message)) return; // as if cancelled
		const auto kind = type == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT     ? PageDialogs::Kind::alert
		                  : type == COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM ? PageDialogs::Kind::confirm
		                                                                    : PageDialogs::Kind::prompt;
		event->get_Message(&text);
		event->get_DefaultText(&initial);
		const Com<ICoreWebView2ScriptDialogOpeningEventArgs> dialog{event};
		Com<ICoreWebView2Deferral> deferral;
		event->GetDeferral(deferral.out());
		const auto question = take(text), proposal = take(initial);
		const auto finish = requests.add<Answer>(
		    kind == PageDialogs::Kind::alert ? Ask::alert : Ask::message, [dialog, deferral](Answer answer) {
			    if (answer) {
				    dialog->put_ResultText(wide(*answer).c_str());
				    dialog->Accept();
			    }
			    deferral->Complete();
		    });
		showMessage(kind, question, proposal, finish);
	}
	void showMessage(PageDialogs::Kind kind, const std::string &question, const std::string &proposal,
	    std::function<void(Answer)> finish) {
		later([=, this] {
			if (const auto show = dialogs.message) return show(kind, question, proposal, finish); // a copy, as above
			// Runs messages, as above
			HWND parent = GetAncestor(window, GA_ROOT);
			const auto &options = core->options;
			const auto title = wide(options.pluginName.empty() ? options.pluginId : options.pluginName);
			const auto text = pageDialogText(question);
			if (kind == PageDialogs::Kind::prompt) return finish(prompt(parent, title, text, proposal));
			const UINT buttons = kind == PageDialogs::Kind::alert ? MB_OK : MB_OKCANCEL;
			const bool ok = MessageBoxW(parent, wide(text).c_str(), title.c_str(), buttons) == IDOK;
			finish(ok ? Answer{""} : Answer{});
		});
	}

	// When the view is gone. The message box runs on a thread of its own, so the host needn't wait for it, and belongs
	// to no window, so it keeps none from being used. The host may unload us meanwhile: our code stays until the box is
	// closed. If the host's program ends first, the box goes with it.
	static void notice(const PageCore &page, const std::string &text) {
		if (page.notice(text)) return;
		struct Box {
			std::wstring title, text;
			HMODULE self = nullptr;
		};
		const auto &options = page.options;
		auto box = std::make_unique<Box>();
		box->title = wide(options.pluginName.empty() ? options.pluginId : options.pluginName);
		box->text = wide(text);
		if (!GetModuleHandleExW(
		        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&__ImageBase), &box->self))
			return;
		const auto show = [](void *given) -> DWORD {
			HMODULE self = nullptr;
			{ // all of it goes before the module may
				const std::unique_ptr<Box> own{static_cast<Box *>(given)};
				self = own->self;
				MessageBoxW(nullptr, own->text.c_str(), own->title.c_str(), MB_OK | MB_ICONWARNING);
			}
			FreeLibraryAndExitThread(self, 0);
		};
		const HANDLE thread =
		    CreateThread(nullptr, 0, static_cast<LPTHREAD_START_ROUTINE>(show), box.get(), 0, nullptr);
		if (!thread) {
			FreeLibrary(box->self);
			return;
		}
		box.release(); // the thread's
		CloseHandle(thread);
	}

	// Windows has no dialog with a text field: a template for one, in the layout DialogBoxIndirectParam documents
	static Answer prompt(
	    HWND parent, const std::wstring &title, const std::string &question, const std::string &proposal) {
		std::vector<WORD> data;
		const auto text = [&](std::wstring_view t) {
			data.insert(data.end(), t.begin(), t.end());
			data.push_back(0);
		};
		const auto put = [&](const auto &value) {
			const auto *words = reinterpret_cast<const WORD *>(&value);
			data.insert(data.end(), words, words + sizeof(value) / sizeof(WORD));
		};
		const auto item = [&](DWORD style, short x, short y, short w, short h, WORD id, WORD type) {
			if (data.size() % 2) data.push_back(0); // DWORD aligned
			put(DLGITEMTEMPLATE{style | WS_CHILD | WS_VISIBLE, 0, x, y, w, h, id});
			data.insert(data.end(), {0xffff, type});
		};
		constexpr WORD button = 0x0080, edit = 0x0081, label = 0x0082, field = 100, words = 101;
		put(DLGTEMPLATE{
		    DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 4, 0, 0, 220, 82});
		data.insert(data.end(), {0, 0}); // no menu, the usual class
		text(title);
		data.push_back(9);
		text(L"Segoe UI");
		item(SS_LEFT | SS_NOPREFIX, 8, 8, 204, 28, words, label);
		text(L"");
		data.push_back(0);
		item(ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 8, 40, 204, 13, field, edit);
		text(L"");
		data.push_back(0);
		item(BS_DEFPUSHBUTTON | WS_TABSTOP, 106, 61, 50, 14, IDOK, button);
		text(L"OK");
		data.push_back(0);
		item(BS_PUSHBUTTON | WS_TABSTOP, 162, 61, 50, 14, IDCANCEL, button);
		text(L"Cancel");
		data.push_back(0);

		struct Texts {
			std::wstring question, typed;
		} texts{wide(question), wide(proposal)};
		const auto run = [](HWND dialog, UINT message, WPARAM w, LPARAM l) -> INT_PTR {
			if (message == WM_INITDIALOG) {
				const auto &given = *reinterpret_cast<const Texts *>(l);
				SetWindowLongPtrW(dialog, DWLP_USER, l);
				SetDlgItemTextW(dialog, words, given.question.c_str());
				SetDlgItemTextW(dialog, field, given.typed.c_str());
				return TRUE;
			}
			if (message != WM_COMMAND || (LOWORD(w) != IDOK && LOWORD(w) != IDCANCEL)) return FALSE;
			auto &typed = reinterpret_cast<Texts *>(GetWindowLongPtrW(dialog, DWLP_USER))->typed;
			typed.resize(size_t(GetWindowTextLengthW(GetDlgItem(dialog, field))) + 1);
			typed.resize(GetDlgItemTextW(dialog, field, typed.data(), int(typed.size())));
			EndDialog(dialog, LOWORD(w));
			return TRUE;
		};
		const auto result = DialogBoxIndirectParamW(module(), reinterpret_cast<const DLGTEMPLATE *>(data.data()),
		    parent, run, reinterpret_cast<LPARAM>(&texts));
		return result == IDOK ? Answer{narrow(texts.typed)} : Answer{};
	}

	// --- keys ---

	// WebView2 keeps the keys it gets, and tells our code only of some. So the script in the page reports those that
	// aren't used, and Windows has to confirm them: a key counts as pressed if it is down right now, in our window, and
	// as released if the host got the press and it is up.
	void unusedKey(bool down, int key, int modifiers) {
		if (key <= 0 || key > 0xfe) return;
		const bool isDown = GetAsyncKeyState(key) & 0x8000;
		if (down) {
			if (!isDown || GetForegroundWindow() != GetAncestor(window, GA_ROOT)) return;
			hostKeys.insert(key);
		} else if (isDown || !hostKeys.erase(key)) return;
		toHost(down, key, modifiers);
	}

	// To the first window around us that isn't of this module (a plugin that hosts plugins has windows in between), as
	// if it had been pressed there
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

#include "harness.h"

#include <windows.h>

#include <WebView2.h>

#include <chrono>
#include <functional>

namespace harness {

static int hostKeys = 0;
static ICoreWebView2 *web(PageView &view) { return static_cast<ICoreWebView2 *>(view.engine()); }

static std::wstring wide(const std::string &text) {
	std::wstring result(size_t(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0)), 0);
	MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), int(result.size()));
	return result;
}

static std::string narrow(LPCWSTR text) {
	if (!text) return "none";
	std::string result(size_t(WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr)), 0);
	WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), int(result.size()), nullptr, nullptr);
	result.pop_back(); // the zero
	return result.substr(0, 4000);
}

static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
	if (message == WM_KEYDOWN || message == WM_KEYUP) ++hostKeys;
	return DefWindowProcW(window, message, w, l);
}

// A host's windows are of another module than the view's, which looks for the first that is
static HINSTANCE hostModule() { return GetModuleHandleW(L"kernel32.dll"); }

bool start() {
	WNDCLASSEXW c{};
	c.cbSize = sizeof(c);
	c.lpfnWndProc = procedure;
	c.hInstance = hostModule();
	c.lpszClassName = L"WebviewTestHost";
	return RegisterClassExW(&c) != 0;
}
void *openParent(int width, int height) { // never shown
	return CreateWindowExW(
	    0, L"WebviewTestHost", L"", WS_POPUP, 0, 0, width, height, nullptr, nullptr, hostModule(), nullptr);
}
void closeParent(void *parent) { DestroyWindow(static_cast<HWND>(parent)); }
void pump(int milliseconds) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
	do {
		MSG message;
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		Sleep(1);
	} while (std::chrono::steady_clock::now() < end);
}
void input(PageView &) {}
bool canInput() { return false; } // Windows' own list of what was pressed can't be made up
bool finishesWithoutView() { return false; }
bool noticesWithoutWindow() { return false; }
// Not without being asked, as with the keys below
bool canShowBoxes() { return GetEnvironmentVariableW(L"WEBVIEW_TEST_REAL_KEYS", nullptr, 0) > 0; }
std::string closeBox(const std::string &title) {
	for (int i = 0; i < 100; ++i, pump(50)) {
		const HWND box = FindWindowW(L"#32770", wide(title).c_str());
		DWORD process = 0;
		if (!box || !GetWindowThreadProcessId(box, &process) || process != GetCurrentProcessId()) continue;
		std::string text;
		const auto add = [](HWND child, LPARAM all) -> BOOL {
			wchar_t name[16] = {}, words[1024] = {};
			GetClassNameW(child, name, 16);
			if (lstrcmpiW(name, L"Static") == 0 &&
			    SendMessageW(child, WM_GETTEXT, 1024, reinterpret_cast<LPARAM>(words)))
				*reinterpret_cast<std::string *>(all) += narrow(words);
			return TRUE;
		};
		EnumChildWindows(box, add, reinterpret_cast<LPARAM>(&text));
		PostMessageW(box, WM_CLOSE, 0, 0);
		for (int j = 0; j < 40 && IsWindow(box); ++j) pump(50);
		return IsWindow(box) ? "still open: " + text : text;
	}
	return "none";
}
bool holdKey(PageView &) { return false; }
bool kill(PageView &) { return false; }
bool tellsFrames() { return true; }
bool hasClipboardToItself() { return false; }
int quarantined(const std::string &) { return -1; }
void run(PageView &view, const std::string &js) { // the debugger's protocol can do it as the user
	std::string text;
	for (const char c : js) {
		if (c == '"' || c == '\\') text += '\\';
		text += c == '\n' || c == '\t' ? ' ' : c;
	}
	web(view)->CallDevToolsProtocolMethod(
	    L"Runtime.evaluate", wide("{\"userGesture\":true,\"expression\":\"" + text + "\"}").c_str(), nullptr);
}

static HWND windowOf(PageView &view, HWND parent) {
	struct Search {
		HWND parent, found = nullptr;
	} search{parent};
	(void)view; // one page per parent in the tests that ask
	const auto look = [](HWND window, LPARAM data) -> BOOL {
		wchar_t name[64] = {};
		GetClassNameW(window, name, 64);
		auto &s = *reinterpret_cast<Search *>(data);
		if (std::wstring{name}.rfind(L"WclapPageView_", 0) == 0) s.found = window;
		return !s.found;
	};
	if (parent) EnumChildWindows(parent, look, reinterpret_cast<LPARAM>(&search));
	else EnumThreadWindows(GetCurrentThreadId(), look, reinterpret_cast<LPARAM>(&search)); // unparented ones
	return search.found;
}
static HWND lastParent = nullptr;
bool hasParent(PageView &view, void *parent) {
	if (parent) lastParent = static_cast<HWND>(parent);
	return windowOf(view, static_cast<HWND>(parent)) != nullptr;
}
Size sizeOf(PageView &view) {
	RECT area{};
	GetClientRect(windowOf(view, lastParent), &area);
	return {int(area.right), int(area.bottom)};
}
bool isVisible(PageView &view) { return GetWindowLongPtrW(windowOf(view, lastParent), GWL_STYLE) & WS_VISIBLE; }
bool isolates() { return true; }

bool pressInPage(PageView &view, void *, char key) {
	const int code = key == ' ' ? 32 : key - 'a' + 'A';
	for (const auto *type : {"keyDown", "keyUp"}) {
		const std::string text = std::string(type) == "keyDown" ? ",\"text\":\"" + std::string(1, key) + "\"" : "";
		web(view)->CallDevToolsProtocolMethod(L"Input.dispatchKeyEvent",
		    wide(std::string("{\"type\":\"") + type + "\",\"key\":\"" + key +
		         "\",\"windowsVirtualKeyCode\":" + std::to_string(code) + text + "}")
		        .c_str(),
		    nullptr);
		pump(300);
	}
	return true;
}

// The host gets only keys that Windows says are down, in a window in front: so these are real ones, in a window that
// can be seen. Not without being asked, the user may be typing.
static std::string noKeys;
std::string keyOrder() { return ""; }
std::string whyNoKeys() { return noKeys; }
static void press(int key, bool down) {
	INPUT input{};
	input.type = INPUT_KEYBOARD;
	input.ki.wVk = WORD(key);
	input.ki.wScan = WORD(MapVirtualKeyW(UINT(key), MAPVK_VK_TO_VSC));
	input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
	SendInput(1, &input, sizeof(input));
}
int unusedKeys(PageView &view, void *parent, char key) {
	const auto host = static_cast<HWND>(parent);
	if (!GetEnvironmentVariableW(L"WEBVIEW_TEST_REAL_KEYS", nullptr, 0)) {
		noKeys = "set WEBVIEW_TEST_REAL_KEYS to press real ones, in a window in front";
		return -1;
	}
	ShowWindow(host, SW_SHOW);
	if (GetForegroundWindow() != host && !SetForegroundWindow(host)) {
		press(VK_MENU, true); // Windows lets the program in front that had the last input
		SetForegroundWindow(host);
		press(VK_MENU, false);
	}
	pump(500);
	if (GetForegroundWindow() != host) {
		noKeys = "Windows doesn't let the test's window in front";
		return -1;
	}
	SetFocus(windowOf(view, host));
	pump(500);
	hostKeys = 0;
	const int code = key == ' ' ? VK_SPACE : key - 'a' + 'A';
	press(code, true);
	pump(20);
	const bool isDown = GetAsyncKeyState(code) & 0x8000;
	pump(480);
	press(code, false);
	pump(500);
	if (!isDown) {
		noKeys = "Windows doesn't take keys from a program here";
		return -1;
	}
	return hostKeys;
}

// Notes what WebView2 says of an event. Lives on the stack, as long as the function that needs it.
template <class Interface, class Event>
struct Listener final : Interface {
	std::string &seen;
	const std::function<std::string(Event *)> tell;
	Listener(std::string &all, std::function<std::string(Event *)> f) : seen(all), tell(std::move(f)) {}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object) override {
		*object = this;
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
	ULONG STDMETHODCALLTYPE Release() override { return 1; }
	HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2 *, Event *event) override {
		seen += tell(event) + "; ";
		return S_OK;
	}
};
static std::string taken(LPWSTR text) {
	const auto copy = "[" + narrow(text) + "]";
	CoTaskMemFree(text);
	return copy;
}
// Loads the page again meanwhile
std::string whyNoMessage(PageView &view) {
	auto *engine = web(view);
	if (!engine) return "WebView2 hasn't started";
	std::string seen;
	Listener<ICoreWebView2NavigationStartingEventHandler, ICoreWebView2NavigationStartingEventArgs> starting(
	    seen, [](auto *event) {
		    LPWSTR uri = nullptr;
		    UINT64 number = 0;
		    BOOL cancelled = FALSE;
		    event->get_Uri(&uri);
		    event->get_NavigationId(&number);
		    event->get_Cancel(&cancelled);
		    return "starting " + std::to_string(number) + " " + taken(uri) + (cancelled ? " cancelled" : "");
	    });
	Listener<ICoreWebView2ContentLoadingEventHandler, ICoreWebView2ContentLoadingEventArgs> loading(
	    seen, [](auto *event) {
		    UINT64 number = 0;
		    BOOL isError = FALSE;
		    event->get_NavigationId(&number);
		    event->get_IsErrorPage(&isError);
		    return "loading " + std::to_string(number) + (isError ? " error page" : "");
	    });
	Listener<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2WebMessageReceivedEventArgs> message(
	    seen, [](auto *event) {
		    LPWSTR source = nullptr, text = nullptr;
		    event->get_Source(&source);
		    event->TryGetWebMessageAsString(&text);
		    const auto from = taken(source);
		    return "message from " + from + " " + taken(text);
	    });
	EventRegistrationToken tokens[3]{};
	engine->add_NavigationStarting(&starting, &tokens[0]);
	engine->add_ContentLoading(&loading, &tokens[1]);
	engine->add_WebMessageReceived(&message, &tokens[2]);
	engine->Reload();
	pump(3000);
	engine->remove_NavigationStarting(tokens[0]);
	engine->remove_ContentLoading(tokens[1]);
	engine->remove_WebMessageReceived(tokens[2]);
	LPWSTR source = nullptr;
	engine->get_Source(&source);
	return "at " + taken(source) + ": " + seen;
}
int transparent(PageView &) { return -1; }
int grantsPointerLock(PageView &) { return -1; }
int copies(const std::string &, void *) { return -1; }

} // namespace harness

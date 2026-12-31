#include "harness.h"

#include <windows.h>

#include <WebView2.h>

#include <chrono>

namespace harness {

static int hostKeys = 0;
static ICoreWebView2 *web(PageView &view) { return static_cast<ICoreWebView2 *>(view.engine()); }

static std::wstring wide(const std::string &text) {
	std::wstring result(size_t(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0)), 0);
	MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), int(result.size()));
	return result;
}

static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
	if (message == WM_KEYDOWN || message == WM_KEYUP) ++hostKeys;
	return DefWindowProcW(window, message, w, l);
}

bool start() {
	WNDCLASSEXW c{};
	c.cbSize = sizeof(c);
	c.lpfnWndProc = procedure;
	c.hInstance = GetModuleHandleW(nullptr);
	c.lpszClassName = L"WebviewTestHost";
	return RegisterClassExW(&c) != 0;
}
void *openParent(int width, int height) { // never shown
	return CreateWindowExW(0, L"WebviewTestHost", L"", WS_POPUP, 0, 0, width, height, nullptr, nullptr,
	    GetModuleHandleW(nullptr), nullptr);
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

int unusedKeys(PageView &view, void *, char key) {
	hostKeys = 0;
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
	return hostKeys;
}
int transparent(PageView &) { return -1; }
int grantsPointerLock(PageView &) { return -1; }
int copies(const std::string &, void *) { return -1; }

} // namespace harness

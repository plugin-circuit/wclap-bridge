// Paths that aren't plain ASCII, all the way from the API to the file system: the bridge plugin's scan, opening a WCLAP,
// the directories it gets, and Wasmtime's compile cache. On Windows no code page has all of these characters.

#include "bundle-file.h"
#include "find-wclaps.h"
#include "plugin-lookup.h"
#include "wclap-bridge.h"

#include <clap/clap.h>
#include <clap/ext/draft/webview.h>
#include <wasm.h>
#include <wasmtime.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static int failures = 0;
static void check(bool ok, const std::string &what) {
	std::cout << (ok ? "ok      " : "FAILED  ") << what << std::endl;
	if (!ok) ++failures;
}

using wclap_bridge::utf8;
static std::string read(const fs::path &file) {
	std::ifstream in{file, std::ios::binary};
	return in ? std::string{std::istreambuf_iterator<char>{in}, {}} : "(no file)";
}
static void write(const fs::path &file, const std::string &text) {
	std::ofstream{file, std::ios::binary} << text;
}

#define UMLAUTS "J\xc3\xb6rg Gr\xc3\xb6\xc3\x9f" "e"
#define JAPANESE "\xe6\x97\xa5\xe6\x9c\xac"
static const std::string name = UMLAUTS " " JAPANESE; // 20 bytes

// Its `init()` copies the file above from its bundle to /presets/, /cache/ and /var/ (the bridge's order: 3 to 6)
static const char *const wat = R"((module
	(import "wasi_snapshot_preview1" "path_open"
		(func $open (param i32 i32 i32 i32 i32 i64 i64 i32 i32) (result i32)))
	(import "wasi_snapshot_preview1" "fd_read" (func $read (param i32 i32 i32 i32) (result i32)))
	(import "wasi_snapshot_preview1" "fd_write" (func $write (param i32 i32 i32 i32) (result i32)))
	(import "wasi_snapshot_preview1" "fd_close" (func $close (param i32) (result i32)))
	(memory (export "memory") 2)
	(global (export "clap_entry") i32 (i32.const 16))
	(data (i32.const 16) "\01\00\00\00\02\00\00\00\00\00\00\00\01\00\00\00\02\00\00\00\03\00\00\00")
	(data (i32.const 64) "\80\00\00\00\06\00\00\00") ;; where the text is, and its length
	(data (i32.const 128) "unread")
	(data (i32.const 256) "J\c3\b6rg Gr\c3\b6\c3\9fe \e6\97\a5\e6\9c\ac")
	(table (export "__indirect_function_table") 4 funcref)
	(elem (i32.const 1) $init $deinit $factory)
	(global $heap (mut i32) (i32.const 4096))
	(func (export "malloc") (param $size i32) (result i32)
		(global.get $heap)
		(global.set $heap (i32.and (i32.add (i32.add (global.get $heap) (local.get $size)) (i32.const 15)) (i32.const -16))))
	(func $copy (param $folder i32)
		(if (i32.eqz (call $open (local.get $folder) (i32.const 0) (i32.const 256) (i32.const 20) (i32.const 9)
				(i64.const 64) (i64.const 0) (i32.const 0) (i32.const 80)))
			(then
				(drop (call $write (i32.load (i32.const 80)) (i32.const 64) (i32.const 1) (i32.const 84)))
				(drop (call $close (i32.load (i32.const 80)))))))
	(func $init (param i32) (result i32)
		(if (i32.eqz (call $open (i32.const 3) (i32.const 0) (i32.const 256) (i32.const 20) (i32.const 0)
				(i64.const 2) (i64.const 0) (i32.const 0) (i32.const 80)))
			(then
				(drop (call $read (i32.load (i32.const 80)) (i32.const 64) (i32.const 1) (i32.const 84)))
				(drop (call $close (i32.load (i32.const 80))))))
		(call $copy (i32.const 4)) (call $copy (i32.const 5)) (call $copy (i32.const 6))
		(i32.const 1))
	(func $deinit)
	(func $factory (param i32) (result i32) (i32.const 0))
))";

// A threaded WCLAP. Its plugin's on_main_thread() starts a thread, sends two messages, and the second one says how the
// thread and the first one went.
static const char *const threadsWat = R"((module
	(import "env" "memory" (memory 16 32 shared))
	(import "wasi" "thread-spawn" (func $spawn (param i32) (result i32)))
	(export "memory" (memory 0))
	(global (export "clap_entry") i32 (i32.const 16))
	(data (i32.const 16) "\01\00\00\00\02\00\00\00\00\00\00\00\01\00\00\00\02\00\00\00\03\00\00\00")
	(data (i32.const 64) "\04\00\00\00\05\00\00\00\06\00\00\00") ;; factory
	(data (i32.const 128) "\01\00\00\00\02\00\00\00\00\00\00\00\00\01\00\00\00\01\00\00") ;; descriptor: version, ID, name
	(data (i32.const 172) "\f0\01\00\00") ;; its features: an empty list
	(data (i32.const 256) "threads")
	(data (i32.const 288) "clap.webview/3")
	(data (i32.const 320) "\80\00\00\00\00\00\00\00\07\00\00\00\08\00\00\00") ;; plugin: descriptor, data, init, destroy
	(data (i32.const 360) "\09\00\00\00\0a\00\00\00") ;; get_extension, on_main_thread
	(table (export "__indirect_function_table") 11 funcref)
	(elem (i32.const 1) $init $deinit $factory $count $descriptor $create $start $destroy $extension $main)
	(type $get (func (param i32 i32) (result i32)))
	(type $send (func (param i32 i32 i32) (result i32)))
	(global $heap (mut i32) (i32.const 4096))
	(func (export "malloc") (param $size i32) (result i32)
		(global.get $heap)
		(global.set $heap (i32.and (i32.add (i32.add (global.get $heap) (local.get $size)) (i32.const 15)) (i32.const -16))))
	(func (export "wasi_thread_start") (param i32 i32))
	(func $init (param i32) (result i32) (i32.const 1))
	(func $deinit)
	(func $factory (param i32) (result i32) (i32.const 64))
	(func $count (param i32) (result i32) (i32.const 1))
	(func $descriptor (param i32 i32) (result i32) (i32.const 128))
	(func $create (param i32 i32 i32) (result i32)
		(i32.store (i32.const 480) (local.get 1))
		(i32.const 320))
	(func $start (param i32) (result i32) (i32.const 1))
	(func $destroy (param i32))
	(func $extension (param i32 i32) (result i32) (i32.const 0))
	(func $main (param i32) (local $host i32) (local $send i32)
		(local.set $host (i32.load (i32.const 480)))
		(local.set $send (i32.load (call_indirect (type $get)
			(local.get $host) (i32.const 288) (i32.load offset=32 (local.get $host)))))
		(i32.store (i32.const 512) (call $spawn (i32.const 0)))
		(i32.store (i32.const 516) (call_indirect (type $send)
			(local.get $host) (i32.const 0) (i32.const -1) (local.get $send)))
		(drop (call_indirect (type $send) (local.get $host) (i32.const 512) (i32.const 8) (local.get $send))))
))";

// Counts this thread's allocations down
static thread_local int allocationsLeft = -1;
void *operator new(std::size_t size) {
	const bool fails = allocationsLeft >= 0 && allocationsLeft-- == 0;
	auto *made = fails ? nullptr : std::malloc(size ? size : 1);
	if (!made) throw std::bad_alloc();
	return made;
}
void operator delete(void *made) noexcept { std::free(made); }
void operator delete(void *made, std::size_t) noexcept { std::free(made); }

static void writeModule(const fs::path &file, const char *text) {
	wasm_byte_vec_t wasm;
	if (auto *error = wasmtime_wat2wasm(text, std::strlen(text), &wasm)) {
		wasm_name_t message;
		wasmtime_error_message(error, &message);
		return check(false, "test module: " + std::string{message.data, message.size});
	}
	write(file, {wasm.data, wasm.size});
	wasm_byte_vec_delete(&wasm);
}

// Plugins, their threads and messages under different conditions
static void testConditions(const fs::path &bundle) {
	fs::create_directories(bundle);
	writeModule(bundle / "module.wasm", threadsWat);

	static std::vector<int32_t> message;
	static const clap_host_webview webview{[](const clap_host *, const void *data, uint32_t size) {
		message.resize(size / 4);
		std::memcpy(message.data(), data, message.size() * 4);
		return true;
	}};
	const clap_host host{CLAP_VERSION, nullptr, "test", "", "", "",
		[](const clap_host *, const char *id) -> const void * { return std::strcmp(id, CLAP_EXT_WEBVIEW) ? nullptr : &webview; },
		[](const clap_host *) {}, [](const clap_host *) {}, [](const clap_host *) {}};

	int notCreated = 0, notStarted = 0, started = 0, sent = 0;
	bool isDone = false;
	for (int inCreate = 1; inCreate >= 0; --inCreate) {
		isDone = false;
		for (int n = 0; n < 3000 && !isDone; ++n) {
			auto *wclap = wclap_open(utf8(bundle).c_str());
			auto *factory = wclap ? static_cast<const clap_plugin_factory *>(wclap_get_factory(wclap, CLAP_PLUGIN_FACTORY_ID)) : nullptr;
			if (!factory || factory->get_plugin_count(factory) != 1) {
				char error[256] = "";
				if (wclap) wclap_get_error(wclap, error, sizeof(error));
				check(false, std::string{"the threaded test module opens: "} + error);
				return;
			}
			const auto *id = factory->get_plugin_descriptor(factory, 0)->id;
			allocationsLeft = inCreate ? n : -1;
			auto *plugin = factory->create_plugin(factory, &host, id);
			if (inCreate) isDone = allocationsLeft >= 0;
			allocationsLeft = -1;
			if (!plugin) ++notCreated;
			else {
				if (plugin->init(plugin) && !inCreate) {
					message.assign(2, 0);
					message.clear();
					allocationsLeft = n;
					plugin->on_main_thread(plugin);
					isDone = allocationsLeft >= 0;
					allocationsLeft = -1;
					if (message.size() == 2) {
						++(message[0] < 0 ? notStarted : started);
						sent += message[1];
					}
				}
				plugin->destroy(plugin);
			}
			wclap_close(wclap);
		}
		check(isDone, inCreate ? "plugin creation: every step" : "thread start: every step");
	}
	check(notCreated > 0, "plugin creation: both results (" + std::to_string(notCreated) + ")");
	check(notStarted > 0 && started > 0, "thread start: both results (" + std::to_string(notStarted) + ")");
	check(!sent, "messages: as many as expected");
}

static std::string changed(const char *text, const std::string &from, const std::string &to) {
	std::string result = text;
	const auto at = result.find(from);
	if (at == std::string::npos) check(false, "test module: no " + from);
	else result.replace(at, from.size(), to);
	return result;
}

// The texts of wclap_get_error()
static void testErrors(const fs::path &bundle) {
	fs::create_directories(bundle);
	const std::string init = "(func $init (param i32) (result i32) (i32.const 1))";
	const std::string entry = "\\00\\00\\00\\00\\01\\00\\00\\00\\02\\00\\00\\00\\03\\00\\00\\00";
	struct Case {
		const char *name;
		std::string module, error;
	};
	for (const auto &[name, module, error] : std::vector<Case>{
			{"error text 1", changed(threadsWat, init, "(func $init (param i32) (result i32) (i32.const 0))"), "init() returned false"},
			{"error text 2", changed(threadsWat, init, "(func $init (param i32) (result i32 i32 i32) (i32.const 1) (i32.const 1) (i32.const 1))"), "init() returned false"},
			{"error text 3", changed(threadsWat, init, "(func $init (param i64) (result i32) (i32.const 1))"), "init() returned false"},
			{"error text 4", changed(threadsWat, entry, "\\00\\00\\00\\00\\00\\00\\00\\00\\02\\00\\00\\00\\03\\00\\00\\00"), "init() returned false"},
			{"error text 5", changed(threadsWat, "(export \"memory\"", "(import \"env\" \"something\" (func))\n(export \"memory\""), "something"}}) {
		writeModule(bundle / "module.wasm", module.c_str());
		auto *wclap = wclap_open(utf8(bundle).c_str());
		if (!wclap) {
			check(false, std::string{name} + ": available");
			continue;
		}
		char text[1024] = "before";
		check(wclap_get_error(wclap, text + 3, 0) && !std::strcmp(text, "before"), std::string{name} + ": with and without room");
		check(wclap_get_error(wclap, text, sizeof(text)) && std::strstr(text, error.c_str()), std::string{name} + ": " + text);
		wclap_close(wclap);
	}
}

static const clap_host quietHost{CLAP_VERSION, nullptr, "test", "", "", "", [](const clap_host *, const char *) -> const void * { return nullptr; },
	[](const clap_host *) {}, [](const clap_host *) {}, [](const clap_host *) {}};
static const clap_plugin *firstPlugin(void *wclap) {
	auto *factory = wclap ? static_cast<const clap_plugin_factory *>(wclap_get_factory(wclap, CLAP_PLUGIN_FACTORY_ID)) : nullptr;
	if (!factory || factory->get_plugin_count(factory) != 1) return nullptr;
	return factory->create_plugin(factory, &quietHost, factory->get_plugin_descriptor(factory, 0)->id);
}

// Activation and processing
static void testProcess(const fs::path &bundle) {
	fs::create_directories(bundle);
	const std::string table = "11 funcref)", last = "$extension $main)", main = "(func $main (param i32)";
	const std::string rest = "(data (i32.const 336) \"\\0b\\00\\00\\00\\0c\\00\\00\\00\\0d\\00\\00\\00\\0c\\00\\00\\00\\0c\\00\\00\\00\\0e\\00\\00\\00\")\n"
		"(func $activate (param i32 f64 i32 i32) (result i32) (i32.const 1)) (func $nothing (param i32))\n"
		"(func $startProcessing (param i32) (result i32) (i32.const 1))\n";
	for (const bool fits : {true, false}) {
		auto module = changed(threadsWat, table, "15 funcref)");
		module = changed(module.c_str(), last, "$extension $main $activate $nothing $startProcessing $process)");
		module = changed(module.c_str(), main, rest + (fits ? "(func $process (param i32 i32) (result i32) (i32.const 3))\n"
			: "(func $process (param i32) (result i32) (i32.const 3))\n") + main);
		writeModule(bundle / "module.wasm", module.c_str());
		auto *wclap = wclap_open(utf8(bundle).c_str());
		auto *plugin = firstPlugin(wclap);
		const std::string name = fits ? "process 1: " : "process 2: ";
		if (!plugin || !plugin->init(plugin)) check(false, name + "the plugin starts");
		else {
			const bool isActive = plugin->activate(plugin, 48000, 1, 64);
			check(isActive == fits, name + "activation");
			if (isActive) {
				const bool didStart = plugin->start_processing(plugin);
				const clap_input_events in{nullptr, [](const clap_input_events *) { return uint32_t(0); },
					[](const clap_input_events *, uint32_t) -> const clap_event_header * { return nullptr; }};
				const clap_output_events out{nullptr, [](const clap_output_events *, const clap_event_header *) { return false; }};
				clap_process process{};
				process.frames_count = 64;
				process.in_events = &in;
				process.out_events = &out;
				check(didStart && plugin->process(plugin, &process) == 3, name + "it runs");
				plugin->reset(plugin);
				plugin->stop_processing(plugin);
				plugin->deactivate(plugin);
			}
		}
		if (plugin) plugin->destroy(plugin);
		if (wclap) wclap_close(wclap);
	}
}

// The error text of a thread
static void testThreadStart(const fs::path &bundle) {
	fs::create_directories(bundle);
	writeModule(bundle / "module.wasm", changed(threadsWat, "(export \"wasi_thread_start\") (param i32 i32)", "(export \"wasi_thread_start\") (param i64 f64)").c_str());
	auto *wclap = wclap_open(utf8(bundle).c_str());
	auto *plugin = firstPlugin(wclap);
	if (!plugin) return check(false, "threads: the plugin is created");
	plugin->init(plugin);
	plugin->on_main_thread(plugin);
	char text[256] = "";
	for (int i = 0; i < 500 && !wclap_get_error(wclap, text, sizeof(text)); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	check(std::strstr(text, "wasi_thread_start"), std::string{"thread text: "} + text);
	plugin->destroy(plugin);
	wclap_close(wclap);
}

static void lock(const fs::path &folder, bool isLocked) {
#ifdef _WIN32
	const auto rule = isLocked ? L"\" /deny *S-1-1-0:(RD)" : L"\" /remove:d *S-1-1-0"; // everyone
	_wsystem((L"icacls \"" + folder.wstring() + rule + L" > nul").c_str());
#else
	fs::permissions(folder, isLocked ? fs::perms::none : fs::perms::owner_all);
#endif
}

// A plugin with clap.params, clap.state and clap.webview
static void testValues(const fs::path &bundle) {
	fs::create_directories(bundle);
	auto module = changed(threadsWat, "11 funcref)", "21 funcref)");
	module = changed(module.c_str(), "$extension $main)",
		"$extension $main $count $info $value $text $parse $flush $save $load $uri $resource)");
	module = changed(module.c_str(), "(func $extension (param i32 i32) (result i32) (i32.const 0))", R"(
	(data (i32.const 600) "\0b\00\00\00\0c\00\00\00\0d\00\00\00\0e\00\00\00\0f\00\00\00\10\00\00\00")
	(data (i32.const 640) "\11\00\00\00\12\00\00\00")
	(data (i32.const 660) "\13\00\00\00\14\00\00\00\00\00\00\00")
	(data (i32.const 700) "file:///x\00")
	(type $write (func (param i32 i32 i64) (result i64)))
	(global $uris (mut i32) (i32.const 0))
	(func $extension (param i32 i32) (result i32) (local $letter i32)
		(local.set $letter (i32.load8_u offset=5 (local.get 1)))
		(if (i32.eq (local.get $letter) (i32.const 112)) (then (return (i32.const 600))))
		(if (i32.eq (local.get $letter) (i32.const 115)) (then (return (i32.const 640))))
		(if (i32.eq (local.get $letter) (i32.const 119)) (then (return (i32.const 660))))
		(i32.const 0))
	(func $info (param i32 i32 i32) (result i32)
		(memory.fill (i32.add (local.get 2) (i32.const 12)) (i32.const 120) (i32.const 1280)) (i32.const 1))
	(func $value (param i32 i32 i32) (result i32) (i32.const 0))
	(func $text (param i32 i32 f64 i32 i32) (result i32)
		(memory.fill (local.get 3) (i32.const 120) (local.get 4)) (i32.const 1))
	(func $parse (param i32 i32 i32 i32) (result i32) (i32.const 0))
	(func $flush (param i32 i32 i32))
	;; 4 bytes, and then two sizes that aren't there
	(func $save (param i32 i32) (result i32)
		(i32.store (i32.const 800) (i32.wrap_i64 (call_indirect (type $write)
			(local.get 1) (i32.const 700) (i64.const 4) (i32.load offset=4 (local.get 1)))))
		(i32.store (i32.const 804) (i32.wrap_i64 (call_indirect (type $write)
			(local.get 1) (i32.const 700) (i64.const 0x100000000) (i32.load offset=4 (local.get 1)))))
		(i32.store (i32.const 808) (i32.wrap_i64 (call_indirect (type $write)
			(local.get 1) (i32.const 700) (i64.const -1) (i32.load offset=4 (local.get 1)))))
		(drop (call_indirect (type $write)
			(local.get 1) (i32.const 800) (i64.const 12) (i32.load offset=4 (local.get 1))))
		(i32.const 1))
	(func $load (param i32 i32) (result i32) (i32.const 1))
	;; three lengths, one after the other
	(func $uri (param i32 i32 i32) (result i32)
		(memory.copy (local.get 1) (i32.const 700) (i32.const 10))
		(global.set $uris (i32.add (global.get $uris) (i32.const 1)))
		(if (i32.eq (global.get $uris) (i32.const 1)) (then (return (i32.const 10))))
		(if (i32.eq (global.get $uris) (i32.const 2)) (then (return (i32.const 3))))
		(i32.const 0x7fffffff))
	(func $resource (param i32 i32 i32 i32 i32) (result i32) (i32.const 0)))");
	writeModule(bundle / "module.wasm", module.c_str());
	auto *wclap = wclap_open(utf8(bundle).c_str());
	auto *plugin = firstPlugin(wclap);
	if (!plugin || !plugin->init(plugin)) return check(false, "values: the plugin starts");
	const auto *params = static_cast<const clap_plugin_params *>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
	const auto *state = static_cast<const clap_plugin_state *>(plugin->get_extension(plugin, CLAP_EXT_STATE));
	const auto *webview = static_cast<const clap_plugin_webview *>(plugin->get_extension(plugin, CLAP_EXT_WEBVIEW));
	const auto *gui = static_cast<const clap_plugin_gui *>(plugin->get_extension(plugin, CLAP_EXT_GUI));
	if (!params || !state || !webview || !gui) return check(false, "values: the extensions are there");

	const auto length = [](const char *text, size_t size) { return size_t(std::find(text, text + size, 0) - text); };
	static clap_param_info info;
	check(params->get_info(plugin, 0, &info) && length(info.name, CLAP_NAME_SIZE) == CLAP_NAME_SIZE - 1 &&
		length(info.module, CLAP_PATH_SIZE) == CLAP_PATH_SIZE - 1, "values: names");
	char text[9] = "--------";
	check(params->value_to_text(plugin, 0, 1, text, 8) && !std::strcmp(text, "xxxxxxx"), "values: text");
	text[0] = '-';
	check(params->value_to_text(plugin, 0, 1, text, 0) && text[0] == '-', "values: text without room");

	std::vector<unsigned char> saved;
	const clap_ostream stream{&saved, [](const clap_ostream *s, const void *data, uint64_t size) {
		auto *bytes = static_cast<const unsigned char *>(data);
		static_cast<std::vector<unsigned char> *>(s->ctx)->insert(static_cast<std::vector<unsigned char> *>(s->ctx)->end(), bytes, bytes + size);
		return int64_t(size);
	}};
	check(state->save(plugin, &stream) && saved.size() == 16, "values: state (" + std::to_string(saved.size()) + ")");
	int32_t sizes[3] = {};
	if (saved.size() == 16) std::memcpy(sizes, saved.data() + 4, 12);
	check(sizes[0] == 4 && sizes[1] == -1 && sizes[2] == -1, "values: sizes");

	char uri[64] = "";
	check(webview->get_uri(plugin, uri, sizeof(uri)) == 3 && !std::strcmp(uri, "/x"), std::string{"values: address "} + uri);
	check(webview->get_uri(plugin, uri, sizeof(uri)) > 0 && length(uri, sizeof(uri)) < sizeof(uri), "values: another");
	const char *api = nullptr;
	bool isFloating = false;
	check(gui->get_preferred_api(plugin, &api, &isFloating) && !gui->create(plugin, api, false), "values: start page");
	plugin->destroy(plugin);
	wclap_close(wclap);
}

// A plugin whose thread talks to the host for a while
static void testDestroy(const fs::path &bundle) {
	fs::create_directories(bundle);
	auto module = changed(threadsWat, "(func (export \"wasi_thread_start\") (param i32 i32))", R"(
	(type $ask (func (param i32)))
	(func (export "wasi_thread_start") (param i32 i32) (local $i i32) (local $host i32)
		(local.set $host (i32.load (i32.const 480)))
		(loop $again
			(call_indirect (type $ask) (local.get $host) (i32.load offset=44 (local.get $host)))
			(local.set $i (i32.add (local.get $i) (i32.const 1)))
			(br_if $again (i32.lt_u (local.get $i) (i32.const 3000))))))");
	writeModule(bundle / "module.wasm", module.c_str());
	static std::atomic<int> calls, inside;
	const clap_host host{CLAP_VERSION, nullptr, "test", "", "", "", [](const clap_host *, const char *) -> const void * { return nullptr; },
		[](const clap_host *) {}, [](const clap_host *) {}, [](const clap_host *) {
			++inside;
			std::this_thread::sleep_for(std::chrono::microseconds(calls++ % 8 ? 20 : 2000));
			--inside;
		}};
	int talked = 0, left = 0, late = 0;
	for (int i = 0; i < 20; ++i) {
		auto *wclap = wclap_open(utf8(bundle).c_str());
		auto *factory = wclap ? static_cast<const clap_plugin_factory *>(wclap_get_factory(wclap, CLAP_PLUGIN_FACTORY_ID)) : nullptr;
		if (!factory || factory->get_plugin_count(factory) != 1) return check(false, "destroy: the module opens");
		auto *plugin = factory->create_plugin(factory, &host, factory->get_plugin_descriptor(factory, 0)->id);
		if (!plugin || !plugin->init(plugin)) return check(false, "destroy: the plugin starts");
		calls = 0;
		plugin->on_main_thread(plugin);
		for (int j = 0; j < 2000 && calls < 9 + i; ++j) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		talked += calls > 0;
		plugin->destroy(plugin);
		left += inside;
		const int before = calls;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		late += calls - before;
		wclap_close(wclap);
	}
	check(talked == 20 && !left && !late, "destroy: " + std::to_string(talked) + ", " + std::to_string(left) + ", " + std::to_string(late));
}

// A plugin with an audio thread of its own, and its functions there while the host asks for extensions
static void testExtensions(const fs::path &bundle) {
	fs::create_directories(bundle);
	auto module = changed(threadsWat, "11 funcref)", "20 funcref)");
	module = changed(module.c_str(), "$extension $main)",
		"$extension $main $activate $nothing $startProcessing $process $flush $tail $exec $setActive $can)");
	module = changed(module.c_str(), "(func $extension (param i32 i32) (result i32) (i32.const 0))", R"(
	(data (i32.const 336) "\0b\00\00\00\0c\00\00\00\0d\00\00\00\0c\00\00\00\0c\00\00\00\0e\00\00\00")
	(data (i32.const 620) "\0f\00\00\00") ;; of clap.params at 600: flush
	(data (i32.const 640) "\10\00\00\00") ;; clap.tail, and clap.latency
	(data (i32.const 648) "\11\00\00\00") ;; clap.thread-pool
	(data (i32.const 656) "\13\00\00\00\12\00\00\00") ;; clap.audio-ports-activation
	(data (i32.const 720) "\28\00\00\00\07\00\00\00") ;; a note: its size and time, all else 0
	(func (export "wclap_thread_abi_version") (result i32) (i32.const 1))
	(func (export "wclap_thread_prepare") (param i32) (result i32) (drop (call $spawn (i32.const 1))) (i32.const 1))
	(func (export "wclap_thread_attach") (param i32))
	(func (export "wclap_thread_join") (param i32) (result i32) (i32.const 0))
	(func $activate (param i32 f64 i32 i32) (result i32) (i32.const 1))
	(func $nothing (param i32))
	(func $startProcessing (param i32) (result i32) (i32.const 1))
	(func $process (param i32 i32) (result i32) (i32.const 3))
	(func $flush (param i32 i32 i32)
		(drop (call_indirect (type $get) (local.get 2) (i32.const 720) (i32.load offset=4 (local.get 2)))))
	(func $tail (param i32) (result i32) (i32.const 77))
	(func $exec (param i32 i32))
	(func $setActive (param i32 i32 i32 i32 i32) (result i32) (i32.eq (local.get 4) (i32.const 32)))
	(func $can (param i32) (result i32) (i32.const 1))
	(func $extension (param i32 i32) (result i32) (local $letter i32)
		(local.set $letter (i32.load8_u offset=5 (local.get 1)))
		(if (i32.eq (local.get $letter) (i32.const 112)) (then (return (i32.const 600))))
		(if (i32.eq (local.get $letter) (i32.const 108)) (then (return (i32.const 640))))
		(if (i32.eq (local.get $letter) (i32.const 116)) (then
			(return (select (i32.const 640) (i32.const 648) (i32.eq (i32.load8_u offset=6 (local.get 1)) (i32.const 97))))))
		(if (i32.and (i32.eq (local.get $letter) (i32.const 97)) (i32.eq (i32.load8_u offset=16 (local.get 1)) (i32.const 45)))
			(then (return (i32.const 656))))
		(i32.const 0)))");
	writeModule(bundle / "module.wasm", module.c_str());
	auto *wclap = wclap_open(utf8(bundle).c_str());
	auto *plugin = firstPlugin(wclap);
	if (!plugin || !plugin->init(plugin)) return check(false, "extensions: the plugin starts");
	const auto *params = static_cast<const clap_plugin_params *>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
	const auto *tail = static_cast<const clap_plugin_tail *>(plugin->get_extension(plugin, CLAP_EXT_TAIL));
	const auto *pool = static_cast<const clap_plugin_thread_pool *>(plugin->get_extension(plugin, CLAP_EXT_THREAD_POOL));
	const auto *ports = static_cast<const clap_plugin_audio_ports_activation *>(plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS_ACTIVATION));
	if (!params || !tail || !pool || !ports) return check(false, "extensions: all are there");

	int notes = 0;
	const clap_input_events in{nullptr, [](const clap_input_events *) { return uint32_t(0); },
		[](const clap_input_events *, uint32_t) -> const clap_event_header * { return nullptr; }};
	const clap_output_events out{&notes, [](const clap_output_events *list, const clap_event_header *event) {
		if (event->type == CLAP_EVENT_NOTE_ON && event->size == sizeof(clap_event_note) && event->time == 7) ++*static_cast<int *>(list->ctx);
		return true;
	}};
	params->flush(plugin, &in, &out);
	check(notes == 1, "extensions: flush before activation");
	for (int round = 1; round <= 2; ++round) {
		notes = 0;
		if (!plugin->activate(plugin, 48000, 1, 64)) return check(false, "extensions: activation");
		constexpr int blocks = 2000;
		std::atomic<bool> isDone{false};
		bool isRight = true;
		int allocations = 0;
		std::thread audio{[&] {
			clap_process process{};
			process.frames_count = 64;
			process.in_events = &in;
			process.out_events = &out;
			isRight = plugin->start_processing(plugin);
			for (int i = 0; i < blocks; ++i) {
				if (i == 1) allocationsLeft = 1000000; // the first block may
				isRight = plugin->process(plugin, &process) == 3 && isRight;
				params->flush(plugin, &in, &out);
				isRight = tail->get(plugin) == 77 && ports->set_active(plugin, true, 0, true, 32) && isRight;
				pool->exec(plugin, 0);
			}
			allocations = 1000000 - allocationsLeft;
			allocationsLeft = -1;
			plugin->stop_processing(plugin);
			isDone = true;
		}};
		bool isSame = true;
		int asked = 0;
		while (!isDone || asked < 10) {
			++asked;
			isSame = plugin->get_extension(plugin, CLAP_EXT_PARAMS) == params && plugin->get_extension(plugin, CLAP_EXT_TAIL) == tail &&
				plugin->get_extension(plugin, CLAP_EXT_THREAD_POOL) == pool &&
				plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS_ACTIVATION) == ports &&
				plugin->get_extension(plugin, CLAP_EXT_LATENCY) && !plugin->get_extension(plugin, CLAP_EXT_RENDER) && isSame;
		}
		audio.join();
		plugin->deactivate(plugin);
		const auto name = "extensions " + std::to_string(round) + ": ";
		check(isRight && isSame, name + "while processing");
		check(notes == blocks, name + std::to_string(notes) + " notes");
		check(allocations == 0, name + std::to_string(allocations) + " allocations");
	}
	plugin->destroy(plugin);
	wclap_close(wclap);
}

static void testLookup() {
	static std::atomic<int> alive;
	struct Counted {
		Counted() { ++alive; }
		~Counted() { --alive; }
	};
	using Lookup = wclap_bridge::PluginLookup<Counted, 2>;
	{
		Lookup lookup;
		const auto index = lookup.retain(new Counted);
		check(lookup.get(index) && !lookup.get(1) && !lookup.get(2), "lookup: found");
		std::atomic<bool> holds{false};
		std::thread other{[&] {
			const auto held = lookup.get(index);
			holds = true;
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			check(alive == 1, "lookup: kept");
		}};
		while (!holds) std::this_thread::yield();
		lookup.release(index);
		check(alive == 0 && !lookup.get(index), "lookup: released");
		other.join();
		const auto again = lookup.retain(new Counted);
		{
			const auto held = lookup.get(again);
			lookup.release(again, std::chrono::milliseconds{20});
			check(alive == 1 && !lookup.get(again), "lookup: released later");
			check(lookup.retain(new Counted) != again && alive == 2, "lookup: the other place");
		}
		lookup.release(1);
		check(lookup.retain(new Counted) == again && alive == 1, "lookup: the first place");
	}
	check(alive == 0, "lookup: all released");
}

static void run(const fs::path &home) {
	const auto bundle = home / "WCLAP" / "test.wclap", data = home / "data", compiled = home / "compiled";
	for (auto &folder : {bundle, data / "presets", data / "cache", data / "var", compiled}) fs::create_directories(folder);

	writeModule(bundle / "module.wasm", wat);
	const auto file = fs::u8path(name);
	write(bundle / file, "copied");

	std::string folder;
	for (char c : utf8(compiled)) folder += c == '\\' ? "\\\\" : std::string{c};
	write(home / "cache.toml", "[cache]\ndirectory = \"" + folder + "\"\n");
	check(wclap_global_init_with_cache(0, utf8(home / "cache.toml").c_str()), "the bridge starts");

	// what the scan can't read or name must not stop it
	const std::vector<fs::path> locked{home / "WCLAP" / "0 locked", home / "WCLAP" / "zz locked"};
	for (auto &one : locked) {
		fs::create_directories(one / "hidden.wclap");
		lock(one, true);
	}
	std::error_code error;
	const bool isLocked = (fs::directory_iterator{locked[0], error}, bool(error));
#ifdef _WIN32
	fs::create_directory(home / "WCLAP" / L"half a character \xd800.wclap");
#endif
	const auto found = findWclaps(utf8(home / "WCLAP"));
	for (auto &one : locked) lock(one, false);
	if (isLocked) {
		check(found.size() == 1, "the plugin's scan finds the WCLAP beside unreadable folders (" + std::to_string(found.size()) + ")");
	} else { // root may read everything
		std::cout << "skip    unreadable folders: this user can read them" << std::endl;
		check(found.size() == 3, "the plugin's scan finds the WCLAPs (" + std::to_string(found.size()) + ")");
	}
	check(findWclaps(utf8(bundle / "module.wasm")).empty(), "none in a file");
	check(findWclaps(utf8(home / "nothing")).empty(), "none in a folder that isn't there");
	check(findWclaps("\xff\xfe").empty(), "none in a path that isn't UTF-8");
	check(!wclap_open("\xff\xfe"), "nor does it open, or throw");
	std::string served;
	const clap_ostream stream{&served, [](const clap_ostream *to, const void *data, uint64_t size) {
		static_cast<std::string *>(to->ctx)->append(static_cast<const char *>(data), size);
		return int64_t(size);
	}};
	check(wclap_bridge::serveBundleFile(bundle / file, &stream) && served == "copied", "a page gets a file of its bundle");
	check(!wclap_bridge::serveBundleFile(bundle / fs::u8path(name + ".js"), &stream), "one that is missing is only said");
	const auto path = std::count(found.begin(), found.end(), utf8(bundle)) ? utf8(bundle) : "(not found)";
	check(path == utf8(bundle), "with its path in UTF-8: " + path);

	auto *wclap = wclap_open_with_dirs(path.c_str(), utf8(data / "presets").c_str(), utf8(data / "cache").c_str(), utf8(data / "var").c_str());
	check(wclap, "it opens");
	if (wclap) {
		char error[256] = "";
		const bool failed = wclap_get_error(wclap, error, sizeof(error));
		check(!failed, std::string{"without an error "} + error);
		// "unread": /plugin/ isn't there; "(no file)": the directory itself isn't
		for (auto *to : {"presets", "cache", "var"}) {
			const auto text = read(data / to / file);
			check(text == "copied", std::string{"it reads its bundle and writes to /"} + to + "/: " + text);
		}
		wclap_close(wclap);
	}
	size_t files = 0;
	for (auto &entry : fs::recursive_directory_iterator(compiled)) files += entry.is_regular_file();
	check(files > 0, "compiled code is kept in the folder of the cache's settings (" + std::to_string(files) + " files)");
	testErrors(home / "errors.wclap");
	testProcess(home / "process.wclap");
	testThreadStart(home / "start.wclap");
	testConditions(home / "threads.wclap");
	testValues(home / "values.wclap");
	testDestroy(home / "destroy.wclap");
	testLookup();
	testExtensions(home / "extensions.wclap");
	wclap_global_deinit();
}

int main() {
	const auto number = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto top = fs::temp_directory_path() / ("wclap-paths-" + std::to_string(number));
	try {
		run(top / fs::u8path(name));
	} catch (const std::exception &e) {
		check(false, std::string{"exception: "} + e.what());
	}
	std::error_code ignored;
	fs::remove_all(top, ignored);
	std::cout << failures << " failed" << std::endl;
	return failures ? 1 : 0;
}

// Paths that aren't plain ASCII, all the way from the API to the file system: the bridge plugin's scan, opening a WCLAP,
// the directories it gets, and Wasmtime's compile cache. On Windows no code page has all of these characters.

#include "bundle-file.h"
#include "find-wclaps.h"
#include "wclap-bridge.h"

#include <wasm.h>
#include <wasmtime.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>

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

static void lock(const fs::path &folder, bool isLocked) {
#ifdef _WIN32
	const auto rule = isLocked ? L"\" /deny *S-1-1-0:(RD)" : L"\" /remove:d *S-1-1-0"; // everyone
	_wsystem((L"icacls \"" + folder.wstring() + rule + L" > nul").c_str());
#else
	fs::permissions(folder, isLocked ? fs::perms::none : fs::perms::owner_all);
#endif
}

static void run(const fs::path &home) {
	const auto bundle = home / "WCLAP" / "test.wclap", data = home / "data", compiled = home / "compiled";
	for (auto &folder : {bundle, data / "presets", data / "cache", data / "var", compiled}) fs::create_directories(folder);

	wasm_byte_vec_t wasm;
	if (auto *error = wasmtime_wat2wasm(wat, std::strlen(wat), &wasm)) {
		wasm_name_t message;
		wasmtime_error_message(error, &message);
		return check(false, "test module: " + std::string{message.data, message.size});
	}
	write(bundle / "module.wasm", {wasm.data, wasm.size});
	wasm_byte_vec_delete(&wasm);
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

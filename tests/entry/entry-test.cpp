// The bridge plugin's clap_init() and clap_deinit(), with a bridge made up for it that can fail

#include "wclap-bridge.h"

#include "clap/all.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <string>
#include <utility>

extern bool clap_init(const char *);
extern void clap_deinit();
extern const void *clap_get_factory(const char *);

static int failures = 0;
static void check(bool ok, const std::string &what) {
	std::cout << (ok ? "ok      " : "FAILED  ") << what << std::endl;
	if (!ok) ++failures;
}

//---- the bridge ----

// The next allocation fails, or all until the bridge is closed: an exception in the plugin's own code. The bridge's
// functions never throw.
static bool noMemory = false, noMemoryAtAll = false;
void *operator new(std::size_t size) {
	auto *made = std::exchange(noMemory, false) || noMemoryAtAll ? nullptr : std::malloc(size ? size : 1);
	if (!made) throw std::bad_alloc();
	return made;
}
void operator delete(void *made) noexcept { std::free(made); }
void operator delete(void *made, std::size_t) noexcept { std::free(made); }

enum class Start { works, fails, throws };
static Start start = Start::works;
static int starts = 0, ends = 0;

struct Made { // a WCLAP with one plugin
	clap_plugin_factory factory;
	clap_plugin_descriptor descriptor;
	bool isBroken;
};
static clap_plugin_descriptor descriptorOf(const char *version) {
	static const char *const features[] = {nullptr};
	clap_plugin_descriptor made{};
	made.clap_version = CLAP_VERSION;
	made.id = "com.example.test";
	made.name = "Test";
	made.version = version;
	made.features = features;
	return made;
}

extern "C" {
bool wclap_global_init(unsigned int) {
	++starts;
	noMemoryAtAll = start == Start::throws; // the scan for WCLAPs gets over a single one
	return start != Start::fails;
}
void wclap_global_deinit() {
	noMemoryAtAll = false;
	++ends;
}
void wclap_set_strings(const char *, const char *, const char *) {}
void *wclap_open(const char *path) {
	const std::string name = path;
	const auto has = [&](const char *text) { return name.find(text) != std::string::npos; };
	if (!has("entry-test ")) return nullptr; // the user's own
	auto *made = new Made{};
	made->isBroken = has("broken");
	made->descriptor = descriptorOf(has("no version") ? "x" : has("newer") ? "1.10" : "1.9.0");
	made->factory.get_plugin_count = [](const clap_plugin_factory *) { return uint32_t(1); };
	made->factory.get_plugin_descriptor = [](const clap_plugin_factory *factory, uint32_t) {
		return const_cast<const clap_plugin_descriptor *>(&reinterpret_cast<const Made *>(factory)->descriptor);
	};
	return made;
}
bool wclap_get_error(void *, char *, uint32_t) { return false; }
bool wclap_close(void *wclap) {
	delete static_cast<Made *>(wclap);
	return true;
}
const void *wclap_get_factory(void *wclap, const char *) {
	auto *made = static_cast<Made *>(wclap);
	noMemory = made->isBroken;
	return &made->factory;
}
}

//---- the test ----

static const clap_plugin_factory *factory() {
	return static_cast<const clap_plugin_factory *>(clap_get_factory(CLAP_PLUGIN_FACTORY_ID));
}

int main() {
	namespace fs = std::filesystem;
	const auto home = fs::temp_directory_path() /
		("entry-test " + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
#ifndef _WIN32
	setenv("HOME", home.c_str(), 1);
	for (auto *name : {"a broken", "m older", "n newer", "o no version", "z broken"})
#	ifdef __APPLE__
		fs::create_directories(home / "Library/Audio/Plug-Ins/WCLAP" / (std::string{name} + ".wclap"));
#	else
		fs::create_directories(home / ".wclap" / (std::string{name} + ".wclap"));
#	endif
#endif

	for (const auto how : {Start::fails, Start::throws}) {
		start = how;
		starts = ends = 0;
		const bool didStart = clap_init("");
		noMemoryAtAll = false;
		check(!didStart, how == Start::fails ? "no engine: clap_init() says so" : "an exception in it: so, too");
		clap_deinit(); // as clap-wrapper does
		clap_deinit();
		check(ends == 1, "closed once");
		start = Start::works;
		check(clap_init("") && starts == 2, "the next one starts again");
#ifdef _WIN32
		std::cout << "skip    its plugins: on Windows they'd be in the user's own folder" << std::endl;
#else
		const auto count = factory()->get_plugin_count(factory());
		check(count == 1, "and has the plugins beside broken ones (" + std::to_string(count) + ")");
		if (count) {
			const std::string version = factory()->get_plugin_descriptor(factory(), 0)->version;
			check(version == "1.10", "the newest: " + version);
		}
#endif
		check(clap_init("") && starts == 2, "a second time it only counts");
		clap_deinit();
		check(ends == 1, "still open");
		clap_deinit();
		check(ends == 2, "closed with the last one");
	}

	std::error_code ignored;
	fs::remove_all(home, ignored);
	std::cout << failures << " failed" << std::endl;
	return failures ? 1 : 0;
}

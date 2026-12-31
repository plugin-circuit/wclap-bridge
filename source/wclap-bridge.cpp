#include <iostream>
#ifndef LOG_EXPR
#	define LOG_EXPR(expr) std::cout << #expr " = " << (expr) << std::endl;
#endif

#include "config.h"
#include "wclap-bridge.h"
#include "./realtime-lock.h"

#include "./instance.h"
#include "./wclap-module.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <fstream>

std::mutex globalInitMutex;
std::atomic<size_t> globalInitMs = 0;
std::atomic<size_t> activeWclapCount = 0;
std::atomic<bool> globalInitOK = false;
std::string globalInitCacheConfig; // guarded by globalInitMutex

// Nothing may be thrown out of a C function: with MSVC's usual /EHsc, callers are compiled as if that can't happen, and
// may lose their `catch`.
template <class Result, class Function>
static Result withoutThrowing(Result failed, Function &&function) noexcept {
	try {
		return function();
	} catch (const std::exception &e) {
		std::cerr << "WCLAP bridge: " << e.what() << std::endl;
	} catch (...) {
		std::cerr << "WCLAP bridge: unknown exception" << std::endl;
	}
	return failed;
}

bool wclap_global_init(unsigned int timeLimitMs) {
	return wclap_global_init_with_cache(timeLimitMs, nullptr);
}
bool wclap_global_init_with_cache(unsigned int timeLimitMs, const char *compileCacheConfig) {
	return withoutThrowing(false, [&]() -> bool {
		std::lock_guard<std::mutex> lock{globalInitMutex};
		auto ms = (size_t)timeLimitMs;
		std::string cacheConfig = compileCacheConfig ? compileCacheConfig : "";
		if (globalInitOK) {
			if (ms == globalInitMs && cacheConfig == globalInitCacheConfig) return true;
			if (activeWclapCount > 0) {
				std::cerr << "Tried to reconfigure WCLAP bridge while WCLAPs are still active\n";
				abort();
			}
			instanceGlobalDeinit();
			globalInitOK = false; // also if the rest throws
		}
		globalInitMs = ms;
		globalInitCacheConfig = cacheConfig;
		globalInitOK = instanceGlobalInit(ms, compileCacheConfig);
		return globalInitOK;
	});
}
void wclap_set_audio_wait_ratio(float ratio) {
	wclap_bridge::audioWaitRatio.store(ratio < 0 ? 0.f : (ratio > 0.9f ? 0.9f : ratio), std::memory_order_relaxed);
}
void wclap_set_conceal_dropouts(bool conceal) {
	wclap_bridge::concealDropouts.store(conceal, std::memory_order_relaxed);
}
uint64_t wclap_audio_skipped_blocks() {
	return wclap_bridge::audioSkippedBlocks.load(std::memory_order_relaxed);
}
void wclap_set_pages_isolated(bool isolated) {
	wclap_bridge::pagesIsolated = isolated;
}
void wclap_global_deinit() {
	std::lock_guard<std::mutex> lock{globalInitMutex};
	if (!globalInitOK) return;
	if (activeWclapCount > 0) {
		std::cerr << "Tried to de-init WCLAP bridge while WCLAPs are still active\n";
		abort();
	}
	instanceGlobalDeinit();
	globalInitOK = false;
}

static std::string ensureTrailingSlash(const char *dirC) {
	std::string dir = dirC;
#ifdef _WIN32
	if (dir.size() && dir.back() != '\\') dir += "\\";
#else
	if (dir.size() && dir.back() != '/') dir += "/";
#endif
	return dir;
}

static void * openWithDirs(const char *wclapDir, const char *presetDir, const char *cacheDir, const char *varDir) {
	if (!globalInitOK) {
		std::cerr << "WASM engine not configured - did wclap_global_init() succeed?\n";
		return nullptr;
	}
	if (!wclapDir) {
		std::cerr << "WCLAP path was null\n";
		return nullptr;
	}

	// UTF-8, as Wasmtime reads its paths: a narrow string would be in the user's code page on Windows
	std::ifstream wasmFile{std::filesystem::u8path(ensureTrailingSlash(wclapDir) + "module.wasm"), std::ios::binary};
	if (!wasmFile) {
		wasmFile = std::ifstream{std::filesystem::u8path(wclapDir), std::ios::binary};
		if (wasmFile) wclapDir = nullptr; // if it's not a bundle, don't provide /plugin/
	}
	if (!wasmFile) {
		std::cerr << "Couldn't open ?.wclap/module.wasm or ?.wclap\n";
		return nullptr;
	}
	std::vector<char> wasmBytes{std::istreambuf_iterator<char>{wasmFile}, {}};
	if (!wasmBytes.size()) {
		std::cerr << "Couldn't read WASM file\n";
		return nullptr;
	}

	std::unique_ptr<InstanceGroup> instanceGroup{createInstanceGroup((unsigned char *)wasmBytes.data(), wasmBytes.size(), wclapDir, presetDir, cacheDir, varDir)};
	auto error = instanceGroup->error();
	if (error) {
		std::cerr << *error << std::endl;
		return nullptr;
	}
	
	auto *module = new wclap_bridge::WclapModule(instanceGroup.release());
	++activeWclapCount;
	return module;
}
void * wclap_open_with_dirs(const char *wclapDir, const char *presetDir, const char *cacheDir, const char *varDir) {
	return withoutThrowing((void *)nullptr, [&]() { return openWithDirs(wclapDir, presetDir, cacheDir, varDir); });
}
void * wclap_open(const char *wclapDir) {
	return wclap_open_with_dirs(wclapDir, nullptr, nullptr, nullptr);
}
bool wclap_get_error(void *wclap, char *buffer, uint32_t bufferCapacity) {
	const int found = withoutThrowing(-1, [&]() -> int {
		return ((wclap_bridge::WclapModule *)wclap)->getError(buffer, (size_t)bufferCapacity);
	});
	if (found < 0 && bufferCapacity > 0) buffer[0] = 0;
	return found;
}
bool wclap_close(void *wclap) {
	if (!wclap) {
		std::cerr << "null WCLAP pointer\n";
		abort();
	}
	--activeWclapCount;
	delete (wclap_bridge::WclapModule *)wclap;
	return true;
}
const wclap_version_triple * wclap_version(void *wclap) {
	if (!wclap) {
		std::cerr << "null WCLAP pointer\n";
		abort();
	}
	auto *version = ((wclap_bridge::WclapModule *)wclap)->moduleClapVersion();
	return (const wclap_version_triple *)version;
}
const void * wclap_get_factory(void *wclap, const char *factory_id) {
	if (!wclap) {
		std::cerr << "null WCLAP pointer\n";
		abort();
	}
	return withoutThrowing((const void *)nullptr, [&]() -> const void * {
		return ((wclap_bridge::WclapModule *)wclap)->getFactory(factory_id);
	});
}

void wclap_set_strings(const char *idPrefix, const char *namePrefix, const char *nameSuffix) {
	withoutThrowing(false, [&]() {
		wclap_bridge::pluginIdPrefix = (idPrefix ? idPrefix : "");
		wclap_bridge::pluginNamePrefix = (namePrefix ? namePrefix : "");
		wclap_bridge::pluginNameSuffix = (nameSuffix ? nameSuffix : "");
		return true;
	});
}

static const wclap_version_triple bridgeVersion = WCLAP_VERSION_INIT;
const wclap_version_triple * wclap_bridge_version() {
	return &bridgeVersion;
}

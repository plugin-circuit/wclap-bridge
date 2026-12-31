#pragma once

#ifndef LOG_EXPR
#	include <iostream>
#	define LOG_EXPR(expr) std::cout << #expr " = " << (expr) << std::endl;
#endif

#include "wclap/instance.hpp"
#include "../realtime-lock.h"

#include "wasmtime.h"

#include <iostream>
#include <mutex>
#include <shared_mutex>
#include <initializer_list>
#include <type_traits>
#include <utility>
#include <string>
#include <cstring>
#include <filesystem>
#include <vector>
#include <memory>

namespace wclap_wasmtime {

//---------- Logging ----------

inline void logMessage(const wasm_message_t &message) {
	for (size_t i = 0; i < message.size; ++i) {
		std::cout << message.data[i];
	}
	std::cout << std::endl;
}

inline void logError(const wasmtime_error_t *error) {
	wasm_message_t message;
	wasmtime_error_message(error, &message);
	logMessage(message);
	wasm_byte_vec_delete(&message);
}

inline void logTrap(const wasm_trap_t *trap) {
	wasm_message_t message;
	wasm_trap_message(trap, &message);
	logMessage(message);
	wasm_byte_vec_delete(&message);
}

inline bool trapIsTimeout(const wasm_trap_t *trap) {
	wasmtime_trap_code_t code;
	return wasmtime_trap_code(trap, &code) && code == WASMTIME_TRAP_CODE_INTERRUPT;
}

//---------- Other helpers ----------

static bool nameEquals(const wasm_name_t *name, const char *cName) {
	if (name->size != std::strlen(cName)) return false;
	for (size_t i = 0; i < name->size; ++i) {
		if (name->data[i] != cName[i]) return false;
	}
	return true;
}
static std::string nameToStr(const wasm_name_t *name) {
	std::string str;
	str.resize(name->size);
	for (size_t i = 0; i < name->size; ++i) str[i] = name->data[i];
	return str;
}

// Convert arguments to Wasmtime values
inline wasmtime_val_raw argToWasmVal(int32_t v) {
	wasmtime_val_raw val = {};
	val.i32 = v;
	return val;
}
inline wasmtime_val_raw argToWasmVal(int64_t v) {
	wasmtime_val_raw val = {};
	val.i64 = v;
	return val;
}
inline wasmtime_val_raw argToWasmVal(float v) {
	wasmtime_val_raw val = {};
	val.f32 = v;
	return val;
}
inline wasmtime_val_raw argToWasmVal(double v) {
	wasmtime_val_raw val = {};
	val.f64 = v;
	return val;
}
// Cast others to the four main types
inline wasmtime_val_raw argToWasmVal(bool v) {
	return argToWasmVal(int32_t(v));
}
inline wasmtime_val_raw argToWasmVal(int8_t v) {
	return argToWasmVal(int32_t(v));
}
inline wasmtime_val_raw argToWasmVal(uint8_t v) {
	return argToWasmVal(int32_t(v));
}
inline wasmtime_val_raw argToWasmVal(int16_t v) {
	return argToWasmVal(int32_t(v));
}
inline wasmtime_val_raw argToWasmVal(uint16_t v) {
	return argToWasmVal(int32_t(v));
}
inline wasmtime_val_raw argToWasmVal(uint32_t v) {
	return argToWasmVal(int32_t(v));
}
inline wasmtime_val_raw argToWasmVal(uint64_t v) {
	return argToWasmVal(int64_t(v));
}
template<class V>
inline wasmtime_val_raw argToWasmVal(wclap32::Pointer<V> v) {
	return argToWasmVal(int32_t(v.wasmPointer));
}
template<class V>
inline wasmtime_val_raw argToWasmVal(wclap64::Pointer<V> v) {
	return argToWasmVal(int64_t(v.wasmPointer));
}

// generic form - has to be a class so we can do partial specialisation
template<typename T>
struct WasmValToArg {
	static T toArg(const wasmtime_val_raw &v);
};
template<typename T>
inline T wasmValToArg(const wasmtime_val_raw &v) {
	return WasmValToArg<T>::toArg(v);
}
// Can still specialise the function directly though, which is more concise
template<>
inline bool wasmValToArg<bool>(const wasmtime_val_raw &v) {
	return bool(v.i32);
}
template<>
inline int8_t wasmValToArg<int8_t>(const wasmtime_val_raw &v) {
	return int8_t(v.i32);
}
template<>
inline uint8_t wasmValToArg<uint8_t>(const wasmtime_val_raw &v) {
	return uint8_t(v.i32);
}
template<>
inline int16_t wasmValToArg<int16_t>(const wasmtime_val_raw &v) {
	return int16_t(v.i32);
}
template<>
inline uint16_t wasmValToArg<uint16_t>(const wasmtime_val_raw &v) {
	return uint16_t(v.i32);
}
template<>
inline int32_t wasmValToArg<int32_t>(const wasmtime_val_raw &v) {
	return v.i32;
}
template<>
inline uint32_t wasmValToArg<uint32_t>(const wasmtime_val_raw &v) {
	return uint32_t(v.i32);
}
template<>
inline int64_t wasmValToArg<int64_t>(const wasmtime_val_raw &v) {
	return v.i64;
}
template<>
inline uint64_t wasmValToArg<uint64_t>(const wasmtime_val_raw &v) {
	return uint64_t(v.i64);
}
template<>
inline float wasmValToArg<float>(const wasmtime_val_raw &v) {
	return v.f32;
}
template<>
inline double wasmValToArg<double>(const wasmtime_val_raw &v) {
	return v.f64;
}
// Except for these pointer types
template<class V>
struct WasmValToArg<wclap32::Pointer<V>> {
	static inline wclap32::Pointer<V> toArg(const wasmtime_val_raw &v) {
		return {uint32_t(v.i32)};
	}
};
template<class V>
struct WasmValToArg<wclap64::Pointer<V>> {
	static inline wclap64::Pointer<V> toArg(const wasmtime_val_raw &v) {
		return {uint64_t(v.i64)};
	}
};

//---------- Wasmtime type-signature helpers ----------

// generic form - has to be a class so we can do partial specialisation
template<typename T>
struct WasmValTypeCode {
	static inline uint8_t toCode();
};
template<typename T>
inline uint8_t wasmValTypeCode() {
	return WasmValTypeCode<T>::toCode();
}
// but we still specialise the function directly
template<>
inline uint8_t wasmValTypeCode<bool>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<int8_t>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<uint8_t>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<int16_t>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<uint16_t>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<int32_t>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<uint32_t>() {
	return WASM_I32;
}
template<>
inline uint8_t wasmValTypeCode<int64_t>() {
	return WASM_I64;
}
template<>
inline uint8_t wasmValTypeCode<uint64_t>() {
	return WASM_I64;
}
template<>
inline uint8_t wasmValTypeCode<float>() {
	return WASM_F32;
}
template<>
inline uint8_t wasmValTypeCode<double>() {
	return WASM_F64;
}
// Except for these pointer types
template<class V>
struct WasmValTypeCode<wclap32::Pointer<V>> {
	static inline uint8_t toCode() {
		return WASM_I32;
	}
};
template<class V>
struct WasmValTypeCode<wclap64::Pointer<V>> {
	static inline uint8_t toCode() {
		return WASM_I64;
	}
};

template<size_t index>
void setWasmtimeValTypes(wasm_valtype_vec_t *vec) {}

template <size_t index, class First, class ...Args>
void setWasmtimeValTypes(wasm_valtype_vec_t *vec) {
	vec->data[index] = wasm_valtype_new(wasmValTypeCode<First>());
	setWasmtimeValTypes<index + 1, Args...>(vec);
}

inline bool sameKinds(const wasm_valtype_vec_t *types, const uint8_t *kinds, size_t count) {
	if (types->size != count) return false;
	for (size_t i = 0; i < count; ++i) {
		if (wasm_valtype_kind(types->data[i]) != kinds[i]) return false;
	}
	return true;
}
// Whether the function has exactly this signature. Allocates.
template<typename Return, typename ...Args>
bool hasWasmtimeFuncType(wasmtime_context_t *context, const wasmtime_func_t *func) {
	const uint8_t params[] = {wasmValTypeCode<Args>()..., 0}; // never empty
	uint8_t result = 0;
	if constexpr (!std::is_void_v<Return>) result = wasmValTypeCode<Return>();
	auto *type = wasmtime_func_type(context, func);
	const bool matches = sameKinds(wasm_functype_params(type), params, sizeof...(Args))
		&& sameKinds(wasm_functype_results(type), &result, std::is_void_v<Return> ? 0 : 1);
	wasm_functype_delete(type);
	return matches;
}

template<typename Return, typename ...Args>
wasm_functype_t * makeWasmtimeFuncType() {
	wasm_valtype_vec_t params, results;
	wasm_valtype_vec_new_uninitialized(&params, sizeof...(Args));
	setWasmtimeValTypes<0, Args...>(&params);
	if constexpr(std::is_void_v<Return>) {
		wasm_valtype_vec_new_empty(&results);
	} else {
		wasm_valtype_vec_new_uninitialized(&results, 1);
		results.data[0] = wasm_valtype_new(wasmValTypeCode<Return>());
	}

	return wasm_functype_new(&params, &results);
}

template <class ...Args, size_t ...Is>
std::tuple<void *, Args...> argsAsTuple(void *context, wasmtime_val_raw_t *wasmArgs, std::index_sequence<Is...>) {
    return {context, wasmValToArg<Args>(wasmArgs[Is])...};
}

//---------- Actual implementations ----------

struct InstanceImpl;

// A function from the module's table whose signature was compared, to be called without looking it up again. Belongs to
// the instance that made it.
template<class Return, class ...Args>
struct CheckedFunction {
	wasmtime_func_t func{}; // null: not callable
	explicit operator bool() const {
		return !wasmtime_funcref_is_null(&func);
	}
};

struct InstanceGroup {
	bool hadInit = false;
	bool is64() const {
		return wasm64;
	}

	static bool globalInit(unsigned int timeLimitMs, const char *compileCacheConfig);
	static void globalDeinit();
	
	wasmtime_module_t *wtModule = nullptr;
	wasmtime_error_t *wtError = nullptr;
	wasmtime_sharedmemory_t *wtSharedMemory = nullptr;
	std::string sharedMemoryImportModule, sharedMemoryImportName;
	const char *constantErrorMessage = nullptr;

	bool setError(const char *message) {
		auto groupLock = lock();
		if (hasError()) {
			std::cerr << "WCLAP: " << message << std::endl;
			return true;
		}
		constantErrorMessage = message;
		return true;
	}
	bool setError(wasmtime_error_t *e) {
		if (!e) return false;
		if (hasError()) {
			// Keep first error, but log the new one
			logError(e);
			wasmtime_error_delete(e);
			return true;
		}
		auto groupLock = lock();
		wtError = e;
		return true;
	}
	bool setError(wasm_trap_t *trap, const char *timeoutMessage, const char *otherMessage) {
		if (!trap) return false;
		logTrap(trap);
		setError(trapIsTimeout(trap) ? timeoutMessage : otherMessage);
		wasm_trap_delete(trap);
		return true;
	}
	bool hasError() const {
		return constantErrorMessage || wtError;
	}
	std::optional<std::string> error() const {
		auto groupLock = lock();
		if (constantErrorMessage) return {constantErrorMessage};
		
		if (!wtError) return {};
		wasm_message_t message;
		wasmtime_error_message(wtError, &message);
		auto errorMessage = nameToStr(&message); // by its size: no terminating zero
		wasm_byte_vec_delete(&message);
		return {std::move(errorMessage)};
	}

	std::optional<std::string> wclapDir, presetDir, cacheDir, varDir;
	static std::optional<std::string> optStr(const char *str) {
		if (!str) return {};
		return {std::string{str}};
	}

	void setup(const unsigned char *wasmBytes, size_t wasmLength);

	// `handle` is added by `wclap::Instance`, other constructor arguments are passed through
	InstanceGroup(const unsigned char *wasmBytes, size_t wasmLength, const char *wclapDir, const char *presetDir, const char *cacheDir, const char *varDir) : wclapDir(optStr(wclapDir)), presetDir(optStr(presetDir)), cacheDir(optStr(cacheDir)), varDir(optStr(varDir)) {
		// early returns are easier in normal functions
		setup(wasmBytes, wasmLength);
	}
	~InstanceGroup() {
		if (wtSharedMemory) wasmtime_sharedmemory_delete(wtSharedMemory);
		if (wtError) wasmtime_error_delete(wtError);
		if (wtModule) wasmtime_module_delete(wtModule);
	}
	
	// The file behind a virtual path, always inside its directory. The virtual path is split off as text first: as a
	// native path it would get a drive letter on Windows, and `//` would make the rest absolute.
	std::optional<std::filesystem::path> mapPath(const std::string &virtualPath) {
		namespace fs = std::filesystem;
		auto mapped = [&](const std::optional<std::string> &dir, const char *prefix) -> std::optional<fs::path> {
			auto length = std::strlen(prefix);
			if (!dir || virtualPath.compare(0, length, prefix) != 0) return {};
			auto start = virtualPath.find_first_not_of('/', length);
			auto inside = fs::u8path(start == std::string::npos ? std::string{} : virtualPath.substr(start)).lexically_normal();
			if (inside.has_root_path() || (!inside.empty() && *inside.begin() == "..")) return {};
			const auto root = fs::u8path(*dir), path = root / inside.make_preferred();
			// nor through a link in the bundle, as WASI wouldn't
			std::error_code error;
			const auto real = fs::weakly_canonical(path, error).lexically_relative(fs::canonical(root, error));
			if (error || real.empty() || *real.begin() == "..") return {};
			return path;
		};
		if (auto path = mapped(wclapDir, "/plugin.wclap/")) return path;
		if (auto path = mapped(presetDir, "/presets/")) return path;
		if (auto path = mapped(cacheDir, "/cache/")) return path;
		return mapped(varDir, "/var/");
	}

	wclap::Instance<InstanceImpl> *singleThread = nullptr;
	// If the WCLAP is single-threaded, this will only succeed once, and return `nullptr` from then on
	std::unique_ptr<wclap::Instance<InstanceImpl>> startInstance();

	// A single-threaded WCLAP (no shared memory) has one instance for every thread, and each call locks it. The audio
	// thread takes this lock for its whole block with a bounded try (realtime-lock.h). Null with shared memory.
	wclap_bridge::RecursiveSpinMutex *singleThreadMutex();
	InstanceImpl *singleThreadImpl = nullptr; // set by the single-threaded instance
	
	void * wasiThreadSpawnContext = nullptr;
	int32_t (*wasiThreadSpawn)(void *context, uint64_t threadArg) = nullptr;

	static wasm_trap_t * wtWasiThreadSpawn(void *context, wasmtime_caller *, wasmtime_val_raw *values, size_t argCount);

	std::unique_lock<std::recursive_mutex> lock() const {
		return std::unique_lock<std::recursive_mutex>{groupMutex};
	}

	bool isShared() const {
		return wtSharedMemory != nullptr;
	}
	// The implementation behind a `wclap::Instance` (its `handle`), for calls the generic API doesn't have (calling
	// exports by name). Main thread only: it takes the group lock.
	InstanceImpl * implFor(const void *handle) const {
		auto groupLock = lock();
		for (auto &entry : impls) {
			if (entry.first == handle) return entry.second;
		}
		return nullptr;
	}
	void addImpl(const void *handle, InstanceImpl *impl) {
		auto groupLock = lock();
		impls.emplace_back(handle, impl);
	}
	void removeImpl(InstanceImpl *impl) {
		auto groupLock = lock();
		for (size_t i = 0; i < impls.size(); ++i) {
			if (impls[i].second == impl) {
				impls.erase(impls.begin() + i);
				return;
			}
		}
	}
private:
	std::vector<std::pair<const void *, InstanceImpl *>> impls;
	mutable std::recursive_mutex groupMutex;
	bool wasm64 = false;
};

struct InstanceImpl {
	void *handle;
	InstanceGroup &group;

	uint64_t wclapEntryAs64;
	// has to be recursive in case a WCLAP function calls out to a host which then calls a WCLAP function etc.
	// A spin lock: in single-threaded mode the audio thread shares it and may only try (realtime-lock.h).
	wclap_bridge::RecursiveSpinMutex callMutex;
	// Set for a plugin's attached audio instance (thread-attach shim). Invariant: only that plugin calls it, and CLAP
	// never makes two of those calls at once: activate/deactivate (main thread, not processing), start/stop_processing,
	// process, reset (audio thread), params.flush (audio thread while active, main thread while not), attach/detach
	// (main thread, at create/destroy). So `wtCall` skips `callMutex`: no atomic read-modify-write, and no first-use
	// `thread_local` (dyld mallocs it) on the audio thread.
	bool exclusiveCaller = false;

	// Delete these (in reverse order) if they're defined
	wasmtime_store_t *wtStore = nullptr;
	wasmtime_linker_t *wtLinker = nullptr;

	// Owned by one of the above, so not our business to delete it
	wasmtime_context_t *wtContext = nullptr;
	wasmtime_memory_t wtMemory;
	wasmtime_table_t wtFunctionTable;
	wasmtime_func_t wtMallocFunc; // direct export
	wasmtime_instance_t wtInstance;

	InstanceImpl(void *handle, InstanceGroup &group) : handle(handle), group(group) {
		if (!group.wtSharedMemory) group.singleThreadImpl = this;
		group.addImpl(handle, this);
		if (!setup()) return;
	}
	InstanceImpl(const InstanceImpl &other) = delete;
	~InstanceImpl() {
		group.removeImpl(this);
		if (group.singleThreadImpl == this) group.singleThreadImpl = nullptr;
		if (wtLinker) wasmtime_linker_delete(wtLinker);
		if (wtStore) wasmtime_store_delete(wtStore);
	}
	bool setup(); // creates the thread stuff - always called, basically part of the constructor
	
	bool is64() const {
		return group.is64();
	}
	
	const char * path() const {
		return "/plugin.wclap";
	}
		
	uint32_t init32() {
		return uint32_t(initInner());
	}
	uint64_t init64() {
		return uint64_t(initInner());
	}
	uint64_t initInner() {
		auto lock = group.lock();
		if (group.hasError()) return 0;
		if (group.hadInit) {
			group.setError("Tried to `.init()` WCLAP twice");
			return 0;
		}
		if (!wasiInit()) {
			group.setError("`.wasiInit()` returned false");
			return 0;
		}
		group.hadInit = true;
		return wclapEntryAs64;
	}
	
	void runThread(uint32_t threadId, uint64_t threadArg);

	void setWasmDeadline();
	bool wasiInit(); // calls `_initialize()`, only once per InstanceGroup
	bool updateClapEntry();
	
	uint64_t wtMalloc(size_t bytes);

	// Whether this instance exports a function with exactly these parameter and result types
	bool hasFuncExport(const char *name, std::initializer_list<wasm_valkind_t> params, std::initializer_list<wasm_valkind_t> results);
	// Calls an exported function by name (not through the function table). `argsAndResults` holds the arguments, and
	// receives the results: its length is the larger of the two counts. False if the export is missing or it trapped
	// (which marks the whole group failed, as any other call does).
	bool callExport(const char *name, wasmtime_val_raw *argsAndResults, size_t argsAndResultsLength);

	// Thread-attach shim (threaded WCLAPs only, see `_generic/wclap-module.h`). Pointers are 32- or 64-bit as the
	// module is; they're passed as `uint64_t` here.
	bool hasThreadAttachShim(int32_t abiVersion);
	bool threadPrepare(uint64_t stackSize, uint64_t &thread); // on the main instance
	bool threadAttach(uint64_t startArg); // on the instance that becomes the thread
	bool threadDetach(int32_t tid, uint64_t startArg); // on that instance: runs `wasi_thread_start`, which exits the thread
	bool threadJoin(uint64_t thread); // on the main instance, after detaching
	// `free()`s WCLAP memory, if the module exports `free` (otherwise it's leaked)
	bool freeMemory(uint64_t pointer);

	// Whether all of it is in the module's memory. To be asked before a size from the module is allocated.
	bool isInMemory(uint64_t wasmP, uint64_t size) {
		uint64_t memorySize;
		if (group.wtSharedMemory) {
			memorySize = wasmtime_sharedmemory_data_size(group.wtSharedMemory);
		} else {
			std::lock_guard<wclap_bridge::RecursiveSpinMutex> lock(callMutex);
			memorySize = wasmtime_memory_data_size(wtContext, &wtMemory);
		}
		return size <= memorySize && wasmP <= memorySize - size;
	}
	// Calls `use` with a pointer to this part of the memory, moved inside it. False if it's larger than the memory.
	// Without shared memory, growing can move it, so it stays locked until `use` is done.
	template<class Use>
	bool withMemory(uint64_t wasmP, uint64_t size, Use &&use) {
		auto inside = [&](uint8_t *memory, uint64_t memorySize) {
			if (size > memorySize) return false;
			use(memory + std::min<uint64_t>(wasmP, memorySize - size));
			return true;
		};
		if (group.wtSharedMemory) {
			const auto memorySize = wasmtime_sharedmemory_data_size(group.wtSharedMemory);
			return inside(wasmtime_sharedmemory_data(group.wtSharedMemory), memorySize);
		}
		std::lock_guard<wclap_bridge::RecursiveSpinMutex> lock(callMutex);
		return inside(wasmtime_memory_data(wtContext, &wtMemory), wasmtime_memory_data_size(wtContext, &wtMemory));
	}

	// Looks a function up and compares its signature. Not on the audio thread: it allocates.
	template<class Return, class ...Args>
	CheckedFunction<Return, Args...> checkFunction(uint64_t fnP) {
		CheckedFunction<Return, Args...> result;
		std::unique_lock<wclap_bridge::RecursiveSpinMutex> lock(callMutex, std::defer_lock);
		if (!exclusiveCaller) lock.lock();
		if (group.hasError()) return result;
		wasmtime_val_t funcVal;
		if (!wasmtime_table_get(wtContext, &wtFunctionTable, fnP, &funcVal)) return result;
		if (funcVal.kind != WASMTIME_FUNCREF || wasmtime_funcref_is_null(&funcVal.of.funcref)) return result;
		if (hasWasmtimeFuncType<Return, Args...>(wtContext, &funcVal.of.funcref)) result.func = funcVal.of.funcref;
		return result;
	}
	// For any thread: no allocation, and no lock with an exclusive caller. Zero if it isn't callable.
	template<class Return, class ...Args>
	Return callChecked(const CheckedFunction<Return, Args...> &function, Args... args) {
		wasmtime_val_raw wasmVals[sizeof...(Args) + 1] = {argToWasmVal(args)...}; // one more: never empty
		if (function) wtCall(function.func, wasmVals, sizeof...(Args) + 1);
		else wasmVals[0].i64 = 0;
		if constexpr (!std::is_void_v<Return>) return wasmValToArg<Return>(wasmVals[0]);
	}
	// The function's signature has to be known to fit
	void wtCall(const wasmtime_func_t &func, wasmtime_val_raw *argsAndResults, size_t length) {
		std::unique_lock<wclap_bridge::RecursiveSpinMutex> lock(callMutex, std::defer_lock);
		if (!exclusiveCaller) lock.lock();
		if (group.hasError()) {
			argsAndResults[0].i64 = 0; // returns 0
			return;
		}

		setWasmDeadline();
		wasm_trap_t *trap = nullptr;
		auto *error = wasmtime_func_call_unchecked(wtContext, &func, argsAndResults, length, &trap);
		
		if (error) {
			group.setError(error);
			argsAndResults[0].i64 = 0; // returns 0
			return;
		}
		if (trap) {
			group.setError(trap, "WCLAP function call timeout", "WCLAP function call threw (trapped)");
			argsAndResults[0].i64 = 0; // returns 0
			return;
		}
	}
	template<class Return, class ...Args>
	Return checkAndCall(uint64_t fnP, Args... args) {
		std::unique_lock<wclap_bridge::RecursiveSpinMutex> lock(callMutex, std::defer_lock);
		if (!exclusiveCaller) lock.lock();
		const auto function = checkFunction<Return, Args...>(fnP);
		if (!function && !group.hasError()) group.setError("function pointer doesn't resolve to a function of its type");
		return callChecked<Return, Args...>(function, args...);
	}

	uint32_t malloc32(uint32_t size) {
		return uint32_t(wtMalloc(size));
	}
	uint64_t malloc64(uint64_t size) {
		return uint64_t(wtMalloc(size));
	}

	template<class V>
	bool getArray(wclap32::Pointer<V> ptr, std::remove_cv_t<V> *result, size_t count) {
		return withMemory(ptr.wasmPointer, sizeof(V)*count, [&](uint8_t *memory) {
			std::memcpy(result, memory, sizeof(V)*count);
		});
	}
	template<class V>
	bool setArray(wclap32::Pointer<V> ptr, const V *value, size_t count) {
		return withMemory(ptr.wasmPointer, sizeof(V)*count, [&](uint8_t *memory) {
			std::memcpy(memory, value, sizeof(V)*count);
		});
	}

	template<class V>
	bool getArray(wclap64::Pointer<V> ptr, std::remove_cv_t<V> *result, size_t count) {
		return withMemory(ptr.wasmPointer, sizeof(V)*count, [&](uint8_t *memory) {
			std::memcpy(result, memory, sizeof(V)*count);
		});
	}
	template<class V>
	bool setArray(wclap64::Pointer<V> ptr, const V *value, size_t count) {
		return withMemory(ptr.wasmPointer, sizeof(V)*count, [&](uint8_t *memory) {
			std::memcpy(memory, value, sizeof(V)*count);
		});
	}

	template<class Return, class... Args>
	Return call(wclap32::Function<Return, Args...> fnPtr, Args... args) {
		return checkAndCall<Return, Args...>(fnPtr.wasmPointer, args...);
	}
	template<class Return, class... Args>
	Return call(wclap64::Function<Return, Args...> fnPtr, Args... args) {
		return checkAndCall<Return, Args...>(fnPtr.wasmPointer, args...);
	}

	template<class Return, class... Args>
	Return callAt(wclap32::Pointer<wclap32::Function<Return, Args...>> fnPtrPtr, Args... args) {
		wclap32::Function<Return, Args...> fnPtr;
		if (getArray(fnPtrPtr, &fnPtr, 1)) {
			return call<Return, Args...>(fnPtr, args...);
		}
		if constexpr (!std::is_void_v<Return>) return {};
	}
	template<class Return, class... Args>
	Return callAt(wclap64::Pointer<wclap64::Function<Return, Args...>> fnPtrPtr, Args... args) {
		wclap64::Function<Return, Args...> fnPtr;
		if (getArray(fnPtrPtr, &fnPtr, 1)) {
			return call<Return, Args...>(fnPtr, args...);
		}
		if constexpr (!std::is_void_v<Return>) return {};
	}
	
	template<class Return, class ...Args>
	uint64_t registerHostGeneric(void *context, Return (*nativeFn)(void *, Args...)) {
		if (group.hasError()) return -1;

		struct WrappedFn {
			void *context;
			Return (*nativeFn)(void *, Args...);
			
			static wasm_trap_t * unchecked(void *env, wasmtime_caller_t *caller, wasmtime_val_raw_t *argsResults, size_t argsResultsLength) {
				auto &wrapped = *(WrappedFn *)env;
				try { // nothing may be thrown through Wasmtime
					auto args = argsAsTuple<Args...>(wrapped.context, argsResults, std::index_sequence_for<Args...>{});
					if constexpr (std::is_void_v<Return>) {
						std::apply(wrapped.nativeFn, args);
					} else {
						argsResults[0] = argToWasmVal(std::apply(wrapped.nativeFn, args));
					}
				} catch (const std::exception &e) {
					std::cerr << "WCLAP: a host function failed: " << e.what() << std::endl;
					if constexpr (!std::is_void_v<Return>) argsResults[0].i64 = 0;
				}
				return nullptr;
			}
			static void destroy(void *env) {
				auto *wrapped = (WrappedFn *)env;
				delete wrapped;
			}
		};
		auto *wrapped = new WrappedFn(WrappedFn{context, nativeFn});

		// get the function type
		wasmtime_val_t fnVal{WASMTIME_FUNCREF};
		auto *fnType = makeWasmtimeFuncType<Return, Args...>();
		if (!fnType) {
			group.setError("failed to create WASM function type");
			return -1;
		}
		wasmtime_func_new_unchecked(wtContext, fnType, WrappedFn::unchecked, wrapped, WrappedFn::destroy, &fnVal.of.funcref);
		wasm_functype_delete(fnType); // the type gets cloned, so delete our copy

		// add it to the table
		uint64_t fnIndex = 0;
		auto *error = wasmtime_table_grow(wtContext, &wtFunctionTable, 1, &fnVal, &fnIndex);
		if (error) {
			group.setError(error);
			group.setError("failed to add function-table entries for host methods");
			return -1;
		}
		return fnIndex;
	}

	template<class Return, class ...Args>
	wclap32::Function<Return, Args...> registerHost32(void *context, Return (*fn)(void *, Args...)) {
		return {uint32_t(registerHostGeneric(context, fn))};
	}
	template<class Return, class ...Args>
	wclap64::Function<Return, Args...> registerHost64(void *context, Return (*fn)(void *, Args...)) {
		return {uint32_t(registerHostGeneric(context, fn))};
	}

	static wasmtime_error_t * continueChecker(wasmtime_context_t *context, void *data, uint64_t *epochsDelta, wasmtime_update_deadline_kind_t *updateKind);
};

inline wclap_bridge::RecursiveSpinMutex *InstanceGroup::singleThreadMutex() {
	return singleThreadImpl ? &singleThreadImpl->callMutex : nullptr;
}

}; // namespace


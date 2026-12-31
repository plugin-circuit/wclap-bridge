// No `#pragma once`, because we deliberately get included multiple times by `../wclap.h`, with different WCLAP_API_NAMESPACE, WCLAP_BRIDGE_NAMESPACE and WCLAP_BRIDGE_IS64 values

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>
#include "../realtime-lock.h"
#include "../dropout-concealer.h"
#include <string_view>
#include <fstream>

#include "../bundle-file.h"
#include "../webview/page-core.h"
#include "../webview/page-gui.h"

namespace WCLAP_BRIDGE_NAMESPACE {

using namespace WCLAP_API_NAMESPACE;

struct Plugin {
	WclapModuleBase &module;
	Instance *mainThread;
	wclap_bridge::PageGui pageGui;
	
	Pointer<const wclap_plugin> ptr;
	MemoryArenaPtr arena; // this holds the `wclap_host` (and anything else we need) for the lifetime of the plugin, and is also used by audio-thread methods
	std::unique_ptr<Instance> maybeAudioThread;
	Instance *audioThread; // either our dedicated audio thread, or the main (single) thread again
	// Threaded WCLAP with the thread-attach shim: `audioThread` is set up as a thread of the module (own stack, TLS,
	// host functions), and runs `process` too, so the audio thread never waits for the main instance
	std::atomic<bool> audioAttached{false}; // written by the main thread, before and after all processing
	WclapModuleBase::AudioAttachment audioAttachment;
	uint32_t pluginListIndex;
	std::atomic<bool> destroyCalled = false;

	const clap_host *host;
	const clap_host_ambisonic *hostAmbisonic = nullptr;
	const clap_host_audio_ports_config *hostAudioPortsConfig = nullptr;
	const clap_host_audio_ports *hostAudioPorts = nullptr;
	const clap_host_gui *hostGui = nullptr;
	const clap_host_latency *hostLatency = nullptr;
	const clap_host_log *hostLog = nullptr;
	const clap_host_note_name *hostNoteName = nullptr;
	const clap_host_note_ports *hostNotePorts = nullptr;
	const clap_host_params *hostParams = nullptr;
	const clap_host_preset_load *hostPresetLoad = nullptr;
	const clap_host_remote_controls *hostRemoteControls = nullptr;
	const clap_host_state *hostState = nullptr;
	const clap_host_surround *hostSurround = nullptr;
	const clap_host_tail *hostTail = nullptr;
	const clap_host_thread_check *hostThreadCheck = nullptr;
	const clap_host_thread_pool *hostThreadPool = nullptr;
	const clap_host_timer_support *hostTimerSupport = nullptr;
	const clap_host_track_info *hostTrackInfo = nullptr;
	const clap_host_voice_info *hostVoiceInfo = nullptr;
		
	// Takes `pluginArena` once nothing can fail any more
	Plugin(WclapModuleBase &module, const clap_host *host, Pointer<wclap_host> hostPtr, Pointer<const wclap_plugin> ptr, MemoryArenaPtr &pluginArena, const clap_plugin_descriptor *desc) : module(module), mainThread(module.mainThread.get()), ptr(ptr), maybeAudioThread(module.instanceGroup->startInstance()), audioThread(maybeAudioThread ? maybeAudioThread.get() : mainThread), host(host) {
		inputEvents.reserve(1024); // may throw, so before the list has us
		// Address using its index in the plugin list (where it's retained)
		pluginListIndex = module.pluginList.retain(this);
		module.setPlugin(hostPtr, pluginListIndex);
		if (maybeAudioThread && module.hasAttachShim) {
			try {
				audioAttached = module.attachAudioInstance(maybeAudioThread.get(), audioAttachment);
			} catch (const std::exception &e) { // the list has us: go on without
				std::cerr << "WCLAP: no audio thread of its own: " << e.what() << std::endl;
			}
		}

		clapPlugin.desc = desc;
		arena = std::move(pluginArena);
	};
	Plugin(const Plugin& other) = delete;
	~Plugin() {
		if (!destroyCalled) { // This means the WclapModule is closing suddenly, without shutting down the plugins
			// TODO: anything sensible
			abort();
		}
		arena->pool.returnToPool(arena);
	}

	clap_plugin clapPlugin{
		.desc=nullptr,
		.plugin_data=this,
		.init=clapPluginMethod<&Plugin::pluginInit>(),
		.destroy=clapPluginMethod<&Plugin::pluginDestroy>(),
		.activate=clapPluginMethod<&Plugin::pluginActivate>(),
		.deactivate=clapPluginMethod<&Plugin::pluginDeactivate>(),
		.start_processing=clapPluginMethod<&Plugin::pluginStartProcessing>(),
		.stop_processing=clapPluginMethod<&Plugin::pluginStopProcessing>(),
		.reset=clapPluginMethod<&Plugin::pluginReset>(),
		.process=clapPluginMethod<&Plugin::pluginProcess>(),
		.get_extension=clapPluginMethod<&Plugin::pluginGetExtension>(),
		.on_main_thread=clapPluginMethod<&Plugin::pluginOnMainThread>()
	};

	// ---- attached audio path (thread-attach shim): no locks, no allocation, no syscalls ----
	// `process` (and an active params.flush) build their structures in this block of WCLAP memory. It's malloc'ed at
	// activate (main thread) for the largest block and the plugin's actual ports and channels; on the audio thread it's
	// only bump-allocated, by whichever of the two runs (never both, see `eventsInUse`), and never grown: a block whose
	// buffers don't fit is skipped (silence, counted), events that don't fit are dropped (counted).
	struct AudioArena {
		Instance *instance = nullptr;
		uint64_t base = 0, capacity = 0, used = 0;
		bool overflow = false;

		void reset() {
			used = 0;
			overflow = false;
		}
		Pointer<void> reserve(size_t length, size_t align) {
			const uint64_t start = (used + align - 1)/align*align;
			if (start + length > capacity) {
				overflow = true;
				return {0};
			}
			used = start + length;
			return {Size(base + start)};
		}
		template<class T>
		Pointer<T> array(size_t length) {
			return reserve(length*sizeof(T), alignof(T)).template cast<T>();
		}
		template<class V>
		Pointer<V> copyAcross(const V &v) {
			auto ptr = reserve(sizeof(V), alignof(V)).template cast<V>();
			if (ptr) instance->set(ptr, v);
			return ptr;
		}
	};
	AudioArena audioArena;
	static constexpr uint64_t kAudioArenaEventBytes = 64*1024;
	static constexpr uint32_t kAudioArenaMaxChannels = 1024; // per port, against nonsense port info

	// Main thread (activate)
	void countAudioChannels(bool isInput, uint64_t &ports, uint64_t &channels) {
		auto scoped = module.arenaPool.scoped();
		auto extId = scoped.writeString(CLAP_EXT_AUDIO_PORTS);
		auto ext = mainThread->call(ptr[&wclap_plugin::get_extension], ptr, extId).template cast<const wclap_plugin_audio_ports>();
		if (!ext) return;
		const uint32_t count = mainThread->call(ext[&wclap_plugin_audio_ports::count], ptr, isInput);
		for (uint32_t i = 0; i < count; ++i) {
			auto infoPtr = scoped.reserveBlank<wclap_audio_port_info>();
			++ports;
			if (mainThread->call(ext[&wclap_plugin_audio_ports::get], ptr, i, isInput, infoPtr)) {
				channels += std::min(mainThread->get(infoPtr).channel_count, kAudioArenaMaxChannels);
			}
		}
	}
	bool prepareAudioArena(uint32_t maxFrames) {
		uint64_t ports = 0, channels = 0;
		countAudioChannels(true, ports, channels);
		countAudioChannels(false, ports, channels);
		constexpr uint64_t align = 16; // slack per reservation
		const uint64_t bytes = 4*(sizeof(wclap_process) + align) // process, in/out event lists, transport
			+ ports*(sizeof(wclap_audio_buffer) + 2*align) // plus a 32- and a 64-bit channel-pointer array each
			+ channels*(sizeof(Pointer<float>) + sizeof(Pointer<double>) + uint64_t(maxFrames)*(sizeof(float) + sizeof(double)) + 2*align)
			+ kAudioArenaEventBytes;
		audioArena.instance = audioThread;
		if (bytes <= audioArena.capacity) return true;
		freeAudioArena();
		uint64_t base;
		if constexpr (WCLAP_BRIDGE_IS64) {
			base = mainThread->malloc64(bytes).wasmPointer;
		} else {
			base = mainThread->malloc32(uint32_t(bytes)).wasmPointer;
		}
		if (!base) return false;
		audioArena.base = base;
		audioArena.capacity = bytes;
		audioArena.reset();
		return true;
	}
	void freeAudioArena() {
		if (audioArena.base) {
			if (auto *impl = module.instanceGroup->implFor(mainThread)) impl->freeMemory(audioArena.base);
		}
		audioArena.base = audioArena.capacity = 0;
		audioArena.reset();
	}

	// Host methods
	// Guards the event lists below. Not used by an attached plugin (thread-attach shim): its event lists are only
	// touched inside `process` and `params.flush`, which CLAP never runs at once; `eventsInUse` checks that without
	// ever waiting.
	std::recursive_mutex hostEventsMutex;
	std::atomic<bool> eventsInUse{false};
	std::unique_lock<std::recursive_mutex> eventsLockUnlessAttached() {
		if (audioAttached) return std::unique_lock<std::recursive_mutex>{hostEventsMutex, std::defer_lock};
		return std::unique_lock<std::recursive_mutex>{hostEventsMutex};
	}
	std::vector<Pointer<const wclap_event_header>> inputEvents;
	const clap_output_events *hostOutputEvents = nullptr;
	// An attached plugin's events are there for the thread that called it, as long as it runs, and for reading also in
	// the host's thread pool, which that thread waits for. Not for the module's own threads.
	static inline thread_local const Plugin *poolPlugin = nullptr;
	bool hasEvents() const {
		return module.pluginList.isCaller(pluginListIndex);
	}
	struct EventsTurn {
		Plugin &plugin;
		EventsTurn(Plugin &plugin, const clap_output_events *out) : plugin(plugin) {
			plugin.hostOutputEvents = out;
			plugin.module.pluginList.setCaller(plugin.pluginListIndex, std::this_thread::get_id());
		}
		EventsTurn(const EventsTurn &) = delete;
		~EventsTurn() {
			plugin.module.pluginList.setCaller(plugin.pluginListIndex, {});
			plugin.hostOutputEvents = nullptr;
		}
	};
	uint32_t inputEventsSize() {
		if (audioAttached && !hasEvents() && poolPlugin != this) return 0;
		auto lock = eventsLockUnlessAttached();
		return uint32_t(inputEvents.size());
	}
	Pointer<const wclap_event_header> inputEventsGet(uint32_t index) {
		if (audioAttached && !hasEvents() && poolPlugin != this) return {0};
		auto lock = eventsLockUnlessAttached();
		if (index < inputEvents.size()) return inputEvents[index];
		return {0};
	}
	// `Scope` is a `MemoryArenaScope`, or an `AudioArena` (attached audio path: an event that doesn't fit, in the arena or
	// in `inputEvents`' reserved capacity, is dropped instead of allocating)
	template<class Scope>
	void tryCopyInputEvent(Scope &scope, const clap_event_header *event) {
		if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) return;
		if constexpr (std::is_same_v<Scope, AudioArena>) {
			if (inputEvents.size() >= inputEvents.capacity()) {
				wclap_bridge::audioDroppedEvents.fetch_add(1, std::memory_order_relaxed);
				return;
			}
		}
		auto dropped = [&]() {
			wclap_bridge::audioDroppedEvents.fetch_add(1, std::memory_order_relaxed);
		};
		if (event->type <= 4 || (event->type >= 7 && event->type <= 10) || event->type == 12) {
			// clap_event_note, clap_event_note_expression, clap_event_param_gesture, clap_event_transport, clap_event_midi or clap_event_midi2
			auto bytes = scope.reserve(event->size, 8).template cast<unsigned char>();
			if (!bytes) return dropped();
			audioThread->setArray(bytes, (unsigned char *)event, event->size);
			inputEvents.push_back(bytes.template cast<const wclap_event_header>());
		} else if (event->type == 5 || event->type == 6) {
			// Treat `wclap_event_param_mod` as `wclap_event_param_value`, since they're identical aside from the `value`/`amount` field name
			// only the value/amount field names differ (for clarity)
			// so we use the same code for both
			auto valueEvent = *(clap_event_param_value *)event;
			wclap_event_param_value wValueEvent{
				.header=*(wclap_event_header *)event,
				.param_id=valueEvent.param_id,
				.cookie={Size(size_t(valueEvent.cookie))}, // for wasm64, this entire event could be a bitwise copy, but that's unnerving
				.note_id=valueEvent.note_id,
				.port_index=valueEvent.port_index,
				.channel=valueEvent.channel,
				.key=valueEvent.key,
				.value=valueEvent.value
			};
			Pointer<wclap_event_param_value> wValueEventPtr = scope.copyAcross(wValueEvent);
			if (!wValueEventPtr) return dropped();
			inputEvents.push_back(wValueEventPtr.cast<const wclap_event_header>());
		} else if (event->type == 11) {
			auto *sysex = (clap_event_midi_sysex *)event;
			auto size = sysex->size;
			auto wBuffer = scope.template array<uint8_t>(size);
			if (!wBuffer && size) return dropped();
			audioThread->setArray(wBuffer, sysex->buffer, size);
			wclap_event_midi_sysex wSysex{
				.header=*(wclap_event_header *)event,
				.port_index=sysex->port_index,
				.buffer=wBuffer,
				.size=size
			};
			Pointer<wclap_event_midi_sysex> wSysexPtr = scope.copyAcross(wSysex);
			if (!wSysexPtr) return dropped();
			inputEvents.push_back(wSysexPtr.cast<const wclap_event_header>());
		}
	}
	// Its header is read once: what was checked is what the host gets
	template<class NativeEvent>
	bool pushEvent(const clap_event_header &header, Pointer<const wclap_event_header> event) {
		NativeEvent nativeEvent{};
		if (!audioThread->getArray(event.cast<unsigned char>(), (unsigned char *)&nativeEvent, sizeof(nativeEvent))) return false;
		return pushEvent(header, nativeEvent);
	}
	template<class NativeEvent>
	bool pushEvent(const clap_event_header &header, NativeEvent &nativeEvent) {
		nativeEvent.header = header;
		nativeEvent.header.size = sizeof(nativeEvent);
		return hostOutputEvents->try_push(hostOutputEvents, &nativeEvent.header);
	}
	bool outputEventsTryPush(Pointer<const wclap_event_header> event) {
		if (audioAttached && !hasEvents()) return false;
		auto lock = eventsLockUnlessAttached();
		if (!hostOutputEvents) return false;
		const auto wHeader = audioThread->get(event);
		if (wHeader.space_id != CLAP_CORE_EVENT_SPACE_ID) return false;
		const clap_event_header header{
			.size=wHeader.size,
			.time=wHeader.time,
			.space_id=wHeader.space_id,
			.type=wHeader.type,
			.flags=wHeader.flags
		};

		if (header.type < 4) {
			return pushEvent<clap_event_note>(header, event);
		} else if (header.type == 4) {
			return pushEvent<clap_event_note_expression>(header, event);
		} else if (header.type == 5 || header.type == 6) {
			// Again, treat `wclap_event_param_mod` as `wclap_event_param_value`
			auto wEvent = audioThread->get(event.cast<const wclap_event_param_value>());

			void *cookie = nullptr;
			// Store cookie, assuming host pointer size is larger enough (which is almost certainly true)
			if constexpr (sizeof(cookie) >= sizeof(wEvent.cookie)) {
				cookie = (void *)size_t(wEvent.cookie.wasmPointer);
			}

			clap_event_param_value nativeEvent{
				.header=header,
				.param_id=wEvent.param_id,
				.cookie=cookie,
				.note_id=wEvent.note_id,
				.port_index=wEvent.port_index,
				.channel=wEvent.channel,
				.key=wEvent.key,
				.value=wEvent.value
			};
			return pushEvent(header, nativeEvent);
		} else if (header.type == 7 || header.type == 8) {
			return pushEvent<clap_event_param_gesture>(header, event);
		} else if (header.type == 9) {
			return pushEvent<clap_event_transport>(header, event);
		} else if (header.type == 10) {
			return pushEvent<clap_event_midi>(header, event);
		} else if (header.type == 11) {
			auto wEvent = audioThread->get(event.cast<const wclap_event_midi_sysex>());
			uint8_t buffer[1024];
			if (wEvent.size > sizeof(buffer)) return false; // too big, and we don't want to allocate here
			if (!audioThread->getArray(wEvent.buffer, buffer, wEvent.size)) return false;
			clap_event_midi_sysex nativeEvent{
				.header=header,
				.port_index=wEvent.port_index,
				.buffer=buffer,
				.size=wEvent.size
			};
			return pushEvent(header, nativeEvent);
		} else if (header.type == 12) {
			return pushEvent<clap_event_midi2>(header, event);
		}
		return false;
	}

	bool isInMemory(uint64_t at, uint64_t size) const {
		auto *impl = module.instanceGroup->implFor(mainThread);
		return impl && impl->isInMemory(at, size);
	}

	std::recursive_mutex hostStreamsMutex;
	const clap_istream *hostIstream = nullptr;
	const clap_ostream *hostOstream = nullptr;
	// Stream proxies move the whole request in 1 kB chunks: CLAP allows short reads/writes, but many plugins
	// assume a single call transfers everything (e.g. webview get_resource, state save/load).
	int64_t istreamRead(Pointer<void> buffer, uint64_t size) {
		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		if (!hostIstream || !isInMemory(buffer.wasmPointer, size)) return -1;

		unsigned char localBuffer[1024];
		uint64_t total = 0;
		while (total < size) {
			auto chunk = std::min<uint64_t>(size - total, sizeof(localBuffer));
			auto result = hostIstream->read(hostIstream, localBuffer, chunk);
			if (result < 0) return total ? int64_t(total) : result;
			if (result == 0) break;
			mainThread->setArray((buffer.cast<unsigned char>() + total), localBuffer, (size_t)result);
			total += uint64_t(result);
			if (uint64_t(result) < chunk) break; // the host stream gave what it has
		}
		return int64_t(total);
	}
	int64_t ostreamWrite(Pointer<const void> buffer, uint64_t size) {
		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		if (!hostOstream || !isInMemory(buffer.wasmPointer, size)) return -1;

		unsigned char localBuffer[1024];
		uint64_t total = 0;
		while (total < size) {
			auto chunk = std::min<uint64_t>(size - total, sizeof(localBuffer));
			if (!mainThread->getArray((buffer.cast<unsigned char>() + total), localBuffer, (size_t)chunk)) return -1;
			uint64_t written = 0;
			while (written < chunk) {
				auto result = hostOstream->write(hostOstream, localBuffer + written, chunk - written);
				if (result <= 0) return total + written ? int64_t(total + written) : result;
				written += uint64_t(result);
			}
			total += chunk;
		}
		return int64_t(total);
	}
	std::mutex webviewMessageMutex;
	std::vector<unsigned char> webviewMessageBuffer;
	bool webviewSend(Pointer<const void> buffer, uint64_t size) {
		if (!isInMemory(buffer.wasmPointer, size)) return false;
		std::unique_lock<std::mutex> lock{webviewMessageMutex};
		webviewMessageBuffer.resize(size); // main thread, it's fine
		mainThread->getArray(buffer.cast<unsigned char>(), webviewMessageBuffer.data(), size);
		return pageGui.send(webviewMessageBuffer.data(), uint32_t(size));
	}
private:

	bool pluginInit() {
#define GET_HOST_EXT(field, extId) \
		field = (decltype(field))host->get_extension(host, extId);
		GET_HOST_EXT(hostAmbisonic, CLAP_EXT_AMBISONIC);
		GET_HOST_EXT(hostAudioPortsConfig, CLAP_EXT_AUDIO_PORTS_CONFIG);
		GET_HOST_EXT(hostAudioPorts, CLAP_EXT_AUDIO_PORTS);
		GET_HOST_EXT(hostGui, CLAP_EXT_GUI);
		GET_HOST_EXT(hostLatency, CLAP_EXT_LATENCY);
		GET_HOST_EXT(hostLog, CLAP_EXT_LOG);
		GET_HOST_EXT(hostNoteName, CLAP_EXT_NOTE_NAME);
		GET_HOST_EXT(hostNotePorts, CLAP_EXT_NOTE_PORTS);
		GET_HOST_EXT(hostParams, CLAP_EXT_PARAMS);
		GET_HOST_EXT(hostPresetLoad, CLAP_EXT_PRESET_LOAD);
		GET_HOST_EXT(hostRemoteControls, CLAP_EXT_REMOTE_CONTROLS);
		GET_HOST_EXT(hostState, CLAP_EXT_STATE);
		GET_HOST_EXT(hostSurround, CLAP_EXT_SURROUND);
		GET_HOST_EXT(hostTail, CLAP_EXT_TAIL);
		GET_HOST_EXT(hostThreadCheck, CLAP_EXT_THREAD_CHECK);
		GET_HOST_EXT(hostThreadPool, CLAP_EXT_THREAD_POOL);
		GET_HOST_EXT(hostTimerSupport, CLAP_EXT_TIMER_SUPPORT);
		GET_HOST_EXT(hostTrackInfo, CLAP_EXT_TRACK_INFO);
		GET_HOST_EXT(hostVoiceInfo, CLAP_EXT_VOICE_INFO);
#undef GET_HOST_EXT

		// The WCLAP must be initialised before anything queries its extensions (clap-helpers aborts otherwise)
		if (!mainThread->call(ptr[&wclap_plugin::init], ptr)) return false;
		findAudioExtensions();

		pageGui.init(host);
		return true;
	}
	void pluginDestroy() {
		if (audioAttached) { // the audio thread is done with the plugin: end it first, as a real thread would
			module.detachAudioInstance(audioThread, audioAttachment);
			audioAttached = false;
			freeAudioArena();
		}
		mainThread->call(ptr[&wclap_plugin::destroy], ptr);
		destroyCalled = true;
		module.pluginList.release(pluginListIndex);
	}
	// What the host may call on the audio thread. Looked up and compared on the main thread, and not read from the
	// module's memory again.
	template<class Return, class ...Args>
	struct AudioFunction {
		wclap_wasmtime::InstanceImpl *impl = nullptr;
		wclap_wasmtime::CheckedFunction<Return, Args...> function;

		void take(Plugin &plugin, Instance *instance, Pointer<const Function<Return, Args...>> at, const char *name) {
			impl = plugin.module.instanceGroup->implFor(instance);
			function = {};
			if (impl) function = impl->template checkFunction<Return, Args...>(instance->get(at).wasmPointer);
			if (!function) std::cerr << "WCLAP: no usable " << name << "()" << std::endl;
		}
		explicit operator bool() const {
			return bool(function);
		}
		template<class ...CArgs>
		Return operator()(CArgs... args) const {
			if (impl) return impl->template callChecked<Return, Args...>(function, args...);
			if constexpr (!std::is_void_v<Return>) return Return{};
		}
	};
	template<class Return, class ...Args>
	static AudioFunction<Return, Args...> audioFunctionFor(Function<Return, Args...>);
#define AUDIO_FUNCTION(name, structure, member) \
	decltype(audioFunctionFor(std::declval<structure>().member)) name
	AUDIO_FUNCTION(audioStart, wclap_plugin, start_processing);
	AUDIO_FUNCTION(audioStop, wclap_plugin, stop_processing);
	AUDIO_FUNCTION(audioReset, wclap_plugin, reset);
	AUDIO_FUNCTION(audioProcess, wclap_plugin, process);
	AUDIO_FUNCTION(mainFlush, wclap_plugin_params, flush);
	AUDIO_FUNCTION(audioFlush, wclap_plugin_params, flush); // attached and active
	AUDIO_FUNCTION(tailGet, wclap_plugin_tail, get);
	AUDIO_FUNCTION(poolExec, wclap_plugin_thread_pool, exec);
	AUDIO_FUNCTION(portSetActive, wclap_plugin_audio_ports_activation, set_active);
#undef AUDIO_FUNCTION

	// A pointer the host's threads may read while another one stores it: get_extension() is thread-safe
	template<class E>
	class Extension {
	public:
		Extension &operator=(Pointer<const E> pointer) {
			at.store(pointer.wasmPointer, std::memory_order_relaxed);
			return *this;
		}
		explicit operator bool() const {
			return at.load(std::memory_order_relaxed) != 0;
		}
		template<class Member>
		auto operator[](Member member) const {
			return Pointer<const E>{at.load(std::memory_order_relaxed)}[member];
		}

	private:
		std::atomic<Size> at{0};
	};

	// The extensions with functions for the audio thread. We ask for them ourselves on the main thread while nothing
	// processes: when the plugin has started, and before each activation. get_extension(), which any thread may call at
	// any time, only hands out what was found. What was there stays, should the plugin not say so later.
	const std::thread::id createThread = std::this_thread::get_id();
	std::atomic<bool> didFind{false};
	template<class E>
	bool find(Extension<E> &extension, const char *id) {
		auto scoped = module.arenaPool.scoped();
		auto found = mainThread->call(ptr[&wclap_plugin::get_extension], ptr, scoped.writeString(id));
		if (!found) return false;
		extension = found.template cast<const E>();
		return true;
	}
	void findAudioExtensions() {
		didFind = true;
		if (find(paramsExt, CLAP_EXT_PARAMS)) {
			const auto flush = paramsExt[&wclap_plugin_params::flush];
			mainFlush.take(*this, mainThread, flush, "params.flush");
			if (audioAttached) audioFlush.take(*this, audioThread, flush, "params.flush");
		}
		if (find(tailExt, CLAP_EXT_TAIL)) {
			tailGet.take(*this, mainThread, tailExt[&wclap_plugin_tail::get], "tail.get");
		}
		if (find(threadPoolExt, CLAP_EXT_THREAD_POOL)) {
			poolExec.take(*this, mainThread, threadPoolExt[&wclap_plugin_thread_pool::exec], "thread_pool.exec");
		}
		if (find(audioPortsActivationExt, CLAP_EXT_AUDIO_PORTS_ACTIVATION)) {
			portSetActive.take(*this, mainThread, audioPortsActivationExt[&wclap_plugin_audio_ports_activation::set_active], "audio_ports_activation.set_active");
		}
	}
	bool isFound(const char *id) {
		if (!didFind && std::this_thread::get_id() == createThread) findAudioExtensions(); // the host asks during init()
		if (!std::strcmp(id, CLAP_EXT_PARAMS)) return bool(paramsExt);
		if (!std::strcmp(id, CLAP_EXT_TAIL)) return bool(tailExt);
		if (!std::strcmp(id, CLAP_EXT_THREAD_POOL)) return bool(threadPoolExt);
		return bool(audioPortsActivationExt);
	}

	std::atomic<bool> active{false}; // set by activate/deactivate (main thread)
	bool pluginActivate(double sRate, uint32_t minFrames, uint32_t maxFrames) {
		activeSampleRate = sRate > 0 ? sRate : 48000;
		if (!maybeAudioThread) concealer.prepare(kConcealChannels, activeSampleRate); // allocates: main thread
		if (audioAttached && !prepareAudioArena(maxFrames)) return false;
		if (!audioProcess) { // the first time
			audioStart.take(*this, audioThread, ptr[&wclap_plugin::start_processing], "start_processing");
			audioStop.take(*this, audioThread, ptr[&wclap_plugin::stop_processing], "stop_processing");
			audioReset.take(*this, audioThread, ptr[&wclap_plugin::reset], "reset");
			audioProcess.take(*this, audioAttached ? audioThread : mainThread, ptr[&wclap_plugin::process], "process");
			if (!audioProcess) return false;
		}
		findAudioExtensions();
		const bool ok = audioThread->call(ptr[&wclap_plugin::activate], ptr, sRate, minFrames, maxFrames);
		active.store(ok, std::memory_order_relaxed);
		return ok;
	}
	void pluginDeactivate() {
		active.store(false, std::memory_order_relaxed);
		audioThread->call(ptr[&wclap_plugin::deactivate], ptr);
	}
	bool pluginStartProcessing() {
		return audioStart(ptr);
	}
	void pluginStopProcessing() {
		audioStop(ptr);
	}
	void pluginReset() {
		audioReset(ptr);
	}
	// ---- single-threaded WCLAPs: the audio thread never waits for the main thread (realtime-lock.h) ----
	double activeSampleRate = 48000;
	// Events of skipped blocks, replayed at the start of the next processed block (so a note-off is never lost).
	// Preallocated; events that don't fit are dropped.
	std::vector<unsigned char> carriedEvents = std::vector<unsigned char>(64 * 1024);
	size_t carriedSize = 0;
	// Continues the output through skipped blocks instead of cutting to silence (prepared in activate)
	wclap_bridge::DropoutConcealer concealer;
	static constexpr uint32_t kConcealChannels = 32; // output channels over all ports; more are silenced
	bool concealing() const {
		return !maybeAudioThread && concealer.maxChannels() > 0 && wclap_bridge::concealDropouts.load(std::memory_order_relaxed);
	}

	void carryEvents(const clap_input_events *in) {
		const uint32_t count = in->size(in);
		for (uint32_t i = 0; i < count; ++i) {
			auto *event = in->get(in, i);
			if (event->space_id != CLAP_CORE_EVENT_SPACE_ID || event->type == CLAP_EVENT_TRANSPORT) continue;
			const size_t size = (event->size + 7) & ~size_t(7);
			if (carriedSize + size > carriedEvents.size()) return;
			std::memcpy(carriedEvents.data() + carriedSize, event, event->size);
			reinterpret_cast<clap_event_header *>(carriedEvents.data() + carriedSize)->time = 0;
			carriedSize += size;
		}
	}
	void skipBlock(const clap_process *process) {
		const bool conceal = concealing();
		uint32_t index = 0;
		for (uint32_t port = 0; port < process->audio_outputs_count; ++port) {
			auto &buffer = process->audio_outputs[port];
			for (uint32_t c = 0; c < buffer.channel_count; ++c, ++index) {
				if (conceal) {
					if (buffer.data32 && buffer.data32[c]) concealer.conceal(index, buffer.data32[c], process->frames_count);
					if (buffer.data64 && buffer.data64[c]) concealer.conceal(index, buffer.data64[c], process->frames_count);
				} else {
					if (buffer.data32 && buffer.data32[c]) std::fill_n(buffer.data32[c], process->frames_count, 0.0f);
					if (buffer.data64 && buffer.data64[c]) std::fill_n(buffer.data64[c], process->frames_count, 0.0);
				}
			}
			buffer.constant_mask = conceal ? 0 : ~uint64_t(0);
		}
		if (conceal) concealer.endBlock(true, process->frames_count);
		carryEvents(process->in_events);
		wclap_bridge::audioSkippedBlocks.fetch_add(1, std::memory_order_relaxed);
	}

	clap_process_status pluginProcess(const clap_process *process) {
		// A single-threaded WCLAP shares one instance between the main and audio threads. If the main thread is inside
		// it (a short call, or a long one: a preset load, an offline render), the audio thread spins for at most
		// audioWaitRatio of this block's duration, then skips the block instead of waiting. The event list's lock is
		// only tried, so the order against the main thread (events, then instance) can't deadlock.
		if (audioAttached) return processAttached(process);
		std::unique_lock<wclap_bridge::RecursiveSpinMutex> instanceLock;
		std::unique_lock<std::recursive_mutex> eventsLock{hostEventsMutex, std::defer_lock};
		if (!maybeAudioThread) {
			auto *mutex = module.instanceGroup->singleThreadMutex();
			const double ratio = std::clamp(double(wclap_bridge::audioWaitRatio.load(std::memory_order_relaxed)), 0.0, 0.9);
			const auto budget = std::chrono::nanoseconds(int64_t(ratio * 1e9 * process->frames_count / activeSampleRate));
			if (!mutex || !wclap_bridge::tryLockFor(*mutex, budget)) {
				skipBlock(process);
				return CLAP_PROCESS_CONTINUE;
			}
			instanceLock = std::unique_lock<wclap_bridge::RecursiveSpinMutex>(*mutex, std::adopt_lock);
			if (!eventsLock.try_lock()) {
				skipBlock(process);
				return CLAP_PROCESS_CONTINUE;
			}
		}
		auto scoped = arena->scoped(); // use the audio-thread arena

		auto inEvents = scoped.copyAcross(module.inputEventsTemplate);
		auto outEvents = scoped.copyAcross(module.outputEventsTemplate);
		module.setPlugin(inEvents, pluginListIndex);
		module.setPlugin(outEvents, pluginListIndex);

		// Input/output events
		if (!eventsLock.owns_lock()) eventsLock.lock(); // with shared memory: the host never flushes while processing
		inputEvents.resize(0);
		// events of skipped blocks first (time 0, so the list stays sorted)
		for (size_t offset = 0; offset < carriedSize;) {
			auto *event = reinterpret_cast<const clap_event_header *>(carriedEvents.data() + offset);
			tryCopyInputEvent(scoped, event);
			offset += (event->size + 7) & ~size_t(7);
		}
		carriedSize = 0;
		// Copy across (a recognised/translatable subset of) input events
		auto *eventsIn = process->in_events;
		uint32_t count = eventsIn->size(eventsIn);
		for (uint32_t i = 0; i < count; ++i) {
			tryCopyInputEvent(scoped, eventsIn->get(eventsIn, i));
		}

		// The process structure
		wclap_process wProcess{
			.steady_time=process->steady_time,
			.frames_count=process->frames_count,
			.transport={0},
			.audio_inputs={0},
			.audio_outputs={0},
			.audio_inputs_count=process->audio_inputs_count,
			.audio_outputs_count=process->audio_outputs_count,
			.in_events=inEvents,
			.out_events=outEvents
		};
		if (process->transport) {
			// The transport event contains no pointers, so translates directly.
			auto wTransport = *(wclap_event_transport *)process->transport;
			wProcess.transport = scoped.copyAcross(wTransport);
		}

		auto translateBuffer = [&](const clap_audio_buffer &buffer, Pointer<const wclap_audio_buffer> wBufferPtr){
			wclap_audio_buffer wBuffer{
				.data32={0},
				.data64={0},
				.channel_count=buffer.channel_count,
				.latency=buffer.latency,
				.constant_mask=buffer.constant_mask
			};
			// Copy audio data across
			if (buffer.data32) {
				wBuffer.data32 = scoped.array<Pointer<float>>(wBuffer.channel_count);
				for (uint32_t c = 0; c < wBuffer.channel_count; ++c) {
					auto array = scoped.array<float>(wProcess.frames_count);
					audioThread->setArray(array, buffer.data32[c], wProcess.frames_count);
					audioThread->set(wBuffer.data32, array, c);
				}
			}
			if (buffer.data64) {
				wBuffer.data64 = scoped.array<Pointer<double>>(wBuffer.channel_count);
				for (uint32_t c = 0; c < wBuffer.channel_count; ++c) {
					auto array = scoped.array<double>(wProcess.frames_count);
					audioThread->setArray(array, buffer.data64[c], wProcess.frames_count);
					audioThread->set(wBuffer.data64, array, c);
				}
			}
			audioThread->set(wBufferPtr.cast<wclap_audio_buffer>(), wBuffer);
		};
		// Audio inputs
		wProcess.audio_inputs = scoped.array<const wclap_audio_buffer>(wProcess.audio_inputs_count);
		for (uint32_t portIndex = 0; portIndex < wProcess.audio_inputs_count; ++portIndex) {
			translateBuffer(process->audio_inputs[portIndex], wProcess.audio_inputs + portIndex);
		}
		wProcess.audio_outputs = scoped.array<wclap_audio_buffer>(wProcess.audio_outputs_count);
		for (uint32_t portIndex = 0; portIndex < wProcess.audio_outputs_count; ++portIndex) {
			translateBuffer(process->audio_outputs[portIndex], wProcess.audio_outputs + portIndex);
		}

		// Ready - copy the process structure across and call
		auto processPtr = scoped.copyAcross(wProcess);
		const auto resultCode = [&] {
			EventsTurn turn{*this, process->out_events};
			return audioProcess(ptr, processPtr);
		}();

		// Copy back output buffers
		for (uint32_t portIndex = 0; portIndex < wProcess.audio_outputs_count; ++portIndex) {
			auto &buffer = process->audio_outputs[portIndex];
			auto wBuffer = audioThread->get(wProcess.audio_outputs, portIndex);
			if (buffer.data32) {
				for (uint32_t c = 0; c < buffer.channel_count; ++c) {
					Pointer<float> channelPtr = audioThread->get(wBuffer.data32, c);
					audioThread->getArray(channelPtr, buffer.data32[c], wProcess.frames_count);
					checkBuffers(buffer.data32[c], wProcess.frames_count);
				}
			}
			if (buffer.data64) {
				for (uint32_t c = 0; c < buffer.channel_count; ++c) {
					Pointer<double> channelPtr = audioThread->get(wBuffer.data64, c);
					audioThread->getArray(channelPtr, buffer.data64[c], wProcess.frames_count);
					checkBuffers(buffer.data64[c], wProcess.frames_count);
				}
			}
		}
		// single-threaded: remember the output (for a later skipped block), and crossfade out of a concealed gap
		if (concealing()) {
			uint32_t index = 0;
			for (uint32_t portIndex = 0; portIndex < wProcess.audio_outputs_count; ++portIndex) {
				auto &buffer = process->audio_outputs[portIndex];
				for (uint32_t c = 0; c < buffer.channel_count; ++c, ++index) {
					if (buffer.data32 && buffer.data32[c]) concealer.played(index, buffer.data32[c], wProcess.frames_count);
					else if (buffer.data64 && buffer.data64[c]) concealer.played(index, buffer.data64[c], wProcess.frames_count);
				}
			}
			concealer.endBlock(false, wProcess.frames_count);
		}
		
		return resultCode;
	}
	// Attached plugin: its own audio instance and arena. No locks (beyond nothing: `eventsInUse` is only exchanged), no
	// allocation, no syscalls.
	clap_process_status processAttached(const clap_process *process) {
		if (eventsInUse.exchange(true, std::memory_order_acquire)) { // a params.flush at the same time: CLAP forbids it
			skipBlock(process);
			return CLAP_PROCESS_CONTINUE;
		}
		struct EventsRelease {
			std::atomic<bool> &flag;
			~EventsRelease() {
				flag.store(false, std::memory_order_release);
			}
		} eventsRelease{eventsInUse};

		auto &scoped = audioArena;
		scoped.reset();
		auto inEvents = scoped.copyAcross(module.inputEventsTemplate);
		auto outEvents = scoped.copyAcross(module.outputEventsTemplate);
		wclap_process wProcess{
			.steady_time=process->steady_time,
			.frames_count=process->frames_count,
			.transport={0},
			.audio_inputs={0},
			.audio_outputs={0},
			.audio_inputs_count=process->audio_inputs_count,
			.audio_outputs_count=process->audio_outputs_count,
			.in_events=inEvents,
			.out_events=outEvents
		};
		if (process->transport) {
			wProcess.transport = scoped.copyAcross(*(wclap_event_transport *)process->transport);
		}
		// Audio buffers: everything is reserved before anything is written, so nothing is written through a failed
		// reservation
		auto translateBuffer = [&](const clap_audio_buffer &buffer, Pointer<const wclap_audio_buffer> wBufferPtr){
			wclap_audio_buffer wBuffer{
				.data32={0},
				.data64={0},
				.channel_count=buffer.channel_count,
				.latency=buffer.latency,
				.constant_mask=buffer.constant_mask
			};
			if (buffer.data32) wBuffer.data32 = scoped.template array<Pointer<float>>(wBuffer.channel_count);
			if (buffer.data64) wBuffer.data64 = scoped.template array<Pointer<double>>(wBuffer.channel_count);
			for (uint32_t c = 0; c < wBuffer.channel_count && !scoped.overflow; ++c) {
				if (buffer.data32) {
					auto array = scoped.template array<float>(wProcess.frames_count);
					if (scoped.overflow) break;
					audioThread->setArray(array, buffer.data32[c], wProcess.frames_count);
					audioThread->set(wBuffer.data32, array, c);
				}
				if (buffer.data64) {
					auto array = scoped.template array<double>(wProcess.frames_count);
					if (scoped.overflow) break;
					audioThread->setArray(array, buffer.data64[c], wProcess.frames_count);
					audioThread->set(wBuffer.data64, array, c);
				}
			}
			if (!scoped.overflow) audioThread->set(wBufferPtr.template cast<wclap_audio_buffer>(), wBuffer);
		};
		wProcess.audio_inputs = scoped.template array<const wclap_audio_buffer>(wProcess.audio_inputs_count);
		wProcess.audio_outputs = scoped.template array<wclap_audio_buffer>(wProcess.audio_outputs_count);
		for (uint32_t portIndex = 0; portIndex < wProcess.audio_inputs_count && !scoped.overflow; ++portIndex) {
			translateBuffer(process->audio_inputs[portIndex], wProcess.audio_inputs + portIndex);
		}
		for (uint32_t portIndex = 0; portIndex < wProcess.audio_outputs_count && !scoped.overflow; ++portIndex) {
			translateBuffer(process->audio_outputs[portIndex], wProcess.audio_outputs + portIndex);
		}
		auto processPtr = scoped.copyAcross(wProcess);
		if (scoped.overflow) { // bigger than activate said (more frames, ports or channels): never grow here
			skipBlock(process);
			return CLAP_PROCESS_CONTINUE;
		}
		module.setPlugin(inEvents, pluginListIndex);
		module.setPlugin(outEvents, pluginListIndex);

		// Input events last: what doesn't fit is dropped, and the block still runs
		inputEvents.resize(0); // shrinking: no allocation
		for (size_t offset = 0; offset < carriedSize;) { // events of skipped blocks first (time 0)
			auto *event = reinterpret_cast<const clap_event_header *>(carriedEvents.data() + offset);
			tryCopyInputEvent(scoped, event);
			offset += (event->size + 7) & ~size_t(7);
		}
		carriedSize = 0;
		auto *eventsIn = process->in_events;
		const uint32_t count = eventsIn->size(eventsIn);
		for (uint32_t i = 0; i < count; ++i) {
			tryCopyInputEvent(scoped, eventsIn->get(eventsIn, i));
		}
		const auto resultCode = [&] {
			EventsTurn turn{*this, process->out_events};
			return audioProcess(ptr, processPtr);
		}();
		for (uint32_t portIndex = 0; portIndex < wProcess.audio_outputs_count; ++portIndex) {
			auto &buffer = process->audio_outputs[portIndex];
			auto wBuffer = audioThread->get(wProcess.audio_outputs, portIndex);
			if (buffer.data32) {
				for (uint32_t c = 0; c < buffer.channel_count; ++c) {
					Pointer<float> channelPtr = audioThread->get(wBuffer.data32, c);
					audioThread->getArray(channelPtr, buffer.data32[c], wProcess.frames_count);
					checkBuffers(buffer.data32[c], wProcess.frames_count);
				}
			}
			if (buffer.data64) {
				for (uint32_t c = 0; c < buffer.channel_count; ++c) {
					Pointer<double> channelPtr = audioThread->get(wBuffer.data64, c);
					audioThread->getArray(channelPtr, buffer.data64[c], wProcess.frames_count);
					checkBuffers(buffer.data64[c], wProcess.frames_count);
				}
			}
		}
		return resultCode;
	}

	template<class S>
	void checkBuffers(S *buffer, size_t length) {
		static constexpr S limit = 100;
		for (size_t i = 0; i < length; ++i) {
			auto a = std::abs(buffer[i]);
			if (!(a < limit)) buffer[i] = 0;
		}
	}

	void pluginOnMainThread() {
		mainThread->call(ptr[&wclap_plugin::on_main_thread], ptr);
	}

	const void * pluginGetExtension(const char *pluginExtId) {
		bool didAsk = false; // see findAudioExtensions()
		for (const auto *id : {CLAP_EXT_PARAMS, CLAP_EXT_TAIL, CLAP_EXT_THREAD_POOL, CLAP_EXT_AUDIO_PORTS_ACTIVATION}) {
			if (std::strcmp(pluginExtId, id)) continue;
			if (!isFound(id)) return nullptr;
			didAsk = true;
		}
		auto scoped = module.arenaPool.scoped();
		Pointer<const void> wclapExt{0};
		if (!didAsk) wclapExt = mainThread->call(ptr[&wclap_plugin::get_extension], ptr, scoped.writeString(pluginExtId));
		// clap.gui is ours to provide (PageGui hosts the WCLAP's page): a WCLAP may offer only the webview extension
#ifdef __linux__
		const bool ours = !std::strcmp(pluginExtId, CLAP_EXT_GUI) || !std::strcmp(pluginExtId, CLAP_EXT_TIMER_SUPPORT);
#else
		const bool ours = !std::strcmp(pluginExtId, CLAP_EXT_GUI);
#endif
		if (!wclapExt && !ours && !didAsk) return nullptr;
		
		if (!std::strcmp(pluginExtId, CLAP_EXT_AMBISONIC)) {
			ambisonicExt = wclapExt.cast<const wclap_plugin_ambisonic>();
			static const clap_plugin_ambisonic ext{
				.is_config_supported=clapPluginMethod<&Plugin::ambisonic_is_config_supported>(),
				.get_config=clapPluginMethod<&Plugin::ambisonic_get_config>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_AUDIO_PORTS_ACTIVATION)) {
			static const clap_plugin_audio_ports_activation ext{
				.can_activate_while_processing=clapPluginMethod<&Plugin::audioPortsActivation_can_activate_while_processing>(),
				.set_active=clapPluginMethod<&Plugin::audioPortsActivation_set_active>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_AUDIO_PORTS_CONFIG)) {
			audioPortsConfigExt = wclapExt.cast<const wclap_plugin_audio_ports_config>();
			static const clap_plugin_audio_ports_config ext{
				.count=clapPluginMethod<&Plugin::audioPortsConfig_count>(),
				.get=clapPluginMethod<&Plugin::audioPortsConfig_get>(),
				.select=clapPluginMethod<&Plugin::audioPortsConfig_select>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_AUDIO_PORTS_CONFIG_INFO)) {
			audioPortsConfigInfoExt = wclapExt.cast<const wclap_plugin_audio_ports_config_info>();
			static const clap_plugin_audio_ports_config_info ext{
				.current_config=clapPluginMethod<&Plugin::audioPortsConfigInfo_current_config>(),
				.get=clapPluginMethod<&Plugin::audioPortsConfigInfo_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_AUDIO_PORTS)) {
			audioPortsExt = wclapExt.cast<const wclap_plugin_audio_ports>();
			static const clap_plugin_audio_ports ext{
				.count=clapPluginMethod<&Plugin::audioPorts_count>(),
				.get=clapPluginMethod<&Plugin::audioPorts_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS)) {
			configurableAudioPortsExt = wclapExt.cast<const wclap_plugin_configurable_audio_ports>();
			static const clap_plugin_configurable_audio_ports ext{
				.can_apply_configuration=clapPluginMethod<&Plugin::configurableAudioPorts_can_apply_configuration>(),
				.apply_configuration=clapPluginMethod<&Plugin::configurableAudioPorts_apply_configuration>(),
			};
			return &ext;
		// TODO: context-menu (CLAP_EXT_CONTEXT_MENU)
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_GUI)) {
			static const clap_plugin_gui ext{
				.is_api_supported=clapPluginMethod<&Plugin::gui_is_api_supported>(),
				.get_preferred_api=clapPluginMethod<&Plugin::gui_get_preferred_api>(),
				.create=clapPluginMethod<&Plugin::gui_create>(),
				.destroy=clapPluginMethod<&Plugin::gui_destroy>(),
				.set_scale=clapPluginMethod<&Plugin::gui_set_scale>(),
				.get_size=clapPluginMethod<&Plugin::gui_get_size>(),
				.can_resize=clapPluginMethod<&Plugin::gui_can_resize>(),
				.get_resize_hints=clapPluginMethod<&Plugin::gui_get_resize_hints>(),
				.adjust_size=clapPluginMethod<&Plugin::gui_adjust_size>(),
				.set_size=clapPluginMethod<&Plugin::gui_set_size>(),
				.set_parent=clapPluginMethod<&Plugin::gui_set_parent>(),
				.set_transient=clapPluginMethod<&Plugin::gui_set_transient>(),
				.suggest_title=clapPluginMethod<&Plugin::gui_suggest_title>(),
				.show=clapPluginMethod<&Plugin::gui_show>(),
				.hide=clapPluginMethod<&Plugin::gui_hide>(),
			};
			guiExt = wclapExt.cast<const wclap_plugin_gui>(); // optional: a WCLAP may implement only clap.webview
			if (!webviewExt) {
				auto webviewIdPtr = scoped.writeString(CLAP_EXT_WEBVIEW);
				webviewExt = mainThread->call(ptr[&wclap_plugin::get_extension], ptr, webviewIdPtr).cast<const wclap_plugin_webview>();
			}
			return webviewExt ? &ext : nullptr; // the GUI is the WCLAP's webview page: no webview, no GUI
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_LATENCY)) {
			latencyExt = wclapExt.cast<const wclap_plugin_latency>();
			static const clap_plugin_latency ext{
				.get=clapPluginMethod<&Plugin::latency_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_NOTE_NAME)) {
			noteNameExt = wclapExt.cast<const wclap_plugin_note_name>();
			static const clap_plugin_note_name ext{
				.count=clapPluginMethod<&Plugin::noteName_count>(),
				.get=clapPluginMethod<&Plugin::noteName_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_NOTE_PORTS)) {
			notePortsExt = wclapExt.cast<const wclap_plugin_note_ports>();
			static const clap_plugin_note_ports ext{
				.count=clapPluginMethod<&Plugin::notePorts_count>(),
				.get=clapPluginMethod<&Plugin::notePorts_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_PARAM_INDICATION)) {
			paramIndicationExt = wclapExt.cast<const wclap_plugin_param_indication>();
			static const clap_plugin_param_indication ext{
				.set_mapping=clapPluginMethod<&Plugin::paramIndication_set_mapping>(),
				.set_automation=clapPluginMethod<&Plugin::paramIndication_set_automation>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_PARAMS)) {
			static const clap_plugin_params ext{
				.count=clapPluginMethod<&Plugin::params_count>(),
				.get_info=clapPluginMethod<&Plugin::params_get_info>(),
				.get_value=clapPluginMethod<&Plugin::params_get_value>(),
				.value_to_text=clapPluginMethod<&Plugin::params_value_to_text>(),
				.text_to_value=clapPluginMethod<&Plugin::params_text_to_value>(),
				.flush=clapPluginMethod<&Plugin::params_flush>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_PRESET_LOAD)) {
			presetLoadExt = wclapExt.cast<const wclap_plugin_preset_load>();
			static const clap_plugin_preset_load ext{
				.from_location=clapPluginMethod<&Plugin::presetLoad_from_location>(),
			};
			return &ext;
		// skipping posix-fd-support
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_REMOTE_CONTROLS)) {
			remoteControlsExt = wclapExt.cast<const wclap_plugin_remote_controls>();
			static const clap_plugin_remote_controls ext{
				.count=clapPluginMethod<&Plugin::remoteControls_count>(),
				.get=clapPluginMethod<&Plugin::remoteControls_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_RENDER)) {
			renderExt = wclapExt.cast<const wclap_plugin_render>();
			static const clap_plugin_render ext{
				.has_hard_realtime_requirement=clapPluginMethod<&Plugin::render_has_hard_realtime_requirement>(),
				.set=clapPluginMethod<&Plugin::render_set>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_STATE_CONTEXT)) {
			stateContextExt = wclapExt.cast<const wclap_plugin_state_context>();
			static const clap_plugin_state_context ext{
				.save=clapPluginMethod<&Plugin::stateContext_save>(),
				.load=clapPluginMethod<&Plugin::stateContext_load>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_STATE)) {
			stateExt = wclapExt.cast<const wclap_plugin_state>();
			static const clap_plugin_state ext{
				.save=clapPluginMethod<&Plugin::state_save>(),
				.load=clapPluginMethod<&Plugin::state_load>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_SURROUND)) {
			surroundExt = wclapExt.cast<const wclap_plugin_surround>();
			static const clap_plugin_surround ext{
				.is_channel_mask_supported=clapPluginMethod<&Plugin::surround_is_channel_mask_supported>(),
				.get_channel_map=clapPluginMethod<&Plugin::surround_get_channel_map>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_TAIL)) {
			static const clap_plugin_tail ext{
				.get=clapPluginMethod<&Plugin::tail_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_THREAD_POOL)) {
			static const clap_plugin_thread_pool ext{
				.exec=clapPluginMethod<&Plugin::threadPool_exec>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_TIMER_SUPPORT)) {
			timerSupportExt = wclapExt.cast<const wclap_plugin_timer_support>();
			static const clap_plugin_timer_support ext{
				.on_timer=clapPluginMethod<&Plugin::timerSupport_on_timer>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_TRACK_INFO)) {
			trackInfoExt = wclapExt.cast<const wclap_plugin_track_info>();
			static const clap_plugin_track_info ext{
				.changed=clapPluginMethod<&Plugin::trackInfo_changed>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_VOICE_INFO)) {
			voiceInfoExt = wclapExt.cast<const wclap_plugin_voice_info>();
			static const clap_plugin_voice_info ext{
				.get=clapPluginMethod<&Plugin::voiceInfo_get>(),
			};
			return &ext;
		} else if (!std::strcmp(pluginExtId, CLAP_EXT_WEBVIEW)) {
			webviewExt = wclapExt.cast<const wclap_plugin_webview>();
			static const clap_plugin_webview ext{
				.get_uri=clapPluginMethod<&Plugin::webview_get_uri>(),
				.get_resource=clapPluginMethod<&Plugin::webview_get_resource>(),
				.receive=clapPluginMethod<&Plugin::webview_receive>()
			};
			return &ext;
		}
		LOG_EXPR(pluginExtId);
		return nullptr;
	}

	const char * translateWclapPortType(Instance &instance, Pointer<const char> portType) {
		auto wclapPortType = mainThread->getString(portType, 16);
		if (wclapPortType == CLAP_PORT_MONO) {
			return CLAP_PORT_MONO;
		} else if (wclapPortType == CLAP_PORT_STEREO) {
			return CLAP_PORT_STEREO;
		} else if (wclapPortType == CLAP_PORT_SURROUND) {
			return CLAP_PORT_SURROUND;
		} else if (wclapPortType == CLAP_PORT_AMBISONIC) {
			return CLAP_PORT_AMBISONIC;
		}
		return "(unknown WCLAP port type)";
	}
	// Always ends in a zero
	template<size_t size>
	static void copyText(char (&to)[size], const char (&from)[size]) {
		std::memcpy(to, from, size);
		to[size - 1] = 0;
	}
	template<typename V>
	void copy(V *to, V *from, size_t count) {
		for (size_t i = 0; i < count; ++i) to[i] = from[i];
	}

	Extension<wclap_plugin_ambisonic> ambisonicExt;
	bool ambisonic_is_config_supported(const clap_ambisonic_config_t *config) {
		auto scoped = module.arenaPool.scoped();
		auto configPtr = scoped.copyAcross(wclap_ambisonic_config{config->ordering, config->normalization});
		return mainThread->call(ambisonicExt[&wclap_plugin_ambisonic::is_config_supported], ptr, configPtr);
	}
	bool ambisonic_get_config(bool isInput, uint32_t portIndex, clap_ambisonic_config_t *config) {
		auto scoped = module.arenaPool.scoped();
		auto configPtr = scoped.reserveBlank<wclap_ambisonic_config>();
		if (!mainThread->call(ambisonicExt[&wclap_plugin_ambisonic::get_config], ptr, isInput, portIndex, configPtr)) {
			return false;
		}
		auto wConfig = scoped.instance.get(configPtr);
		*config = {.ordering=wConfig.ordering, .normalization=wConfig.normalization};
		return true;
	}

	Extension<wclap_plugin_audio_ports_activation> audioPortsActivationExt;
	bool audioPortsActivation_can_activate_while_processing() {
		return mainThread->call(audioPortsActivationExt[&wclap_plugin_audio_ports_activation::can_activate_while_processing], ptr);
	}
	bool audioPortsActivation_set_active(bool is_input, uint32_t port_index, bool is_active, uint32_t sample_size) {
		return portSetActive(ptr, is_input, port_index, is_active, sample_size);
	}
	
	Extension<wclap_plugin_audio_ports_config> audioPortsConfigExt;
	uint32_t audioPortsConfig_count() {
		return mainThread->call(audioPortsConfigExt[&wclap_plugin_audio_ports_config::count], ptr);
	}
	bool audioPortsConfig_get(uint32_t index, clap_audio_ports_config *config) {
		auto scoped = module.arenaPool.scoped();
		auto configPtr = scoped.reserveBlank<wclap_audio_ports_config>();
		if (!mainThread->call(audioPortsConfigExt[&wclap_plugin_audio_ports_config::get], ptr, index, configPtr)) return false;
		auto wConfig = scoped.instance.get(configPtr);
		*config = clap_audio_ports_config{
			.id=wConfig.id,
			.name={},
			.input_port_count=wConfig.input_port_count,
			.output_port_count=wConfig.output_port_count,
			.has_main_input=wConfig.has_main_input,
			.main_input_channel_count=wConfig.main_input_channel_count,
			.main_input_port_type=translateWclapPortType(scoped.instance, wConfig.main_input_port_type),
			.has_main_output=wConfig.has_main_output,
			.main_output_channel_count=wConfig.main_output_channel_count,
			.main_output_port_type=translateWclapPortType(scoped.instance, wConfig.main_output_port_type),
		};
		copyText(config->name, wConfig.name);
		return true;
	}
	bool audioPortsConfig_select(uint32_t config_id) {
		return mainThread->call(audioPortsConfigExt[&wclap_plugin_audio_ports_config::select], ptr, config_id);
	}

	Extension<wclap_plugin_audio_ports_config_info> audioPortsConfigInfoExt;
	uint32_t audioPortsConfigInfo_current_config() {
		return mainThread->call(audioPortsConfigInfoExt[&wclap_plugin_audio_ports_config_info::current_config], ptr);
	}
	bool audioPortsConfigInfo_get(uint32_t config_id, uint32_t index, bool isInput, clap_audio_port_info *info) {
		auto scoped = module.arenaPool.scoped();
		auto infoPtr = scoped.reserveBlank<wclap_audio_port_info>();
		if (!mainThread->call(audioPortsConfigInfoExt[&wclap_plugin_audio_ports_config_info::get], ptr, config_id, index, isInput, infoPtr)) return false;
		wclap_audio_port_info wclapInfo = mainThread->get(infoPtr);
		
		*info = clap_audio_port_info{
			.id=wclapInfo.id,
			.name="",
			.flags=wclapInfo.flags,
			.channel_count=wclapInfo.channel_count,
			.port_type=translateWclapPortType(*mainThread, wclapInfo.port_type),
			.in_place_pair=wclapInfo.in_place_pair
		};
		copyText(info->name, wclapInfo.name);
		return true;
	}

	Extension<wclap_plugin_audio_ports> audioPortsExt;
	uint32_t audioPorts_count(bool isInput) {
		return mainThread->call(audioPortsExt[&wclap_plugin_audio_ports::count], ptr, isInput);
	}
	bool audioPorts_get(uint32_t index, bool isInput, clap_audio_port_info *info) {
		auto scoped = module.arenaPool.scoped();
		auto infoPtr = scoped.reserveBlank<wclap_audio_port_info>();
		auto result = mainThread->call(audioPortsExt[&wclap_plugin_audio_ports::get], ptr, index, isInput, infoPtr);
		wclap_audio_port_info wclapInfo = mainThread->get(infoPtr);
		
		*info = clap_audio_port_info{
			.id=wclapInfo.id,
			.name="",
			.flags=wclapInfo.flags,
			.channel_count=wclapInfo.channel_count,
			.port_type=translateWclapPortType(*mainThread, wclapInfo.port_type),
			.in_place_pair=wclapInfo.in_place_pair
		};
		copyText(info->name, wclapInfo.name);
		return result;
	}

	Extension<wclap_plugin_configurable_audio_ports> configurableAudioPortsExt;
	// Both methods have the same shape, but one actually applies the changes
	template<bool applyChanges>
	bool configurableAudioPorts_method(const clap_audio_port_configuration_request *requests, uint32_t request_count) {
		auto scoped = module.arenaPool.scoped();
		auto requestsPtr = scoped.array<wclap_audio_port_configuration_request>(request_count);
		for (size_t i = 0; i < request_count; ++i) {
			auto &request = requests[i];
			wclap_audio_port_configuration_request wRequest{
				.is_input=request.is_input,
				.port_index=request.port_index,
				.channel_count=request.channel_count,
				.port_type=module.translatePortType(request.port_type),
				.port_details={0}
			};
			if (request.port_type && request.port_details && !std::strcmp(request.port_type, CLAP_PORT_SURROUND)) {
				auto channelMapPtr = scoped.array<uint8_t>(request.channel_count);
				scoped.instance.setArray(channelMapPtr, (const uint8_t *)request.port_details, request.channel_count);
				wRequest.port_details = channelMapPtr.cast<const void>();
			} else if (request.port_type && request.port_details && !std::strcmp(request.port_type, CLAP_PORT_AMBISONIC)) {
				auto &info = *(const clap_ambisonic_config *)request.port_details;
				auto infoPtr = scoped.copyAcross(wclap_ambisonic_config{info.ordering, info.normalization});
				wRequest.port_details = infoPtr.cast<const void>();
			}
			scoped.instance.set(requestsPtr + i, wRequest);
		}
		if (applyChanges) {
			return mainThread->call(configurableAudioPortsExt[&wclap_plugin_configurable_audio_ports::apply_configuration], ptr, requestsPtr, request_count);
		} else {
			return mainThread->call(configurableAudioPortsExt[&wclap_plugin_configurable_audio_ports::can_apply_configuration], ptr, requestsPtr, request_count);
		}
	}
	bool configurableAudioPorts_can_apply_configuration(const clap_audio_port_configuration_request *requests, uint32_t request_count) {
		return configurableAudioPorts_method<false>(requests, request_count);
	}
	bool configurableAudioPorts_apply_configuration(const clap_audio_port_configuration_request *requests, uint32_t request_count) {
		return configurableAudioPorts_method<true>(requests, request_count);
	}
	
	Extension<wclap_plugin_gui> guiExt;
	static constexpr int32_t kLongestPageStart = 16*1024*1024; // it may be a whole page (data:)
	std::string pageStart() {
		std::string uri(2048, 0);
		auto length = webview_get_uri(uri.data(), uint32_t(uri.size()));
		if (length > kLongestPageStart) return {};
		if (length > int32_t(uri.size())) { // cut off
			uri.resize(size_t(length));
			length = webview_get_uri(uri.data(), uint32_t(uri.size()));
		}
		if (length <= 0 || length > int32_t(uri.size())) return {};
		return uri.c_str();
	}
	std::optional<wclap_bridge::PageResource> pageFile(const std::string &path) {
		wclap_bridge::PageResource resource;
		char mime[256] = "";
		const clap_ostream stream{&resource.data, [](const clap_ostream *s, const void *buffer, uint64_t size) {
			auto &data = *static_cast<std::vector<unsigned char> *>(s->ctx);
			auto *bytes = static_cast<const unsigned char *>(buffer);
			data.insert(data.end(), bytes, bytes + size);
			return int64_t(size);
		}};
		if (!webview_get_resource(path.c_str(), mime, sizeof(mime), &stream)) return {};
		mime[sizeof(mime) - 1] = 0;
		resource.mimeType = mime;
		return resource;
	}
	// Linux: a host without GTK's event loop runs it from a timer
	clap_id pagePump = CLAP_INVALID_ID;
	void startPagePump() {
#ifdef __linux__
		if (pagePump != CLAP_INVALID_ID || !hostTimerSupport || !pageGui.isOpen()) return;
		if (!hostTimerSupport->register_timer(host, 16, &pagePump)) pagePump = CLAP_INVALID_ID;
#endif
	}
	void stopPagePump() {
		if (pagePump != CLAP_INVALID_ID) hostTimerSupport->unregister_timer(host, pagePump);
		pagePump = CLAP_INVALID_ID;
	}
	bool gui_is_api_supported(const char *api, bool isFloating) {
		return pageGui.isApiSupported(api, isFloating);
	}
	bool gui_get_preferred_api(const char **api, bool *isFloating) {
		return pageGui.getPreferredApi(api, isFloating);
	}
	bool wclapGuiCreated = false; // only call the WCLAP's gui methods between a successful create() and destroy()
	bool gui_create(const char *api, bool isFloating) {
		wclap_bridge::PageOptions page;
		page.pluginId = clapPlugin.desc->id;
		if (clapPlugin.desc->name) page.pluginName = clapPlugin.desc->name;
		const auto &prefix = wclap_bridge::pluginIdPrefix; // the host's, not the plugin's
		if (page.pluginId.compare(0, prefix.size(), prefix) == 0) page.pluginId.erase(0, prefix.size());
		page.start = pageStart();
		if (page.start.empty()) return false;
		page.fetch = [this](const std::string &path) { return pageFile(path); };
		page.receive = [this](const unsigned char *data, size_t size) { webview_receive(data, uint32_t(size)); };
		page.crossOriginIsolated = wclap_bridge::pagesIsolated;
		if (!pageGui.create(api, isFloating, std::move(page))) return false;
		startPagePump();
		if (guiExt) {
			// Create a webview GUI in the WCLAP, but continue whether it succeeds or not
			auto scoped = module.arenaPool.scoped();
			auto str = scoped.writeString(CLAP_WINDOW_API_WEBVIEW);
			wclapGuiCreated = mainThread->call(guiExt[&wclap_plugin_gui::create], ptr, str, isFloating);
		}
		return true;
	}
	void gui_destroy() {
		if (guiExt && wclapGuiCreated) {
			mainThread->call(guiExt[&wclap_plugin_gui::destroy], ptr);
		}
		wclapGuiCreated = false;
		stopPagePump();
		pageGui.destroy();
	}
	bool gui_set_scale(double scale) {
		return false; // a page has a scale of its own, from the system
	}
	bool gui_get_size(uint32_t *w, uint32_t *h) {
		if (guiExt && wclapGuiCreated) {
			auto scoped = module.arenaPool.scoped();
			auto wPtr = scoped.copyAcross(uint32_t(0));
			auto hPtr = scoped.copyAcross(uint32_t(0));
			if (mainThread->call(guiExt[&wclap_plugin_gui::get_size], ptr, wPtr, hPtr)) {
				*w = mainThread->get(wPtr);
				*h = mainThread->get(hPtr);
				pageGui.setSize(*w, *h);
				return true;
			}
		}
		return pageGui.getSize(w, h);
	}
	bool gui_can_resize() {
		if (guiExt && wclapGuiCreated) {
			return mainThread->call(guiExt[&wclap_plugin_gui::can_resize], ptr);
		}
		return true;
	}
	bool gui_get_resize_hints(clap_gui_resize_hints *hints) {
		if (guiExt && wclapGuiCreated) {
			auto scoped = module.arenaPool.scoped();
			auto hintsPtr = scoped.copyAcross(wclap_gui_resize_hints{});
			if (mainThread->call(guiExt[&wclap_plugin_gui::get_resize_hints], ptr, hintsPtr)) {
				auto wHints = mainThread->get(hintsPtr);
				*hints = *(clap_gui_resize_hints *)&wHints; // struct translates directly
				return true;
			}
		}
		return pageGui.getResizeHints(hints);
	}
	bool gui_adjust_size(uint32_t *w, uint32_t *h) {
		if (guiExt && wclapGuiCreated) {
			auto scoped = module.arenaPool.scoped();
			auto wPtr = scoped.copyAcross(*w);
			auto hPtr = scoped.copyAcross(*h);
			if (mainThread->call(guiExt[&wclap_plugin_gui::adjust_size], ptr, wPtr, hPtr)) {
				*w = mainThread->get(wPtr);
				*h = mainThread->get(hPtr);
				return true;
			}
		}
		return true; // any size
	}
	bool gui_set_size(uint32_t w, uint32_t h) {
		if (guiExt && wclapGuiCreated) {
			mainThread->call(guiExt[&wclap_plugin_gui::set_size], ptr, w, h);
		}
		return pageGui.setSize(w, h);
	}
	bool gui_set_parent(const clap_window *window) {
		return pageGui.setParent(window);
	}
	bool gui_set_transient(const clap_window *window) {
		return false; // for floating windows
	}
	void gui_suggest_title(const char *title) {
		if (guiExt && wclapGuiCreated) {
			auto scoped = module.arenaPool.scoped();
			auto titlePtr = scoped.writeString(title);
			mainThread->call(guiExt[&wclap_plugin_gui::suggest_title], ptr, titlePtr);
		}
	}
	bool gui_show() {
		if (guiExt && wclapGuiCreated) {
			mainThread->call(guiExt[&wclap_plugin_gui::show], ptr);
		}
		return pageGui.setVisible(true);
	}
	bool gui_hide() {
		if (guiExt && wclapGuiCreated) {
			mainThread->call(guiExt[&wclap_plugin_gui::hide], ptr);
		}
		return pageGui.setVisible(false);
	}

	Extension<wclap_plugin_latency> latencyExt;
	uint32_t latency_get() {
		return mainThread->call(latencyExt[&wclap_plugin_latency::get], ptr);
	}

	Extension<wclap_plugin_note_name> noteNameExt;
	uint32_t noteName_count() {
		return mainThread->call(noteNameExt[&wclap_plugin_note_name::count], ptr);
	}
	bool noteName_get(uint32_t index, clap_note_name *note_name) {
		auto scoped = module.arenaPool.scoped();
		auto namePtr = scoped.reserveBlank<wclap_note_name>();
		if (!mainThread->call(noteNameExt[&wclap_plugin_note_name::get], ptr, index, namePtr)) return false;
		auto wName = scoped.instance.get(namePtr);
		*note_name = clap_note_name{
			.name={},
			.port=wName.port,
			.key=wName.key,
			.channel=wName.channel
		};
		copyText(note_name->name, wName.name);
		return true;
	}

	Extension<wclap_plugin_note_ports> notePortsExt;
	uint32_t notePorts_count(bool isInput) {
		return mainThread->call(notePortsExt[&wclap_plugin_note_ports::count], ptr, isInput);
	}
	bool notePorts_get(uint32_t index, bool isInput, clap_note_port_info *info) {
		auto scoped = module.arenaPool.scoped();
		auto infoPtr = scoped.copyAcross(wclap_note_port_info{});
		auto result = mainThread->call(notePortsExt[&wclap_plugin_note_ports::get], ptr, index, isInput, infoPtr);
		wclap_note_port_info wclapInfo = mainThread->get(infoPtr);
		
		*info = clap_note_port_info{
			.id=wclapInfo.id,
			.supported_dialects=wclapInfo.supported_dialects,
			.preferred_dialect=wclapInfo.preferred_dialect,
			.name="",
		};
		copyText(info->name, wclapInfo.name);
		return result;
	}

	Extension<wclap_plugin_param_indication> paramIndicationExt;
	void paramIndication_set_mapping(uint32_t param_id, bool has_mapping, const clap_color *color, const char *label, const char *description) {
		auto scoped = module.arenaPool.scoped();
		Pointer<wclap_color> colorPtr{0};
		if (color) colorPtr = scoped.copyAcross(wclap_color{color->alpha, color->red, color->green, color->blue});
		Pointer<const char> labelPtr{0}, descriptionPtr{0};
		if (label) labelPtr = scoped.writeString(label);
		if (description) descriptionPtr = scoped.writeString(description);
		return mainThread->call(paramIndicationExt[&wclap_plugin_param_indication::set_mapping], ptr, param_id, has_mapping, colorPtr, labelPtr, descriptionPtr);
	}
	void paramIndication_set_automation(uint32_t param_id, uint32_t automation_state, const clap_color *color) {
		auto scoped = module.arenaPool.scoped();
		Pointer<wclap_color> colorPtr{0};
		if (color) colorPtr = scoped.copyAcross(wclap_color{color->alpha, color->red, color->green, color->blue});
		return mainThread->call(paramIndicationExt[&wclap_plugin_param_indication::set_automation], ptr, param_id, automation_state, colorPtr);
	}

	Extension<wclap_plugin_params> paramsExt;
	uint32_t params_count() {
		return mainThread->call(paramsExt[&wclap_plugin_params::count], ptr);
	}
	bool params_get_info(uint32_t index, clap_param_info *info) {
		auto scoped = module.arenaPool.scoped();
		auto infoPtr = scoped.copyAcross(wclap_param_info{});
		auto result = mainThread->call(paramsExt[&wclap_plugin_params::get_info], ptr, index, infoPtr);
		auto wclapInfo = mainThread->get(infoPtr);
		
		void *cookie = nullptr;
		// Store cookie, assuming host pointer size is larger enough (which is almost certainly true)
		if constexpr (sizeof(cookie) >= sizeof(wclapInfo.cookie)) {
			cookie = (void *)size_t(wclapInfo.cookie.wasmPointer);
		}
		
		*info = clap_param_info{
			.id=wclapInfo.id,
			.flags=wclapInfo.flags,
			.cookie=cookie,
			.name="",
			.module="",
			.min_value=wclapInfo.min_value,
			.max_value=wclapInfo.max_value,
			.default_value=wclapInfo.default_value
		};
		copyText(info->name, wclapInfo.name);
		copyText(info->module, wclapInfo.module);
		
		return result;
	}
	bool params_get_value(clap_id paramId, double *value) {
		auto scoped = module.arenaPool.scoped();
		auto valuePtr = scoped.copyAcross(0.0);
		auto result = mainThread->call(paramsExt[&wclap_plugin_params::get_value], ptr, paramId, valuePtr);
		*value = mainThread->get(valuePtr);
		return result;
	}
	bool params_value_to_text(clap_id paramId, double value, char *text, uint32_t textCapacity) {
		auto scoped = module.arenaPool.scoped();
		auto wclapText = scoped.array<char>(textCapacity);
		auto result = mainThread->call(paramsExt[&wclap_plugin_params::value_to_text], ptr, paramId, value, wclapText, textCapacity);
		if (!textCapacity) return result;
		const bool isThere = mainThread->getArray(wclapText, text, textCapacity);
		text[isThere ? textCapacity - 1 : 0] = 0;
		return result;
	}
	bool params_text_to_value(clap_id paramId, const char *text, double *value) {
		auto scoped = module.arenaPool.scoped();
		auto wclapText = scoped.writeString(text);
		auto valuePtr = scoped.copyAcross(0.0);
		auto result = mainThread->call(paramsExt[&wclap_plugin_params::text_to_value], ptr, paramId, wclapText, valuePtr);
		*value = mainThread->get(valuePtr);
		return result;
	}
	void params_flush(const clap_input_events *eventsIn, const clap_output_events *eventsOut) {
		if (audioAttached && active.load(std::memory_order_relaxed)) {
			// Active: CLAP calls this on the audio thread, instead of `process`. Run it on the audio instance, so it
			// doesn't wait for the main instance either. (Inactive: the main thread, as below; nothing processes.)
			return paramsFlushAttached(eventsIn, eventsOut);
		}
		auto scoped = arena->scoped(); // use the audio-thread arena
		auto inEvents = scoped.copyAcross(module.inputEventsTemplate);
		auto outEvents = scoped.copyAcross(module.outputEventsTemplate);
		module.setPlugin(inEvents, pluginListIndex);
		module.setPlugin(outEvents, pluginListIndex);

		std::unique_lock<std::recursive_mutex> lock{hostEventsMutex};
		// Copy across (a recognised/translatable subset of) input events
		inputEvents.resize(0);
		uint32_t count = eventsIn->size(eventsIn);
		for (uint32_t i = 0; i < count; ++i) {
			tryCopyInputEvent(scoped, eventsIn->get(eventsIn, i));
		}
		EventsTurn turn{*this, eventsOut};
		mainFlush(ptr, inEvents, outEvents);
	}
	void paramsFlushAttached(const clap_input_events *eventsIn, const clap_output_events *eventsOut) {
		if (eventsInUse.exchange(true, std::memory_order_acquire)) { // `process` at the same time: CLAP forbids it
			wclap_bridge::audioSkippedFlushes.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto &scoped = audioArena;
		scoped.reset();
		auto inEvents = scoped.copyAcross(module.inputEventsTemplate);
		auto outEvents = scoped.copyAcross(module.outputEventsTemplate);
		if (scoped.overflow) { // only if activate failed to reserve it, which fails activation
			eventsInUse.store(false, std::memory_order_release);
			return;
		}
		module.setPlugin(inEvents, pluginListIndex);
		module.setPlugin(outEvents, pluginListIndex);
		inputEvents.resize(0);
		uint32_t count = eventsIn->size(eventsIn);
		for (uint32_t i = 0; i < count; ++i) {
			tryCopyInputEvent(scoped, eventsIn->get(eventsIn, i));
		}
		{
			EventsTurn turn{*this, eventsOut};
			audioFlush(ptr, inEvents, outEvents);
		}
		eventsInUse.store(false, std::memory_order_release);
	}

	Extension<wclap_plugin_preset_load> presetLoadExt;
	bool presetLoad_from_location(uint32_t location_kind, const char *location, const char *load_key) {
		auto scoped = module.arenaPool.scoped();
		Pointer<const char> locationPtr{0}, loadKeyPtr{0};
		if (location) locationPtr = scoped.writeString(location);
		if (load_key) loadKeyPtr = scoped.writeString(load_key);
		return mainThread->call(presetLoadExt[&wclap_plugin_preset_load::from_location], ptr, location_kind, locationPtr, loadKeyPtr);
	}

	Extension<wclap_plugin_remote_controls> remoteControlsExt;
	uint32_t remoteControls_count() {
		return mainThread->call(remoteControlsExt[&wclap_plugin_remote_controls::count], ptr);
	}
	bool remoteControls_get(uint32_t page_index, clap_remote_controls_page *page) {
		auto scoped = module.arenaPool.scoped();
		auto pagePtr = scoped.reserveBlank<wclap_remote_controls_page>();
		if (!mainThread->call(remoteControlsExt[&wclap_plugin_remote_controls::get], ptr, page_index, pagePtr)) return false;
		auto wPage = mainThread->get(pagePtr);
		*page = clap_remote_controls_page{
			.section_name={},
			.page_id=wPage.page_id,
			.page_name={},
			.param_ids={},
			.is_for_preset=wPage.is_for_preset
		};
		copyText(page->section_name, wPage.section_name);
		copyText(page->page_name, wPage.page_name);
		copy(page->param_ids, wPage.param_ids, CLAP_REMOTE_CONTROLS_COUNT);
		return true;
	}

	Extension<wclap_plugin_render> renderExt;
	bool render_has_hard_realtime_requirement() {
		return mainThread->call(renderExt[&wclap_plugin_render::has_hard_realtime_requirement], ptr);
	}
	bool render_set(clap_plugin_render_mode mode) {
		return mainThread->call(renderExt[&wclap_plugin_render::set], ptr, mode);
	}

	Extension<wclap_plugin_state_context> stateContextExt;
	bool stateContext_save(const clap_ostream_t *stream, uint32_t context_type) {
		auto scoped = module.arenaPool.scoped(); // use any arena (main thread)
		auto streamPtr = scoped.copyAcross(module.ostreamTemplate);
		module.setPlugin(streamPtr, pluginListIndex);

		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		hostOstream = stream;
		auto result = mainThread->call(stateContextExt[&wclap_plugin_state_context::save], ptr, streamPtr, context_type);
		hostOstream = nullptr;
		return result;
	}
	bool stateContext_load(const clap_istream_t *stream, uint32_t context_type) {
		auto scoped = module.arenaPool.scoped(); // use any arena (main thread)
		auto streamPtr = scoped.copyAcross(module.istreamTemplate);
		module.setPlugin(streamPtr, pluginListIndex);

		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		hostIstream = stream;
		auto result = mainThread->call(stateContextExt[&wclap_plugin_state_context::load], ptr, streamPtr, context_type);
		hostIstream = nullptr;
		return result;
	}
	
	Extension<wclap_plugin_state> stateExt;
	bool state_save(const clap_ostream_t *stream) {
		auto scoped = module.arenaPool.scoped(); // use any arena (main thread)
		auto streamPtr = scoped.copyAcross(module.ostreamTemplate);
		module.setPlugin(streamPtr, pluginListIndex);

		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		hostOstream = stream;
		auto result = mainThread->call(stateExt[&wclap_plugin_state::save], ptr, streamPtr);
		hostOstream = nullptr;
		return result;
	}
	bool state_load(const clap_istream_t *stream) {
		auto scoped = module.arenaPool.scoped(); // use any arena (main thread)
		auto streamPtr = scoped.copyAcross(module.istreamTemplate);
		module.setPlugin(streamPtr, pluginListIndex);

		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		hostIstream = stream;
		auto result = mainThread->call(stateExt[&wclap_plugin_state::load], ptr, streamPtr);
		hostIstream = nullptr;
		return result;
	}
	
	Extension<wclap_plugin_surround> surroundExt;
	bool surround_is_channel_mask_supported(uint64_t channel_mask) {
		return mainThread->call(surroundExt[&wclap_plugin_surround::is_channel_mask_supported], ptr, channel_mask);
	}
	uint32_t surround_get_channel_map(bool is_input, uint32_t port_index, uint8_t *channel_map, uint32_t channel_map_capacity) {
		auto scoped = module.arenaPool.scoped();
		auto channelMapPtr = scoped.array<uint8_t>(channel_map_capacity);
		auto result = mainThread->call(surroundExt[&wclap_plugin_surround::get_channel_map], ptr, is_input, port_index, channelMapPtr, channel_map_capacity);
		scoped.instance.getArray(channelMapPtr, channel_map, channel_map_capacity);
		return result;
	}

	Extension<wclap_plugin_tail> tailExt;
	uint32_t tail_get() {
		return tailGet(ptr);
	}

	Extension<wclap_plugin_thread_pool> threadPoolExt;
	void threadPool_exec(uint32_t task_index) {
		auto *outer = std::exchange(poolPlugin, this);
		poolExec(ptr, task_index);
		poolPlugin = outer;
	}

	Extension<wclap_plugin_timer_support> timerSupportExt;
	void timerSupport_on_timer(clap_id timer_id) {
		if (timer_id == pagePump) return wclap_bridge::PageView::pump();
		if (!timerSupportExt) return;
		return mainThread->call(timerSupportExt[&wclap_plugin_timer_support::on_timer], ptr, timer_id);
	}

	Extension<wclap_plugin_track_info> trackInfoExt;
	void trackInfo_changed() {
		return mainThread->call(trackInfoExt[&wclap_plugin_track_info::changed], ptr);
	}

	Extension<wclap_plugin_voice_info> voiceInfoExt;
	bool voiceInfo_get(clap_voice_info *info) {
		auto scoped = module.arenaPool.scoped();
		auto infoPtr = scoped.reserveBlank<wclap_voice_info>();
		if (!mainThread->call(voiceInfoExt[&wclap_plugin_voice_info::get], ptr, infoPtr)) return false;
		auto wInfo = scoped.instance.get(infoPtr);
		*info = clap_voice_info{
			.voice_count=wInfo.voice_count,
			.voice_capacity=wInfo.voice_capacity,
			.flags=wInfo.flags
		};
		return true;
	}

	std::atomic<bool> wasFileUri = false;
	Extension<wclap_plugin_webview> webviewExt;
	int32_t webview_get_uri(char *uri, uint32_t uriCapacity) {
		auto scoped = module.arenaPool.scoped(); // use any arena (main thread)
		auto uriPtr = scoped.array<char>(uriCapacity);
		auto result = mainThread->call(webviewExt[&wclap_plugin_webview::get_uri], ptr, uriPtr, uriCapacity);
		if (!uri || result <= 0 || result > int64_t(uriCapacity)) return result;
		if (!mainThread->getArray(uriPtr, uri, uriCapacity)) return 0;
		if (uri[result - 1] != 0) {
			// Complain, but also try to fix it
			std::cerr << "WCLAP clap_plugin_webview.get_uri() length didn't include NULL terminator. Extending by 1 char." << std::endl;
			if (uint32_t(result) == uriCapacity) return result + 1; // no room for it
			uri[result++] = 0;
		}
		if (std::string_view(uri, size_t(result) - 1).substr(0, 5) == "file:") {
			wasFileUri = true;
			// Strip all but one leading `/`
			auto *path = uri + 5, *pathEnd = uri + (result - 1);
			while (path[0] == '/' && path[1] == '/') ++path;
			std::string pathStr{path, pathEnd};
			std::strncpy(uri, pathStr.c_str(), uriCapacity);
			return pathStr.size() + 1;
		}
		wasFileUri = false;
		return result;
	}
	// `requestPath` may be percent-encoded, with ?query and #hash
	bool webview_get_resource(const char *requestPath, char *mime, uint32_t mimeCapacity, const clap_ostream *ostream) {
		try { // nothing may be thrown into the host or the web view, and the page may ask for any name
			return getResource(requestPath, mime, mimeCapacity, ostream);
		} catch (const std::exception &e) {
			std::cerr << "WCLAP: couldn't serve a file: " << e.what() << std::endl;
			return false;
		}
	}
	bool getResource(const char *requestPath, char *mime, uint32_t mimeCapacity, const clap_ostream *ostream) {
		const auto path = wclap_bridge::decodePagePath(requestPath);
		if (!path || path->empty() || (*path)[0] != '/') return false; // it would leave its directory
		if (wasFileUri) return serveFile(*path, mime, mimeCapacity, ostream);
		if (webviewGetResourceFromPlugin(path->c_str(), mime, mimeCapacity, ostream)) return true;
		// Relative URIs whose resources the WCLAP doesn't provide come from its bundle (e.g. the JUCE-kit ports,
		// whose get_resource returns false: "hosts serve the bundle").
		return serveFile("/plugin.wclap" + *path, mime, mimeCapacity, ostream);
	}
	bool serveFile(const std::string &path, char *mime, uint32_t mimeCapacity, const clap_ostream *ostream) {
		auto mapped = module.instanceGroup->mapPath(path);
		if (!mapped) return false;

		if (mimeCapacity) {
			std::strncpy(mime, wclap_bridge::pageMimeType(path).c_str(), mimeCapacity - 1);
			mime[mimeCapacity - 1] = 0;
		}

		return wclap_bridge::serveBundleFile(*mapped, ostream);
	}
	bool webviewGetResourceFromPlugin(const char *path, char *mime, uint32_t mimeCapacity, const clap_ostream *ostream) {
		auto scoped = module.arenaPool.scoped();
		auto streamPtr = scoped.copyAcross(module.ostreamTemplate);
		module.setPlugin(streamPtr, pluginListIndex);
		auto pathPtr = scoped.writeString(path);
		auto mimePtr = scoped.array<char>(mimeCapacity);
		
		std::unique_lock<std::recursive_mutex> lock{hostStreamsMutex};
		hostOstream = ostream;
		auto result = mainThread->call(webviewExt[&wclap_plugin_webview::get_resource], ptr, pathPtr, mimePtr, mimeCapacity, streamPtr);
		if (mimeCapacity) {
			const bool isThere = mainThread->getArray(mimePtr, mime, mimeCapacity);
			mime[isThere ? mimeCapacity - 1 : 0] = 0;
		}
		hostOstream = nullptr;
		return result;
	}
	bool webview_receive(const void *buffer, uint32_t size) {
		auto scoped = module.arenaPool.scoped();
		auto bufferPtr = scoped.array<unsigned char>(size);
		mainThread->setArray(bufferPtr, (const unsigned char *)buffer, size);
		return mainThread->call(webviewExt[&wclap_plugin_webview::receive], ptr, bufferPtr.cast<const void>(), size);
	}
};

}; // namespace

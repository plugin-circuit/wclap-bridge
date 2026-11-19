// A threaded test WCLAP (wasm32-wasip1-threads, shared imported memory) for the audio-instance attach spike.
//
// - state load does ~50 ms of work on the main thread (a preset load), then hands the new state to the audio thread
//   through an atomic pointer (no lock)
// - process reads its input events (note on/off, parameter values) through the host's callbacks, and checks that it
//   runs as a thread of its own: its own pthread_self(), stack, thread_local and errno
// - destroy prints what it saw to stderr
//
// Built twice by build.sh: with the thread-attach shim (WITH_SHIM, attach.s), and without it.
#include <clap/clap.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef WITH_SHIM
//---- the thread-attach shim (ABI 1); wclap_thread_attach is in attach.s ----
static void *attachedThreadMain(void *arg) { return arg; } // runs only when the host detaches

__attribute__((export_name("wclap_thread_abi_version"))) int32_t wclap_thread_abi_version(void) { return 1; }

__attribute__((export_name("wclap_thread_prepare"))) pthread_t wclap_thread_prepare(size_t stackSize) {
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	if (stackSize) pthread_attr_setstacksize(&attr, stackSize);
	pthread_t thread;
	int r = pthread_create(&thread, &attr, attachedThreadMain, NULL);
	pthread_attr_destroy(&attr);
	return r ? 0 : thread;
}

__attribute__((export_name("wclap_thread_join"))) int32_t wclap_thread_join(pthread_t thread) {
	return pthread_join(thread, NULL);
}
#endif

//---- checks ----
static _Thread_local uint32_t tlMagic = 0xC1A9C1A9u; // .tdata: copied into each thread's TLS
static _Thread_local uint32_t tlBlocks = 0; // .tbss

static double nowMs(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

typedef struct {
	float gain;
	float table[4096]; // what a preset load computes
} State;

typedef struct {
	clap_plugin_t plugin;
	const clap_host_t *host;
	pthread_t mainSelf;
	uintptr_t mainSp;
	// audio thread only
	State *current;
	double phase, freq, sampleRate;
	int noteOn;
	pthread_t audioSelf;
	// main -> audio: a new state; audio -> main: the old one, to free
	_Atomic(State *) pending;
	_Atomic(State *) retired;
	// counters (read on the main thread at destroy)
	atomic_uint blocks, events, notes, paramEvents, stateSwaps, loads;
	atomic_uint badSelf, badTls, badErrno, badStack, selfChanged;
} Plugin;

static void freeRetired(Plugin *p) {
	State *old = atomic_exchange(&p->retired, NULL);
	free(old);
}

//---- clap.audio-ports / clap.note-ports ----
static uint32_t audioPortsCount(const clap_plugin_t *plugin, bool isInput) { return 1; }
static bool audioPortsGet(const clap_plugin_t *plugin, uint32_t index, bool isInput, clap_audio_port_info_t *info) {
	if (index != 0) return false;
	memset(info, 0, sizeof(*info));
	info->id = isInput ? 0 : 1;
	snprintf(info->name, sizeof(info->name), "%s", isInput ? "In" : "Out");
	info->flags = CLAP_AUDIO_PORT_IS_MAIN;
	info->channel_count = 2;
	info->port_type = CLAP_PORT_STEREO;
	info->in_place_pair = CLAP_INVALID_ID;
	return true;
}
static const clap_plugin_audio_ports_t audioPorts = {audioPortsCount, audioPortsGet};

static uint32_t notePortsCount(const clap_plugin_t *plugin, bool isInput) { return isInput ? 1 : 0; }
static bool notePortsGet(const clap_plugin_t *plugin, uint32_t index, bool isInput, clap_note_port_info_t *info) {
	if (!isInput || index != 0) return false;
	memset(info, 0, sizeof(*info));
	info->id = 0;
	info->supported_dialects = CLAP_NOTE_DIALECT_CLAP;
	info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
	snprintf(info->name, sizeof(info->name), "Notes");
	return true;
}
static const clap_plugin_note_ports_t notePorts = {notePortsCount, notePortsGet};

//---- clap.params: one gain parameter ----
static uint32_t paramsCount(const clap_plugin_t *plugin) { return 1; }
static bool paramsGetInfo(const clap_plugin_t *plugin, uint32_t index, clap_param_info_t *info) {
	if (index != 0) return false;
	memset(info, 0, sizeof(*info));
	info->id = 0;
	info->flags = CLAP_PARAM_IS_AUTOMATABLE;
	snprintf(info->name, sizeof(info->name), "Gain");
	info->min_value = 0;
	info->max_value = 1;
	info->default_value = 0.5;
	return true;
}
static bool paramsGetValue(const clap_plugin_t *plugin, clap_id id, double *value) {
	Plugin *p = plugin->plugin_data;
	if (id != 0) return false;
	*value = p->current ? p->current->gain : 0.5; // racy read of a float: fine for a test
	return true;
}
static bool paramsValueToText(const clap_plugin_t *plugin, clap_id id, double value, char *text, uint32_t size) {
	snprintf(text, size, "%.1f %%", value * 100);
	return true;
}
static bool paramsTextToValue(const clap_plugin_t *plugin, clap_id id, const char *text, double *value) {
	*value = strtod(text, NULL) / 100;
	return true;
}
static void paramsFlush(const clap_plugin_t *plugin, const clap_input_events_t *in, const clap_output_events_t *out) {}
static const clap_plugin_params_t params = {paramsCount, paramsGetInfo, paramsGetValue, paramsValueToText,
                                            paramsTextToValue, paramsFlush};

//---- clap.state ----
static bool stateSave(const clap_plugin_t *plugin, const clap_ostream_t *stream) {
	Plugin *p = plugin->plugin_data;
	float gain = p->current ? p->current->gain : 0.5f;
	uint8_t bytes[256];
	memcpy(bytes, &gain, sizeof(gain));
	for (size_t i = sizeof(gain); i < sizeof(bytes); ++i) bytes[i] = (uint8_t)i;
	return stream->write(stream, bytes, sizeof(bytes)) == (int64_t)sizeof(bytes);
}
static bool stateLoad(const clap_plugin_t *plugin, const clap_istream_t *stream) {
	Plugin *p = plugin->plugin_data;
	uint8_t bytes[256];
	if (stream->read(stream, bytes, sizeof(bytes)) != (int64_t)sizeof(bytes)) return false;
	if (pthread_self() != p->mainSelf) atomic_fetch_add(&p->badSelf, 1);
	freeRetired(p);
	State *s = malloc(sizeof(State));
	if (!s) return false;
	memcpy(&s->gain, bytes, sizeof(s->gain));
	// ~50 ms of work on the main thread (a preset load: building tables, parsing, ...), using errno and TLS as it goes
	const double t0 = nowMs();
	double x = 0.1;
	uint32_t i = 0;
	while (nowMs() - t0 < 50.0) {
		for (int k = 0; k < 1000; ++k, ++i) {
			errno = 77;
			x = sin(x + 1e-3) + 0.5;
			s->table[i % 4096] = (float)x;
		}
		if (errno != 77) atomic_fetch_add(&p->badErrno, 1);
		if (tlMagic != 0xC1A9C1A9u) atomic_fetch_add(&p->badTls, 1);
	}
	// hand it over; if the audio thread hasn't taken the previous one, free that here
	State *unused = atomic_exchange(&p->pending, s);
	free(unused);
	atomic_fetch_add(&p->loads, 1);
	return true;
}
static const clap_plugin_state_t state = {stateSave, stateLoad};

//---- plugin ----
static bool pluginInit(const clap_plugin_t *plugin) {
	Plugin *p = plugin->plugin_data;
	volatile char probe = 0;
	p->mainSelf = pthread_self();
	p->mainSp = (uintptr_t)&probe;
	p->current = calloc(1, sizeof(State));
	if (!p->current) return false;
	p->current->gain = 0.5f;
	return true;
}
static void pluginDestroy(const clap_plugin_t *plugin) {
	Plugin *p = plugin->plugin_data;
	fprintf(stderr,
	        "[attach-test] %s: blocks %u, events %u (notes %u, params %u), loads %u, state swaps %u | "
	        "bad: self %u, thread_local %u, errno %u, stack %u, self changed %u\n",
#ifdef WITH_SHIM
	        "shim",
#else
	        "no shim",
#endif
	        atomic_load(&p->blocks), atomic_load(&p->events), atomic_load(&p->notes), atomic_load(&p->paramEvents),
	        atomic_load(&p->loads), atomic_load(&p->stateSwaps), atomic_load(&p->badSelf), atomic_load(&p->badTls),
	        atomic_load(&p->badErrno), atomic_load(&p->badStack), atomic_load(&p->selfChanged));
	free(atomic_exchange(&p->pending, NULL));
	freeRetired(p);
	free(p->current);
	free(p);
}
// activate/start/stop/reset: no libc (they run on the audio instance, which without the shim has no thread state)
static bool pluginActivate(const clap_plugin_t *plugin, double sampleRate, uint32_t minFrames, uint32_t maxFrames) {
	Plugin *p = plugin->plugin_data;
	p->sampleRate = sampleRate;
	p->phase = 0;
	return true;
}
static void pluginDeactivate(const clap_plugin_t *plugin) {}
static bool pluginStartProcessing(const clap_plugin_t *plugin) { return true; }
static void pluginStopProcessing(const clap_plugin_t *plugin) {}
static void pluginReset(const clap_plugin_t *plugin) {
	Plugin *p = plugin->plugin_data;
	p->phase = 0;
}

static clap_process_status pluginProcess(const clap_plugin_t *plugin, const clap_process_t *process) {
	Plugin *p = plugin->plugin_data;
	volatile char probe = 0;
	const uintptr_t sp = (uintptr_t)&probe;
	const intptr_t distance = (intptr_t)sp - (intptr_t)p->mainSp;
	if (distance > -65536 && distance < 65536) atomic_fetch_add(&p->badStack, 1); // on the main thread's stack

	const pthread_t self = pthread_self();
	if (self == p->mainSelf) atomic_fetch_add(&p->badSelf, 1);
	if (!p->audioSelf) p->audioSelf = self;
	else if (self != p->audioSelf) atomic_fetch_add(&p->selfChanged, 1);
	if (tlMagic != 0xC1A9C1A9u) atomic_fetch_add(&p->badTls, 1);
	// one audio thread per plugin here: this thread's count is the plugin's
	if (tlBlocks++ != atomic_load(&p->blocks)) atomic_fetch_add(&p->badTls, 1);

	errno = 33; // the main thread sets 77 while it loads a state: with a shared TLS, this would change under us

	if (!atomic_load(&p->retired)) { // the main thread has freed the last one we handed back
		State *fresh = atomic_exchange(&p->pending, NULL);
		if (fresh) {
			atomic_store(&p->retired, p->current);
			p->current = fresh;
			atomic_fetch_add(&p->stateSwaps, 1);
		}
	}

	const clap_input_events_t *in = process->in_events;
	const uint32_t eventCount = in->size(in);
	uint32_t nextEvent = 0;
	float *outL = process->audio_outputs[0].data32[0], *outR = process->audio_outputs[0].data32[1];
	for (uint32_t i = 0; i < process->frames_count; ++i) {
		while (nextEvent < eventCount) {
			const clap_event_header_t *e = in->get(in, nextEvent);
			if (e->time > i) break;
			++nextEvent;
			atomic_fetch_add(&p->events, 1);
			if (e->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
			if (e->type == CLAP_EVENT_NOTE_ON) {
				const clap_event_note_t *n = (const clap_event_note_t *)e;
				p->freq = 440.0 * pow(2.0, (n->key - 69) / 12.0);
				p->noteOn = 1;
				atomic_fetch_add(&p->notes, 1);
			} else if (e->type == CLAP_EVENT_NOTE_OFF) {
				p->noteOn = 0;
				atomic_fetch_add(&p->notes, 1);
			} else if (e->type == CLAP_EVENT_PARAM_VALUE) {
				const clap_event_param_value_t *v = (const clap_event_param_value_t *)e;
				if (v->param_id == 0) p->current->gain = (float)v->value;
				atomic_fetch_add(&p->paramEvents, 1);
			}
		}
		float s = 0;
		if (p->noteOn) {
			s = (float)(sin(p->phase) * p->current->gain * 0.25);
			p->phase += 2 * M_PI * p->freq / p->sampleRate;
			if (p->phase > 2 * M_PI) p->phase -= 2 * M_PI;
		}
		outL[i] = outR[i] = s;
	}
	if (errno != 33) atomic_fetch_add(&p->badErrno, 1);
	atomic_fetch_add(&p->blocks, 1);
	return CLAP_PROCESS_CONTINUE;
}

static const void *pluginGetExtension(const clap_plugin_t *plugin, const char *id) {
	if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPorts;
	if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &notePorts;
	if (!strcmp(id, CLAP_EXT_PARAMS)) return &params;
	if (!strcmp(id, CLAP_EXT_STATE)) return &state;
	return NULL;
}
static void pluginOnMainThread(const clap_plugin_t *plugin) {
	freeRetired(plugin->plugin_data);
}

static const char *features[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, NULL};
static const clap_plugin_descriptor_t descriptor = {
	.clap_version = CLAP_VERSION_INIT,
#ifdef WITH_SHIM
	.id = "dev.plugincircuit.test.attach",
	.name = "Attach Test (shim)",
#else
	.id = "dev.plugincircuit.test.attach-noshim",
	.name = "Attach Test (no shim)",
#endif
	.vendor = "Plugin Circuit",
	.url = "",
	.manual_url = "",
	.support_url = "",
	.version = "0.1.0",
	.description = "Threaded test WCLAP: long state loads, events, thread_local and errno in process",
	.features = features,
};

static const clap_plugin_t *createPlugin(const clap_plugin_factory_t *factory, const clap_host_t *host, const char *id) {
	if (strcmp(id, descriptor.id)) return NULL;
	Plugin *p = calloc(1, sizeof(Plugin));
	if (!p) return NULL;
	p->host = host;
	p->plugin = (clap_plugin_t){
		.desc = &descriptor,
		.plugin_data = p,
		.init = pluginInit,
		.destroy = pluginDestroy,
		.activate = pluginActivate,
		.deactivate = pluginDeactivate,
		.start_processing = pluginStartProcessing,
		.stop_processing = pluginStopProcessing,
		.reset = pluginReset,
		.process = pluginProcess,
		.get_extension = pluginGetExtension,
		.on_main_thread = pluginOnMainThread,
	};
	return &p->plugin;
}
static uint32_t factoryCount(const clap_plugin_factory_t *factory) { return 1; }
static const clap_plugin_descriptor_t *factoryDescriptor(const clap_plugin_factory_t *factory, uint32_t index) {
	return index == 0 ? &descriptor : NULL;
}
static const clap_plugin_factory_t factory = {factoryCount, factoryDescriptor, createPlugin};

static bool entryInit(const char *path) { return true; }
static void entryDeinit(void) {}
static const void *entryGetFactory(const char *id) {
	return strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? NULL : &factory;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {CLAP_VERSION_INIT, entryInit, entryDeinit, entryGetFactory};

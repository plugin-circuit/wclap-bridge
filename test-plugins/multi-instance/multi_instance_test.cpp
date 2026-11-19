// Many instances of one threaded WCLAP at once: create N, process all of them concurrently (one paced "audio" thread
// each, with notes and parameter events) while the main thread loads states into them round robin, then stop,
// deactivate and destroy all. Repeats for several cycles and prints the process RSS after each (leaks), the worst
// process() time and late blocks per cycle, and the bridge's error (traps).
//
// Usage: multi_instance_test <bundle-dir> <pluginId> [--instances N] [--cycles C] [--seconds S] [--frames F]
#include <wclap-bridge.h>

#include "clap/clap.h"

#include <mach/mach.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using clock_type = std::chrono::steady_clock;

// Built with -fsanitize=realtime (Homebrew clang): process() runs in a real-time context, and RealtimeSanitizer reports
// every allocation, lock, or blocking call it makes (RTSAN_OPTIONS=halt_on_error=false to see them all)
#if defined(__has_feature)
#	if __has_feature(realtime_sanitizer)
#		define RT_NONBLOCKING [[clang::nonblocking]]
#	endif
#endif
#ifndef RT_NONBLOCKING
#	define RT_NONBLOCKING
#endif
static clap_process_status rtProcess(const clap_plugin_t *plugin, const clap_process_t *process) RT_NONBLOCKING {
	return plugin->process(plugin, process);
}
static bool rtStartProcessing(const clap_plugin_t *plugin) RT_NONBLOCKING {
	return plugin->start_processing(plugin);
}

namespace {
size_t rssBytes() {
	mach_task_basic_info info;
	mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
	if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
	return info.resident_size;
}

const clap_host_t host{
	.clap_version = CLAP_VERSION_INIT,
	.host_data = nullptr,
	.name = "multi-instance-test",
	.vendor = "",
	.url = "",
	.version = "0",
	.get_extension = [](const clap_host_t *, const char *) -> const void * { return nullptr; },
	.request_restart = [](const clap_host_t *) {},
	.request_process = [](const clap_host_t *) {},
	.request_callback = [](const clap_host_t *) {},
};

struct Events {
	std::vector<clap_event_header_t *> list;
	clap_input_events_t in{this, [](const clap_input_events_t *l) { return uint32_t(static_cast<const Events *>(l->ctx)->list.size()); },
	                       [](const clap_input_events_t *l, uint32_t i) -> const clap_event_header_t * {
		                       return static_cast<const Events *>(l->ctx)->list[i];
	                       }};
	clap_output_events_t out{nullptr, [](const clap_output_events_t *, const clap_event_header_t *) { return true; }};
};

struct Instance {
	const clap_plugin_t *plugin = nullptr;
	const clap_plugin_state_t *state = nullptr;
	std::thread audio;
	std::atomic<double> worstMs{0}, firstMs{0}, startMs{0};
	std::atomic<int> blocks{0}, late{0};
};
} // namespace

int main(int argc, char **argv) {
	if (argc < 3) {
		std::fprintf(stderr, "usage: %s <bundle-dir> <pluginId> [--instances N] [--cycles C] [--seconds S] [--frames F]\n", argv[0]);
		return 2;
	}
	const std::string bundle = argv[1], pluginId = argv[2];
	int instances = 8, cycles = 5;
	double seconds = 2;
	uint32_t frames = 128;
	bool startOnMain = false; // start_processing from the main thread: the first process() is the thread's first Wasm call
	for (int i = 3; i < argc; ++i) {
		if (std::string(argv[i]) == "--start-on-main") startOnMain = true;
	}
	for (int i = 3; i + 1 < argc; i += 2) {
		const std::string a = argv[i];
		if (a == "--instances") instances = std::atoi(argv[i + 1]);
		else if (a == "--cycles") cycles = std::atoi(argv[i + 1]);
		else if (a == "--seconds") seconds = std::atof(argv[i + 1]);
		else if (a == "--frames") frames = uint32_t(std::atoi(argv[i + 1]));
	}
	constexpr double sr = 48000;
	const double blockMs = 1000.0 * frames / sr;

	wclap_set_strings("", "", "");
	if (!wclap_global_init(0)) return 1;
	void *wclap = wclap_open(bundle.c_str());
	char error[512] = "";
	if (!wclap || wclap_get_error(wclap, error, sizeof(error))) {
		std::fprintf(stderr, "open: %s\n", error);
		return 1;
	}
	auto *factory = static_cast<const clap_plugin_factory_t *>(wclap_get_factory(wclap, CLAP_PLUGIN_FACTORY_ID));
	if (!factory) return 1;
	std::printf("opened, RSS %.1f MB\n", rssBytes() / 1048576.0);

	bool failed = false;
	for (int cycle = 0; cycle < cycles && !failed; ++cycle) {
		std::vector<Instance> plugins(static_cast<size_t>(instances));
		const auto c0 = clock_type::now();
		for (auto &p : plugins) {
			p.plugin = factory->create_plugin(factory, &host, pluginId.c_str());
			if (!p.plugin || !p.plugin->init(p.plugin)) {
				std::fprintf(stderr, "create/init failed\n");
				return 1;
			}
			p.state = static_cast<const clap_plugin_state_t *>(p.plugin->get_extension(p.plugin, CLAP_EXT_STATE));
			if (!p.plugin->activate(p.plugin, sr, 1, frames)) {
				std::fprintf(stderr, "activate failed\n");
				return 1;
			}
		}
		const double createMs = std::chrono::duration<double, std::milli>(clock_type::now() - c0).count();

		if (startOnMain) {
			for (auto &p : plugins) p.plugin->start_processing(p.plugin);
		}
		std::atomic<bool> running{true};
		for (size_t index = 0; index < plugins.size(); ++index) {
			auto &p = plugins[index];
			p.audio = std::thread([&, index] {
				std::vector<float> l(frames), r(frames), il(frames, 0.f), ir(frames, 0.f);
				float *outs[2] = {l.data(), r.data()};
				float *ins[2] = {il.data(), ir.data()};
				clap_audio_buffer_t inBuf{ins, nullptr, 2, 0, 0}, outBuf{outs, nullptr, 2, 0, 0};
				Events events;
				events.list.reserve(4);
				clap_event_note_t note{};
				clap_event_param_value_t param{};
				const auto s0 = clock_type::now();
				if (!startOnMain) rtStartProcessing(p.plugin);
				p.startMs = std::chrono::duration<double, std::milli>(clock_type::now() - s0).count();
				const int notePeriod = std::max(1, int(0.1 * sr / frames));
				auto next = clock_type::now();
				for (int64_t b = 0; running; ++b) {
					events.list.clear();
					if (b % notePeriod == 0 || b % notePeriod == notePeriod / 2) {
						const bool on = b % notePeriod == 0;
						note = {};
						note.header = {sizeof(note), 0, CLAP_CORE_EVENT_SPACE_ID, uint16_t(on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
						note.note_id = -1;
						note.key = int16_t(48 + index);
						note.velocity = 0.8;
						events.list.push_back(&note.header);
					}
					if (b % 7 == 3) {
						param = {};
						param.header = {sizeof(param), 1, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
						param.param_id = 0;
						param.note_id = -1;
						param.port_index = -1;
						param.channel = -1;
						param.key = -1;
						param.value = 0.25 + 0.5 * double(b % 2);
						events.list.push_back(&param.header);
					}
					clap_process_t proc{b * frames, frames, nullptr, &inBuf, &outBuf, 1, 1, &events.in, &events.out};
					const auto t0 = clock_type::now();
					rtProcess(p.plugin, &proc);
					const double ms = std::chrono::duration<double, std::milli>(clock_type::now() - t0).count();
					if (b == 0) p.firstMs = ms;
					if (b > 0 && ms > p.worstMs) p.worstMs = ms; // the first block pays Wasmtime's per-thread setup
					if (b > 0 && ms > blockMs) ++p.late;
					++p.blocks;
					next += std::chrono::duration_cast<clock_type::duration>(std::chrono::duration<double>(frames / sr));
					std::this_thread::sleep_until(next);
				}
				p.plugin->stop_processing(p.plugin);
			});
		}

		// main thread: state loads round robin (each ~50 ms in the test plugin), as a project load would
		std::vector<uint8_t> saved;
		{
			clap_ostream_t os{&saved, [](const clap_ostream_t *s, const void *buffer, uint64_t size) -> int64_t {
				auto *v = static_cast<std::vector<uint8_t> *>(s->ctx);
				v->insert(v->end(), (const uint8_t *)buffer, (const uint8_t *)buffer + size);
				return int64_t(size);
			}};
			if (plugins[0].state) plugins[0].state->save(plugins[0].plugin, &os);
		}
		int loads = 0;
		double longestLoadMs = 0;
		const auto end = clock_type::now() + std::chrono::duration_cast<clock_type::duration>(std::chrono::duration<double>(seconds));
		for (size_t i = 0; clock_type::now() < end; ++i) {
			auto &p = plugins[i % plugins.size()];
			if (!p.state) break;
			struct Ctx { const std::vector<uint8_t> *v; size_t pos; } ctx{&saved, 0};
			clap_istream_t is{&ctx, [](const clap_istream_t *s, void *buffer, uint64_t size) -> int64_t {
				auto *c = static_cast<Ctx *>(s->ctx);
				auto n = std::min<uint64_t>(size, c->v->size() - c->pos);
				if (n) std::memcpy(buffer, c->v->data() + c->pos, n);
				c->pos += n;
				return int64_t(n);
			}};
			const auto t0 = clock_type::now();
			p.state->load(p.plugin, &is);
			longestLoadMs = std::max(longestLoadMs, std::chrono::duration<double, std::milli>(clock_type::now() - t0).count());
			p.plugin->on_main_thread(p.plugin);
			++loads;
		}
		running = false;
		double worst = 0, first = 0, start = 0;
		int late = 0, blocks = 0;
		for (auto &p : plugins) {
			p.audio.join();
			worst = std::max(worst, p.worstMs.load());
			first = std::max(first, p.firstMs.load());
			start = std::max(start, p.startMs.load());
			late += p.late;
			blocks += p.blocks;
		}
		const auto d0 = clock_type::now();
		for (auto &p : plugins) {
			p.plugin->deactivate(p.plugin);
			p.plugin->destroy(p.plugin);
		}
		const double destroyMs = std::chrono::duration<double, std::milli>(clock_type::now() - d0).count();
		if (wclap_get_error(wclap, error, sizeof(error))) {
			std::fprintf(stderr, "bridge error: %s\n", error);
			failed = true;
		}
		std::printf("cycle %d: %d instances, create+activate %.1f ms, destroy %.1f ms | %d state loads (longest %.1f ms) | "
		            "%d blocks, worst process %.2f ms (first block %.2f ms, start_processing %.2f ms), %d late | RSS %.1f MB\n",
		            cycle, instances, createMs, destroyMs, loads, longestLoadMs, blocks, worst, first, start, late, rssBytes() / 1048576.0);
	}
	wclap_close(wclap);
	std::printf(failed ? "FAIL\n" : "done\n");
	return failed ? 1 : 0;
}

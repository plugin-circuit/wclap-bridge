#pragma once
// Maps the 32-bit indices a WCLAP hands back (in `host_data`, events `ctx`, ...) to `Plugin`s, like
// `wclap::IndexLookup`, but `get()` is wait-free: host callbacks run on the audio thread, and must not take a lock that
// creating or destroying another plugin of the same module holds.
//
// A fixed array of atomic pointers, so it never reallocates and a `get()` never sees freed storage. `retain()` and
// `release()` (main thread: plugin create/destroy) serialise on a mutex among themselves only. `release()` deletes the
// plugin at once: as before, the host mustn't call into a plugin it is destroying (CLAP), so no callback can still hold
// it.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace wclap_bridge {

template<class T, size_t capacity = 4096>
class PluginLookup {
public:
	PluginLookup() {
		for (auto &slot : slots) slot.store(nullptr, std::memory_order_relaxed);
	}
	PluginLookup(const PluginLookup &) = delete;
	~PluginLookup() {
		clear();
	}

	// Takes ownership
	uint32_t retain(T *t) {
		std::lock_guard<std::mutex> lock{writeMutex};
		for (size_t i = 0; i < capacity; ++i) {
			if (!slots[i].load(std::memory_order_relaxed)) {
				slots[i].store(t, std::memory_order_release);
				return uint32_t(i);
			}
		}
		std::fprintf(stderr, "WCLAP: more than %zu plugin instances of one module\n", capacity);
		std::abort();
	}
	// Any thread, wait-free. Null for an index that's out of range or free.
	T * get(uint64_t index) const {
		if (index >= capacity) return nullptr;
		return slots[size_t(index)].load(std::memory_order_acquire);
	}
	void release(uint32_t index) {
		std::lock_guard<std::mutex> lock{writeMutex};
		if (index >= capacity) return;
		delete slots[index].exchange(nullptr, std::memory_order_acq_rel);
	}
	void clear() {
		std::lock_guard<std::mutex> lock{writeMutex};
		for (auto &slot : slots) delete slot.exchange(nullptr, std::memory_order_acq_rel);
	}

private:
	std::array<std::atomic<T *>, capacity> slots;
	std::mutex writeMutex;
};

} // namespace wclap_bridge

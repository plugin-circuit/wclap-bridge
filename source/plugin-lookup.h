#pragma once
// Maps the 32-bit indices a WCLAP hands back (in `host_data`, events `ctx`, ...) to `Plugin`s, like
// `wclap::IndexLookup`, but `get()` is wait-free: host callbacks run on the audio thread, and must not take a lock that
// creating or destroying another plugin of the same module holds.
//
// A fixed array of slots, so it never reallocates and a `get()` never sees freed storage. `retain()` and `release()`
// (main thread: plugin create/destroy) serialise on a mutex among themselves only.
//
// `get()` counts the slot as used until its `Ref` goes: the module's own threads may still be inside a host callback
// when the host destroys the plugin. `release()` takes the plugin out of its slot, so that nobody gets it any more, and
// then waits for those who have it. Both sides write one and then read the other (sequentially consistent): either
// `get()` finds the slot empty, or `release()` finds it used. The thread that is just calling the plugin (`setCaller()`)
// needn't be counted: the host doesn't destroy a plugin that it is calling.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace wclap_bridge {

template<class T, size_t capacity = 4096>
class PluginLookup {
	struct Slot {
		std::atomic<T *> object{nullptr};
		mutable std::atomic<uint32_t> users{0};
		std::atomic<std::thread::id> caller{};
		bool leaving = false; // with `writeMutex`: taken out, but not deleted yet
	};

public:
	// Keeps what it points to. Null if there is nothing.
	class Ref {
	public:
		Ref() = default;
		explicit Ref(const Slot &s) {
			if (s.caller.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
				object = s.object.load(std::memory_order_relaxed);
				return;
			}
			slot = &s;
			slot->users.fetch_add(1, std::memory_order_seq_cst);
			object = slot->object.load(std::memory_order_seq_cst);
		}
		Ref(const Ref &) = delete;
		~Ref() {
			if (slot) slot->users.fetch_sub(1, std::memory_order_release);
		}
		explicit operator bool() const { return object; }
		T *operator->() const { return object; }

	private:
		const Slot *slot = nullptr;
		T *object = nullptr;
	};

	PluginLookup() = default;
	PluginLookup(const PluginLookup &) = delete;
	~PluginLookup() { // when no thread can call `get()` any more
		for (auto &slot : slots) delete slot.object.load(std::memory_order_relaxed);
	}

	// Takes ownership
	uint32_t retain(T *t) {
		std::lock_guard<std::mutex> lock{writeMutex};
		deleteLeft();
		for (size_t i = 0; i < capacity; ++i) {
			if (!slots[i].leaving && !slots[i].object.load(std::memory_order_relaxed)) {
				slots[i].object.store(t, std::memory_order_seq_cst);
				return uint32_t(i);
			}
		}
		std::fprintf(stderr, "WCLAP: more than %zu plugin instances of one module\n", capacity);
		std::abort();
	}
	// Any thread, wait-free. Null for an index that's out of range or free.
	Ref get(uint64_t index) const {
		if (index >= capacity) return Ref{};
		return Ref{slots[size_t(index)]};
	}
	// Which thread is inside the plugin's process() or params.flush(); none: {}. Only that thread sets it.
	void setCaller(uint32_t index, std::thread::id thread) {
		slots[index].caller.store(thread, std::memory_order_relaxed);
	}
	bool isCaller(uint32_t index) const {
		return slots[index].caller.load(std::memory_order_relaxed) == std::this_thread::get_id();
	}
	// Deletes the plugin once nobody uses it. A callback can take as long as it likes, or even wait for the thread that
	// calls this: after `patience` the plugin is kept, and goes with a later `retain()` or with the module.
	void release(uint32_t index, std::chrono::milliseconds patience = std::chrono::seconds{2}) {
		if (index >= capacity) return;
		auto &slot = slots[index];
		std::unique_ptr<T> object;
		{
			std::lock_guard<std::mutex> lock{writeMutex};
			object.reset(slot.object.exchange(nullptr, std::memory_order_seq_cst));
			if (!object) return;
			slot.leaving = true;
		}
		const auto end = std::chrono::steady_clock::now() + patience;
		while (isUsed(slot) && std::chrono::steady_clock::now() < end) {
			std::this_thread::sleep_for(std::chrono::microseconds{50});
		}
		std::lock_guard<std::mutex> lock{writeMutex};
		if (isUsed(slot)) left.push_back({index, std::move(object)});
		else slot.leaving = false;
	}

private:
	std::array<Slot, capacity> slots;
	std::vector<std::pair<uint32_t, std::unique_ptr<T>>> left;
	std::mutex writeMutex;

	static bool isUsed(const Slot &slot) {
		return slot.users.load(std::memory_order_seq_cst) != 0;
	}
	void deleteLeft() {
		for (size_t i = left.size(); i--;) {
			auto &slot = slots[left[i].first];
			if (isUsed(slot)) continue;
			slot.leaving = false;
			left.erase(left.begin() + std::ptrdiff_t(i));
		}
	}
};

} // namespace wclap_bridge

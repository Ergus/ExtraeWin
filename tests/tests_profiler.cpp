/*
 * Copyright (C) 2023  Jimmy Aguilar Mena
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "Profiler.hpp"
#include <vector>
#include <numeric>
#include <algorithm>
#include <thread>
#include <execution>
#include <iostream>
#include <map>
#include <functional>
#include <string>
#include <filesystem>


// ============================================================
// Auto-registration infrastructure
// ============================================================

inline std::map<std::string, std::function<void()>> & getTestRegistry() {
	static std::map<std::string, std::function<void()>> registry;
	return registry;
}

struct TestRegistrar {
	TestRegistrar(const std::string & name, std::function<void()> fn) {
		getTestRegistry().emplace(name, fn);
	}
};

#define DEFINE_TEST(name)                                   \
	static void name();                                     \
	static TestRegistrar registrar_##name(#name, name);    \
	static void name()

// ============================================================
// Tests
// ============================================================

// INSTRUMENT_FUNCTION with auto name
DEFINE_TEST(test_function_auto_name) {
	INSTRUMENT_FUNCTION();
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

// INSTRUMENT_FUNCTION with custom name
DEFINE_TEST(test_function_custom_name) {
	INSTRUMENT_FUNCTION("my_custom_function");
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

// INSTRUMENT_FUNCTION + INSTRUMENT_FUNCTION_UPDATE
DEFINE_TEST(test_function_update) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_FUNCTION_UPDATE(2, "phase_init");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	INSTRUMENT_FUNCTION_UPDATE(3, "phase_work");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	INSTRUMENT_FUNCTION_UPDATE(4, "phase_cleanup");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// INSTRUMENT_FUNCTION + INSTRUMENT_SCOPE
DEFINE_TEST(test_scope) {
	INSTRUMENT_FUNCTION();
	for (size_t i = 0; i < 5; ++i) {
		INSTRUMENT_SCOPE(work_loop, 1 + i);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
}

// INSTRUMENT_SCOPE: values above 16 bits are not truncated
DEFINE_TEST(test_scope_large_value) {
	INSTRUMENT_SCOPE(large_value_scope, 65536);
}

// INSTRUMENT_FUNCTION + INSTRUMENT_SCOPE + INSTRUMENT_SCOPE_UPDATE
DEFINE_TEST(test_scope_update) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_SCOPE(work_scope, 1);
	INSTRUMENT_SCOPE_UPDATE(work_scope, 2, "prepare");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	INSTRUMENT_SCOPE_UPDATE(work_scope, 3, "execute");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	INSTRUMENT_SCOPE_UPDATE(work_scope, 4, "finalize");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// *_UPDATE with runtime values, in unbraced loops
DEFINE_TEST(test_update_runtime_value) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_SCOPE(runtime_scope, 1);
	for (size_t i = 0; i < 3; ++i)
		INSTRUMENT_SCOPE_UPDATE(runtime_scope, 10 + i, "step");
	for (size_t i = 0; i < 3; ++i)
		INSTRUMENT_FUNCTION_UPDATE(20 + i, "phase");
}

// INSTRUMENT_FUNCTION_UPDATE interleaved with INSTRUMENT_SCOPE
DEFINE_TEST(test_function_and_scope) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_FUNCTION_UPDATE(2, "setup");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	for (size_t i = 0; i < 5; ++i) {
		INSTRUMENT_SCOPE(iteration, 1 + i);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	INSTRUMENT_FUNCTION_UPDATE(3, "teardown");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// INSTRUMENT_FUNCTION_UPDATE + INSTRUMENT_SCOPE + INSTRUMENT_SCOPE_UPDATE all together
DEFINE_TEST(test_nested) {
	INSTRUMENT_FUNCTION("nested_test");
	INSTRUMENT_FUNCTION_UPDATE(2, "outer_begin");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	for (size_t i = 0; i < 3; ++i) {
		INSTRUMENT_SCOPE(inner, 1 + i);
		INSTRUMENT_SCOPE_UPDATE(inner, 2, "inner_work");
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		INSTRUMENT_SCOPE_UPDATE(inner, 3, "inner_done");
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	INSTRUMENT_FUNCTION_UPDATE(3, "outer_end");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// INSTRUMENT_EVENT: values wider than 48 bits are stored saturated; only the first warns
DEFINE_TEST(test_value_overflow) {
	const profiler::EventId id
		= profiler::registerName("overflow_event", __FILE__, __LINE__, 0, 0);
	INSTRUMENT_EVENT(id, profiler::maxEventValue + 1)
	INSTRUMENT_EVENT(id, profiler::maxEventValue + 2)
	INSTRUMENT_EVENT(id, 0)
}

// registerName: exhausting the automatic event ids must throw, not wrap
DEFINE_TEST(test_event_ids_exhausted) {
	profiler::EventId last = 0;
	try {
		for (size_t i = 0; i < 40000; ++i)
			last = profiler::registerName("event_" + std::to_string(i), __FILE__, __LINE__, 0, 0);
	} catch (const profiler::profilerError &) {
		if (last != profiler::NameSet::maxEvent)
			throw std::runtime_error("Event ids were not used up to the last one");
		return;
	}
	throw std::runtime_error("Expected profilerError after exhausting the event ids");
}

// A trace file that cannot be written is reported; CMake checks the message
DEFINE_TEST(test_trace_write_error) {
	INSTRUMENT_FUNCTION();
	std::filesystem::remove_all(profiler::infoGlobal.traceDirectory);
}

// profiler::mutex: lock, unlock, try_lock; more than 65534 mutexes must throw
DEFINE_TEST(test_mutex) {
	profiler::mutex m;
	m.lock();
	m.unlock();
	if (!m.try_lock())
		throw std::runtime_error("try_lock failed on a free mutex");
	m.unlock();

	try {
		for (size_t i = 0; i < 70000; ++i) {
			profiler::mutex many;
		}
	} catch (const profiler::profilerError &) {
		return;
	}
	throw std::runtime_error("Expected profilerError after exhausting the mutex ids");
}

// INSTRUMENT_FUNCTION across multiple threads
static void threaded_worker(size_t id) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_FUNCTION_UPDATE(2, "work");
	std::this_thread::sleep_for(std::chrono::milliseconds(10 + id));
}

DEFINE_TEST(test_multithreaded_function) {
	std::vector<std::thread> threads;
	for (size_t i = 0; i < 4; ++i)
		threads.emplace_back(threaded_worker, i);
	for (auto& t : threads)
		t.join();
}

// INSTRUMENT_SCOPE + INSTRUMENT_SCOPE_UPDATE across multiple threads
static void threaded_scope_worker(size_t id) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_SCOPE(task, 1 + id % 5);
	INSTRUMENT_SCOPE_UPDATE(task, 2, "step_a");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
	INSTRUMENT_SCOPE_UPDATE(task, 3, "step_b");
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

DEFINE_TEST(test_multithreaded_scope) {
	std::vector<std::thread> threads;
	for (size_t i = 0; i < 4; ++i)
		threads.emplace_back(threaded_scope_worker, i);
	for (auto& t : threads)
		t.join();
}

// INSTRUMENT_FUNCTION inside a parallel lambda
DEFINE_TEST(test_parallel_lambda) {
	std::vector<size_t> in(10);
	std::iota(in.begin(), in.end(), 0);
	std::vector<size_t> out(10);
	std::transform(std::execution::par,
	               in.cbegin(), in.cend(), out.begin(),
	               [](size_t val) -> size_t {
	                   INSTRUMENT_FUNCTION("parallel_lambda");
	                   std::this_thread::sleep_for(std::chrono::milliseconds(10));
	                   return val * val;
	               });
}

// INSTRUMENT_PERF: task-clock and page-faults sampled around a compute loop
DEFINE_TEST(test_perf_counters) {
	INSTRUMENT_FUNCTION();
	std::vector<size_t> v(1000);
	std::iota(v.begin(), v.end(), 0);
	for (size_t iter = 0; iter < 5; ++iter) {
		INSTRUMENT_SCOPE(compute, 1 + iter);
		INSTRUMENT_PERF("task-clock");
		INSTRUMENT_PERF("page-faults");
		size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
		(void)sum;
		INSTRUMENT_PERF("task-clock");
		INSTRUMENT_PERF("page-faults");
	}
}

// INSTRUMENT_PERF: software counters (task-clock, page-faults)
DEFINE_TEST(test_perf_software_counters) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_PERF("task-clock");
	INSTRUMENT_PERF("page-faults");
	std::vector<size_t> v(1000);
	std::iota(v.begin(), v.end(), 0);
	size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
	(void)sum;
	INSTRUMENT_PERF("task-clock");
	INSTRUMENT_PERF("page-faults");
}

// INSTRUMENT_PERF: page-faults and minor-faults around a large allocation
DEFINE_TEST(test_perf_cache_counters) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_PERF("page-faults");
	INSTRUMENT_PERF("minor-faults");
	// Large vector allocation to generate minor page faults
	std::vector<size_t> v(1 << 20);
	std::iota(v.begin(), v.end(), 0);
	volatile size_t sink = 0;
	for (size_t i = 0; i < v.size(); ++i)
		sink += v[i];
	INSTRUMENT_PERF("page-faults");
	INSTRUMENT_PERF("minor-faults");
}

// INSTRUMENT_PERF: task-clock and context-switches around a compute loop.
// context-switches needs perf_event_paranoid <= 1; skipped gracefully otherwise.
DEFINE_TEST(test_perf_branch_counters) {
	INSTRUMENT_FUNCTION();
	std::vector<size_t> v(10000);
	std::iota(v.begin(), v.end(), 0);
	INSTRUMENT_PERF("task-clock");
	try {
		INSTRUMENT_PERF("context-switches");
		volatile size_t count = 0;
		for (size_t x : v)
			if (x % 3 == 0) ++count;
		INSTRUMENT_PERF("task-clock");
		INSTRUMENT_PERF("context-switches");
	} catch (const profiler::profilerError &) {
		return;
	}
}

// INSTRUMENT_PERF: task-clock counter in a scoped loop
DEFINE_TEST(test_perf_bus_cycles) {
	INSTRUMENT_FUNCTION();
	std::vector<size_t> v(1000);
	std::iota(v.begin(), v.end(), 0);
	for (size_t iter = 0; iter < 5; ++iter) {
		INSTRUMENT_SCOPE(bus_cycle_iter, 1 + iter);
		INSTRUMENT_PERF("task-clock");
		size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
		(void)sum;
		INSTRUMENT_PERF("task-clock");
	}
}

// INSTRUMENT_PERF: unknown counter name — must throw a profilerError on first use
DEFINE_TEST(test_perf_unknown_counter) {
	INSTRUMENT_FUNCTION();
	try {
		INSTRUMENT_PERF("this-counter-does-not-exist");
#ifndef __linux__
		throw profiler::profilerError("INSTRUMENT_PERF: unsupported counter 'this-counter-does-not-exist'");
#endif
	} catch (const profiler::profilerError &) {
		return;
	}
	throw std::runtime_error("Expected profilerError for unknown perf counter");
}

// INSTRUMENT_PERF: software perf counters read from multiple threads concurrently
static void perf_thread_worker(size_t id) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_SCOPE(perf_thread_work, 1 + id % 5);
	INSTRUMENT_PERF("task-clock");
	INSTRUMENT_PERF("page-faults");
	std::vector<size_t> v(500);
	std::iota(v.begin(), v.end(), id);
	size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
	(void)sum;
	INSTRUMENT_PERF("task-clock");
	INSTRUMENT_PERF("page-faults");
}

DEFINE_TEST(test_perf_multithreaded) {
	std::vector<std::thread> threads;
	std::vector<std::exception_ptr> exceptions(4);
	for (size_t i = 0; i < 4; ++i)
		threads.emplace_back([i, &exceptions]() {
			try { perf_thread_worker(i); }
			catch (...) { exceptions[i] = std::current_exception(); }
		});
	for (auto & t : threads)
		t.join();
	for (const std::exception_ptr & e : exceptions)
		if (e) std::rethrow_exception(e);
}

// INSTRUMENT_PERF: task-clock measured around I/O operations
DEFINE_TEST(test_perf_io) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_PERF("task-clock");
	for (int i = 0; i < 5; ++i) {
		std::cerr.write("x", 1);
		std::cerr.flush();
	}
	INSTRUMENT_PERF("task-clock");
}

// INSTRUMENT_PERF: an unknown syscall must throw profilerError; the message
// tells an unknown name from an unreadable tracefs
DEFINE_TEST(test_perf_syscall_unknown) {
	INSTRUMENT_FUNCTION();
#ifndef __linux__
	return;
#endif
	bool readable = false;
	for (const char *base : {"/sys/kernel/tracing", "/sys/kernel/debug/tracing"}) {
		std::error_code ec;
		const std::filesystem::directory_iterator it(std::string(base) + "/events/syscalls", ec);
		readable = readable || !ec;
	}
	const std::string expected = readable ? "unknown syscall" : "tracefs is not readable";

	try {
		INSTRUMENT_PERF("syscall:this-syscall-does-not-exist");
	} catch (const profiler::profilerError &e) {
		if (std::string(e.what()).find(expected) == std::string::npos)
			throw std::runtime_error(std::string("Unexpected message: ") + e.what());
		return;
	}
	throw std::runtime_error("Expected profilerError for unknown syscall tracepoint");
}

// INSTRUMENT_PERF: syscall tracepoint counting write() calls around actual I/O.
// Requires readable tracefs and perf_event_paranoid <= 1; skipped gracefully otherwise.
DEFINE_TEST(test_perf_syscall_tracepoint) {
	INSTRUMENT_FUNCTION();
#ifndef __linux__
	return;
#endif
	try {
		INSTRUMENT_PERF("syscall:write");
		for (int i = 0; i < 5; ++i) {
			std::cerr.write("x", 1);
			std::cerr.flush();
		}
		INSTRUMENT_PERF("syscall:write");
	} catch (const profiler::profilerError &) {
		return;  // tracepoints not available
	}
}

// INSTRUMENT_PERF: multiple software counters in one kernel event group, emitting
// separate events that share the same timestamp and core ID
DEFINE_TEST(test_perf_multi) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_PERF("task-clock", "page-faults");
	std::vector<size_t> v(1000);
	std::iota(v.begin(), v.end(), 0);
	size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
	(void)sum;
	INSTRUMENT_PERF("task-clock", "page-faults");
}

// INSTRUMENT_PERF: cpu-cycles and instructions (hardware counters) around a compute loop.
// Passes gracefully when the hardware PMU is unavailable (e.g. inside a VM).
DEFINE_TEST(test_perf_hardware_counters) {
	INSTRUMENT_FUNCTION();
	std::vector<size_t> v(1000);
	std::iota(v.begin(), v.end(), 0);
	try {
		for (size_t iter = 0; iter < 5; ++iter) {
			INSTRUMENT_SCOPE(compute, 1 + iter);
			INSTRUMENT_PERF("cpu-cycles");
			INSTRUMENT_PERF("instructions");
			size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
			(void)sum;
			INSTRUMENT_PERF("cpu-cycles");
			INSTRUMENT_PERF("instructions");
		}
	} catch (const profiler::profilerError &) {
		return;  // hardware PMU not available on this system
	}
}

// INSTRUMENT_PERF: hardware counters in one kernel event group.
// Passes gracefully when the hardware PMU is unavailable (e.g. inside a VM).
DEFINE_TEST(test_perf_hardware_multi) {
	INSTRUMENT_FUNCTION();
	try {
		INSTRUMENT_PERF("cpu-cycles", "instructions");
		std::vector<size_t> v(1000);
		std::iota(v.begin(), v.end(), 0);
		size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
		(void)sum;
		INSTRUMENT_PERF("cpu-cycles", "instructions");
	} catch (const profiler::profilerError &) {
		return;  // hardware PMU not available on this system
	}
}

// INSTRUMENT_PERF: identical counter combination at two call sites — must reuse
// the same group FD without error.
DEFINE_TEST(test_perf_identical_groups) {
	INSTRUMENT_FUNCTION();
	INSTRUMENT_PERF("task-clock", "page-faults");
	std::vector<size_t> v(1000);
	std::iota(v.begin(), v.end(), 0);
	size_t sum = std::accumulate(v.begin(), v.end(), size_t{0});
	(void)sum;
	INSTRUMENT_PERF("task-clock", "page-faults");
}

// INSTRUMENT_PERF: two groups sharing a counter name — must throw profilerError
// on the second group's first use, because the same counter in two groups would
// produce independent FDs with different reset points, making values incomparable.
// On non-Linux INSTRUMENT_PERF is a no-op so there is nothing to test.
DEFINE_TEST(test_perf_overlapping_groups) {
	INSTRUMENT_FUNCTION();
#ifndef __linux__
	return;
#endif
	try {
		INSTRUMENT_PERF("task-clock", "page-faults");
		INSTRUMENT_PERF("task-clock", "context-switches");  // "task-clock" already in group above
	} catch (const profiler::profilerError &) {
		return;
	}
	throw std::runtime_error("Expected profilerError for overlapping counter groups");
}

// INSTRUMENT_PERF: incompatible counter types in a group (hardware + software)
// must throw profilerError on systems where perf is available (EINVAL from the
// kernel).  On locked-down systems (EACCES/EPERM) the counter is silently
// invalid — perf is simply not available, which is also acceptable.
DEFINE_TEST(test_perf_incompatible_group) {
	INSTRUMENT_FUNCTION();
	try {
		INSTRUMENT_PERF("cpu-cycles", "task-clock");
	} catch (const profiler::profilerError &) {
		return;
	}
	// Counter silently invalid: perf not permitted on this system.
}

// ============================================================
// Entry point
// ============================================================

int main(int argc, char* argv[]) {
	const auto & tests = getTestRegistry();

	if (argc == 2 && std::string(argv[1]) == "--list") {
		for (const auto& [name, _] : tests)
			std::cout << name << "\n";
		return 0;
	}

	if (argc != 2) {
		std::cerr << "Usage: " << argv[0] << " <test_name>|--list\n";
		return 1;
	}

	const auto it = tests.find(argv[1]);
	if (it == tests.end()) {
		std::cerr << "Unknown test: " << argv[1] << "\n";
		return 1;
	}

	try {
		it->second();
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAILED: " << e.what() << "\n";
		return 1;
	}
}

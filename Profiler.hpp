#pragma once

#if PROFILER_ENABLED > 0

#include <iostream>
#include <string.h>
#include <string>
#include <string_view>
#include <vector>
#include <fstream>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <ctime>
#include <exception>
#include <limits>
#include <utility>
#include <system_error>
#include <chrono>
#include <atomic>
#include <mutex>
#include <thread>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <map>
#include <memory>
#include <shared_mutex>

namespace profiler::detail {

	[[noreturn]] inline void assertFailed(const char *condition, const char *file, int line)
	{
		std::cerr << "Profiler assertion failed: " << condition
		          << " (" << file << ":" << line << ")" << std::endl;
		std::abort();
	}
}

// Always on; does not touch NDEBUG.
#define PROFILER_ASSERT(CONDITION)                                                  \
	((CONDITION) ? static_cast<void>(0)                                             \
	             : profiler::detail::assertFailed(#CONDITION, __FILE__, __LINE__))

// Hardware counter that can serve as the clock: 1 = x86-64 time-stamp
// counter, 2 = ARM64 generic timer virtual counter, 0 = none.
#if defined(__x86_64__) || defined(_M_X64)
#define PROFILER_COUNTER 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#define PROFILER_COUNTER 2
#else
#define PROFILER_COUNTER 0
#endif

// =======================  Windows ==================================
#if (defined(WIN32) || defined(_WIN32) || defined(__WIN32)) && !defined(__CYGWIN__)

#ifndef NOMINMAX
#define NOMINMAX  // keep windows.h from defining min and max macros
#endif
#include <windows.h>
#include <processthreadsapi.h>
#include <winbase.h>

#if PROFILER_COUNTER == 0
#error "Profiler.hpp supports Windows on x86-64 and ARM64 only"
#endif
#include <intrin.h>

namespace profiler::detail {
	inline int getNumberOfCores() {
		SYSTEM_INFO sysinfo;
		GetSystemInfo(&sysinfo);
		return sysinfo.dwNumberOfProcessors;
	}

	//! Return the cpuID starting by 1
	inline unsigned int getCPUId()
	{
		// Number within the processor group: it repeats beyond 64 processors.
		return GetCurrentProcessorNumber() + 1;
	}

	inline std::string getHostName()
	{
		char   infoBuf[MAX_COMPUTERNAME_LENGTH + 1];
		DWORD  bufCharCount = sizeof(infoBuf);

		if (!GetComputerNameA( infoBuf, &bufCharCount ) )
		{
			// Win32 reports through GetLastError, not errno.
			std::cerr << "Error getting hostname: " << GetLastError() << std::endl;
			return "unknown";
		}

		return infoBuf;
	}

	inline int getPid()
	{
		return GetCurrentProcessId();
	}

	//! Thread-safe localtime: std::localtime shares one static buffer.
	inline std::tm getLocalTime(time_t time)
	{
		std::tm result {};
		localtime_s(&result, &time);
		return result;
	}

	// In MSWindows this seems possible, but unneeded.
	inline void killPool()
	{
	}

	//! True when the hardware counter runs at a fixed rate shared by all CPUs.
	inline bool counterUsable()
	{
#if PROFILER_COUNTER == 1
		int regs[4];
		__cpuid(regs, 0x80000000);
		if (static_cast<unsigned>(regs[0]) < 0x80000007)
			return false;
		__cpuid(regs, 0x80000007);
		return regs[3] & (1 << 8);  // invariant TSC
#else
		return true;  // ARM64: fixed rate, shared by all cores, by architecture
#endif
	}

	//! CPU id (from 1) for a TSC read.  What Windows stores in aux is unknown.
	inline unsigned tscCpu(unsigned)
	{
		return getCPUId();
	}

	#ifdef _MSC_VER
	#define PROFILER_FUNC_NAME __FUNCSIG__
	#else  // MinGW
	#define PROFILER_FUNC_NAME __PRETTY_FUNCTION__
	#endif
}

// =======================  Linux ===================================
#elif defined(__linux__) || defined(__CYGWIN__)

#include <unistd.h>
#include <sched.h>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>

#ifdef __linux__  // perf counters
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#endif

#ifdef __CYGWIN__
extern "C" int sched_getcpu(void);  // <sched.h> hides it without _GNU_SOURCE
#endif

#if PROFILER_COUNTER == 1
#include <x86intrin.h>
#endif

#ifdef _PSTL_PAR_BACKEND_TBB // This macro is defined in gcc libraries
#include <oneapi/tbb/global_control.h>
#include <new>
#endif

namespace profiler::detail {

	inline int getNumberOfCores() {
		return sysconf(_SC_NPROCESSORS_ONLN);
	}

	//! Return the cpuID starting by 1
	inline unsigned int getCPUId()
	{
		const int cpu = sched_getcpu();
		PROFILER_ASSERT(cpu >= 0);
		return cpu + 1;
	}

	inline std::string getHostName()
	{
		constexpr size_t  len = 128;
		char  infoBuf[len] = {};

		if (gethostname(infoBuf, len - 1) != 0)
		{
			perror("Error getting hostname");
			return "unknown";
		}

		return infoBuf;
	}

	inline int getPid()
	{
		return getpid();
	}

	//! Thread-safe localtime: std::localtime shares one static buffer.
	inline std::tm getLocalTime(time_t time)
	{
		std::tm result {};
		localtime_r(&time, &result);
		return result;
	}

	// function to kill tbb thread-pool on linux.
	inline void killPool()
	{
		// In principle this works with clang and gcc... still need to check intel compiler
		#ifdef _PSTL_PAR_BACKEND_TBB
		oneapi::tbb::task_scheduler_handle handle
			= oneapi::tbb::task_scheduler_handle{oneapi::tbb::attach{}};
		oneapi::tbb::finalize(handle, std::nothrow);  // called from ~Global
		#endif
	}

	/** True when the hardware counter runs at a fixed rate shared by all CPUs.
		Linux uses it as its clock only then: "tsc" on x86-64,
		"arch_sys_counter" on ARM64.  Cygwin has no such file. */
	inline bool counterUsable()
	{
		std::string source;
		std::ifstream("/sys/devices/system/clocksource/clocksource0/current_clocksource") >> source;
		return source == "tsc" || source == "arch_sys_counter";
	}

	//! CPU id (from 1) for a TSC read.
	inline unsigned tscCpu(unsigned aux)
	{
		return (aux & 0xfff) + 1;  // Linux: aux = node << 12 | cpu
	}

	#define PROFILER_FUNC_NAME __PRETTY_FUNCTION__

}

#else

#error "Profiler.hpp supports only Windows, Linux and Cygwin"

#endif // platform

// Not anonymous: the statics must be shared by all translation units.
namespace profiler::detail {

	//! Number of arguments, at compile time
	template <typename... T>
	constexpr size_t countArguments(const T &...) { return sizeof...(T); }

	inline uint64_t steadyNs()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	//! The hardware counter; ordered, so it is not read before earlier work completes.
	inline uint64_t rawTicks()
	{
#if PROFILER_COUNTER == 1
		unsigned aux;
		return __rdtscp(&aux);
#elif PROFILER_COUNTER == 2 && defined(_MSC_VER)
		__isb(_ARM64_BARRIER_SY);  // no inline assembly on MSVC ARM64
		return _ReadStatusReg(ARM64_CNTVCT);
#elif PROFILER_COUNTER == 2
		uint64_t ticks;
		asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
		return ticks;
#else
		return 0;
#endif
	}

	// Event times are ticks since this origin: hardware counter ticks when
	// usable, otherwise steady_clock ns.  Inline variables defined before
	// infoGlobal are initialized before it, so before any event.
	inline const bool useCounter = counterUsable();
	inline const uint64_t originTicks = useCounter ? rawTicks() : 0;
	inline const uint64_t originNs = steadyNs();

	//! Ticks since the origin, and the current CPU (from 1), read together.
	inline uint64_t now(uint16_t &core)
	{
		if (useCounter) {
#if PROFILER_COUNTER == 1
			unsigned aux;
			const uint64_t ticks = __rdtscp(&aux);
			core = static_cast<uint16_t>(tscCpu(aux));
			return ticks - originTicks;
#else
			core = static_cast<uint16_t>(getCPUId());
			return rawTicks() - originTicks;
#endif
		}
		core = static_cast<uint16_t>(getCPUId());
		return steadyNs() - originNs;
	}

	//! Ticks and nanoseconds since the origin, for the same moment.
	inline void anchor(uint64_t &ticks, uint64_t &ns)
	{
		if (!useCounter) {
			ticks = ns = steadyNs() - originNs;
			return;
		}
		// The ns read sits between two tick reads: use their midpoint.
		const uint64_t before = rawTicks();
		ns = steadyNs() - originNs;
		const uint64_t after = rawTicks();
		ticks = before + (after - before) / 2 - originTicks;
	}
}

namespace profiler {

	constexpr size_t bSize = (1 << 20);  //! Default buffer size in bytes (1Mb)

	/** Type used for event IDs and sub-value indices throughout the profiler. */
	using EventId = uint16_t;

	/** Type used for event measurement values; EventEntry stores 48 bits. */
	using EventValue = uint64_t;

	inline constexpr EventValue maxEventValue = (EventValue{1} << 48) - 1;

	/** Custom error class to handle them if needed. */
	class profilerError : public std::exception {
		const std::string message;
    public:
		explicit profilerError(const std::string &msg)
			: message("Profiler error: " + msg) {}

		const char *what () const throw ()
		{
			return message.c_str();
		}
	};

	// Clock ticks: ~27 hours of TSC at 2.9 GHz, ~78 hours of steady_clock ns.
	inline constexpr uint64_t maxEventTime = (uint64_t{1} << 48) - 1;

	/** Buffer class to store the events.

		This class will always have a file associated to it to flush all the
		data when needed.  There will be 1 Buffer/thread in order to make the
		tracing events registration completely lock free. */
	class Buffer {

		/** Header struct

			This is the struct that will be written in the header of the
			file. This is updated on every flush and keeps information needed in
			the head of the file to read it latter. */
		struct TraceHeader {
			const uint32_t _id;   // Can be ThreadID
			uint32_t _totalFlushed {0};
			const uint64_t _tid;
			uint64_t _startGTime;    /**< Start global time >*/
			uint64_t _endTicks {0};  /**< Anchor taken at the last flush: ticks */
			uint64_t _endNs {0};     /**< and nanoseconds at the same moment */

			TraceHeader(uint32_t id, uint64_t tid, uint64_t startGTime)
				: _id(id), _tid(tid), _startGTime(startGTime)
			{}

		};

		//! Event record, saved raw into the trace file.
		/** A non-zero value starts an event and 0 ends it.  Both come from the
			same thread, but maybe from different CPUs (thread migration), so
			every record stores its CPU.  The thread is given by the file.

			16 bytes, no padding. One declared type so MSVC packs the bit-fields. */
		struct EventEntry {
			uint64_t _time  : 48;
			uint64_t _id    : 16;
			uint64_t _core  : 16;
			uint64_t _value : 48;

			static inline std::atomic_flag timeOverflowReported = ATOMIC_FLAG_INIT;
			static inline std::atomic_flag valueOverflowReported = ATOMIC_FLAG_INIT;

			/** Clamp \a v to \a max; warn on the first overflow of each field. */
			static uint64_t saturate(
				uint64_t v, uint64_t max, const char *field, EventId id, std::atomic_flag &reported
			) {
				if (v <= max)
					return v;

				if (!reported.test_and_set())
					std::cerr << "Profiler warning: " << field << " " << v
					          << " of event " << id << " exceeds the record limit " << max
					          << "; stored saturated. Later overflows are not reported."
					          << std::endl;
				return max;
			}

			EventEntry() = default;  // trivial: the buffer is allocated uninitialized

			EventEntry(EventId id, EventValue value, uint64_t time, uint16_t core)
				: _time(saturate(time, maxEventTime, "time", id, timeOverflowReported))
				, _id(id)
				, _core(core)
				, _value(saturate(value, maxEventValue, "value", id, valueOverflowReported))
			{
			}
		};

		static_assert(sizeof(EventEntry) == 16 && alignof(EventEntry) == 8,
		              "EventEntry must be 16 bytes, 8-byte aligned, without padding");
		static_assert(sizeof(TraceHeader) == 40, "TraceHeader must be 40 bytes, without padding");

		/** Maximum size for the buffers = 1Mb */
		static constexpr size_t _maxEntries = ( bSize + sizeof(EventEntry) - 1 ) / sizeof(EventEntry);

		const std::string _fileName;      //< Name of the binary file with trace information
		std::ofstream _file;		      //< fstream with file open; every write will be appended and binary. >/

		// Flushed when the number of entries reaches _maxEntries.
		std::unique_ptr<EventEntry[]> _entries {new EventEntry[_maxEntries]};
		size_t _nEntries {0};
		bool _writeFailed {false};        //< A write error was already reported for this file
		TraceHeader _header;

		/** Write the buffer to the file.  In the middle of the run, the write
			sits between two _flushId events, so its stall shows in the trace;
			at exit it is not marked. */
		void flushBuffer(bool marked)
		{
			if (_nEntries == 0)
				return;

			uint16_t core;
			if (marked)
				_entries[_nEntries++] = EventEntry(_flushId, 1, detail::now(core), core);

			// We open the file the first time we need t flush the data.
			if (!_file.is_open()) {
				_file.open(_fileName, std::ios::out | std::ios::binary);

				// Reserve space for the header
				_file.write(reinterpret_cast<char *>(&_header), sizeof(TraceHeader));
			}

			_header._totalFlushed += _nEntries;
			detail::anchor(_header._endTicks, _header._endNs);

			// Go to beginning and write the header
			_file.seekp(0, std::ios_base::beg);
			_file.write(reinterpret_cast<char *>(&_header), sizeof(TraceHeader));

			// Go to end and write the data
			_file.seekp(0, std::ios_base::end);
			_file.write(reinterpret_cast<char *>(_entries.get()), _nEntries * sizeof(EventEntry));
			_file.flush();  // surface write errors now, not at close

			if (!_file && !_writeFailed) {
				_writeFailed = true;
				std::cerr << "Profiler error: cannot write " << _fileName << ": "
				          << std::generic_category().message(errno)
				          << "; this trace file is incomplete" << std::endl;
			}

			// Clear the buffer.
			_nEntries = 0;

			if (marked) {
				const uint64_t end = detail::now(core);
				_entries[_nEntries++] = EventEntry(_flushId, 0, end, core);
			}
		}

		// Keeps the last slot free for the flush start event.
		void push(EventId id, EventValue value, uint64_t time, uint16_t core)
		{
			_entries[_nEntries++] = EventEntry(id, value, time, core);

			PROFILER_ASSERT(_nEntries < _maxEntries);
			if (_nEntries == _maxEntries - 1)
				flushBuffer(true);
		}

		const EventId _flushId;

	public:
		// No copy
		Buffer(Buffer &&) = delete;
		Buffer(const Buffer &) = delete;
		Buffer &operator=(const Buffer &) = delete;

		Buffer(
			uint32_t id, uint64_t tid, const std::string &fileName, uint64_t startGTime,
			EventId flushId
		) : _fileName(fileName)
			, _header(id, tid, startGTime)
			, _flushId(flushId)
		{
		}

		~Buffer()
		{
			flushBuffer(false); // Flush all remaining events
			_file.close(); // close the file only at the end.

			if (_header._totalFlushed > 0 && !_writeFailed)
				std::cout << "# Flushed: " << _fileName << ": "
				          << _header._totalFlushed << " events" << std::endl;
		}

		void emplaceEvent(EventId id, EventValue value)
		{
			uint16_t core;
			const uint64_t time = detail::now(core);
			push(id, value, time, core);
		}

		void emplaceMultipleEvents(const std::pair<EventId, EventValue> *events, size_t count)
		{
			// One buffer per group: a flush inside it would break the time order.
			if (_nEntries + count > _maxEntries - 1)
				flushBuffer(true);

			uint16_t core;
			const uint64_t t = detail::now(core);
			for (size_t i = 0; i < count; ++i)
				push(events[i].first, events[i].second, t, core);
		}

	}; // Buffer

	/** Name set thread safe map container.

		This is a thread safe container to register the relation between event
		name and id. This container is intended to be accessed only once/event to
		register the name of the event. */
	class NameSet {

		struct nameInfo
		{
			std::string name;
			std::string fileName;
			size_t line;

			operator std::string() const
			{
				return name + " ("+ fileName + ":" + std::to_string(line) + ")";
			}
		};

		struct nameEntry : public nameInfo
		{
			std::map<EventId, nameInfo> _namesValuesMap {};
		};

	public:
		// Parenthesized: immune to a max macro defined before this header.
		static constexpr EventId maxUserEvent = (std::numeric_limits<EventId>::max)() / 2;
		static constexpr EventId maxEvent = (std::numeric_limits<EventId>::max)();

		EventId registerEventName(
			std::string eventName,
			const std::string &fileName = "profiler",
			size_t line = 0,
			EventId event = EventId()
		) {
			if (eventName.empty())
				eventName = defaultName(fileName, line);

			// Fast path: name already registered — shared lock suffices.
			{
				std::shared_lock sharedLock(_namesMutex);
				const auto it = _nameToEventId.find(eventName);
				if (it != _nameToEventId.end())
					return it->second;
			}

			// Slow path: first time seeing this name — exclusive access to insert.
			std::unique_lock exclusiveLock(_namesMutex);

			// Double-check: another thread may have inserted between the two locks.
			{
				const auto it = _nameToEventId.find(eventName);
				if (it != _nameToEventId.end())
					return it->second;
			}

			nameEntry entry = {eventName, fileName, line};

			if (event == EventId())
			{
				if (_counter == maxEvent)
					throw profilerError(
						"Cannot register event: '" + eventName + "': the "
						+ std::to_string(maxEvent - maxUserEvent) + " automatic event ids are exhausted");
				event = ++_counter;
			}

			auto it_pair = _namesEventMap.emplace(event, entry);

			if (it_pair.second)
			{
				_nameToEventId[eventName] = event;
				return event;
			}

			const std::string message
				= "Cannot register event: '" + eventName
				+ "' with id: " + std::to_string(event)
				+ " the id is already taken by: '" + std::string(it_pair.first->second) + "'";
			throw profilerError(message);
		}

		EventId registerValueName(
			std::string valueName,
			const std::string &fileName, size_t line, EventId event, EventId value
		) {
			if (valueName.empty())
				valueName = defaultName(fileName, line);

			if (value == 0)
				throw profilerError(
					"Cannot register event value: '" + valueName
					+ "': value 0 is reserved for the end of an event");

			std::lock_guard<std::shared_mutex> lk(_namesMutex);
			auto itEvent = _namesEventMap.find(event);

			if (itEvent == _namesEventMap.end())
			{
				const std::string message
					= "Cannot register event value: '" + valueName
					+ "' with id: " + std::to_string(event) + ":" + std::to_string(value)
					+ " the event ID does not exist.";
				throw profilerError(message);
			}

			nameEntry entry = {valueName, fileName, line};
			auto it_pair = itEvent->second._namesValuesMap.emplace(value, entry);

			// Insertion succeeded, we can return
			if (it_pair.second)
				return value;

			const std::string message
				= "Cannot register event value: '" + valueName
				+ "' with id: " + std::to_string(event) + ":" + std::to_string(value)
				+ " it is already taken by '" + it_pair.first->second.name + "'";
			throw profilerError(message);
		}

		EventId lookupEventName(std::string_view name) const
		{
			std::shared_lock sharedLock(_namesMutex);
			const auto it = _nameToEventId.find(name);
			if (it == _nameToEventId.end())
				throw profilerError("Event '" + std::string(name) + "' not registered");
			return it->second;
		}

		void createPCF(const std::string &traceDirectory) const
		{
			// PCF File
			std::ofstream pcffile(traceDirectory + "/Trace.pcf", std::ios::out);

			// Register all Events types names.
			for (const auto &it : _namesEventMap)
			{
				const nameEntry &eventEntry = it.second;

				pcffile << "# " << eventEntry.fileName << ":" <<  eventEntry.line << '\n';
				pcffile << "EVENT_TYPE" << '\n';
				pcffile << "0 " << it.first << " " << eventEntry.name << '\n';

				// Create a "VALUES" sections if some value is registered for this event
				if (!eventEntry._namesValuesMap.empty())
				{
					pcffile << "VALUES" << '\n';
					for (const auto &itValues : eventEntry._namesValuesMap)
						pcffile << itValues.first << " "
						        << eventEntry.name << ":" << itValues.second.name << '\n';
				}

				pcffile << '\n';

			}
			pcffile.close();
		}

	private:
		/** Name used when none is given: "<file name>:<line>". */
		static std::string defaultName(const std::string &fileName, size_t line)
		{
			return std::filesystem::path(fileName).filename().string() + ":" + std::to_string(line);
		}

		mutable std::shared_mutex _namesMutex;                    /**< protects the two maps below */
		EventId _counter = maxUserEvent;                          /**< counter for automatic function registration */
		std::map<EventId, nameEntry> _namesEventMap;              /**< map with the events names */
		std::map<std::string, EventId, std::less<>> _nameToEventId; /**< reverse map: name → event ID; std::less<> enables heterogeneous lookup with std::string_view */
	}; // NameSet


	/** BufferSet container

	   This is container stores the buffer for every thread. in a map <tid,
	   Buffer> This is intended to remember the tid to reuse the Buffer because
	   the tid is usually recycled after a thread is deleted.
	   Owned by Global, which flushes every buffer at exit. */
	class BufferSet {
		std::shared_mutex _mapMutex;             /**< mutex needed to access the _eventsMap */
		std::map<size_t, Buffer> _eventsMap;     /**< tid -> Buffer */

		uint32_t _tcounter = 1;                  /**< tid counter always > 0 */

	public:

		void createROW(const std::string &traceDirectory) const
		{
			const std::string hostname = detail::getHostName();
			const int ncores = detail::getNumberOfCores();
			const size_t nthreads = _tcounter - 1;

			// ROW File
			std::ofstream rowfile(traceDirectory + "/Trace.row", std::ios::out);

			rowfile << "LEVEL CPU SIZE " << ncores << '\n';
			for (int i = 1; i <= ncores; ++i)
				rowfile << i << "." << hostname << '\n';

			rowfile << "\nLEVEL NODE SIZE 1" << '\n';
			rowfile << hostname << '\n';

			rowfile << "\nLEVEL THREAD SIZE " << nthreads << '\n';
			for (size_t i = 1; i <= nthreads; ++i)
				rowfile << "THREAD 1.1." << i << '\n';
			rowfile.close();
		}


		/** Get the Buffer_t associated with a thread id hash

		   The threadIds are usually reused after a thread is destroyed.
		   Opening/closing files on every thread creation/deletion may be too
		   expensive; especially if the threads are created destroyed very
		   frequently.

		   We keep the associative map <tid, Buffer> in order to reuse Buffer
		   and only execute IO operations when the buffer is full or at the end
		   of the execution.

		   The extra cost for this is that we need to take a lock once (on
		   thread construction or when emitting the first event from a thread)
		   in order to get it's associated buffer.  This function is responsible
		   to take the lock and return the associated buffer.  When a threadId
		   is seen for a first time this function creates the new entry in the
		   map, construct the Buffer and assign an ordinal id for it.  Any
		   optimization here will be very welcome. */
		Buffer &getThreadBuffer(size_t tid);

	}; // BufferSet


#ifdef __linux__
	/** Descriptor for a supported perf event: its perf list name, type, and config.
	    Entries must be kept sorted by name so the constructor can use
	    std::lower_bound for a single O(log n) lookup. */
	struct PerfCounterSpec
	{
		std::string_view name;
		uint32_t type;
		uint64_t config;
		bool countKernel = false;  //!< exclude_kernel=0; needs perf_event_paranoid <= 1

		constexpr bool operator<(std::string_view other) const { return name < other; }
	};

	/** All supported perf counters (hardware and software), sorted by name.
	    Opened with pid=0, cpu=-1: the kernel attaches each event to the calling
	    thread and transparently saves/restores the counter on context switches
	    and CPU migrations, so deltas always reflect only this thread's activity
	    regardless of which core it runs on.

	    The scheduler emits context-switches and cpu-migrations in kernel
	    mode: with exclude_kernel they always read 0. */
	constexpr PerfCounterSpec allCounters[] = {
		{"branch-instructions",     PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_INSTRUCTIONS},
		{"branch-misses",           PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES},
		{"bus-cycles",              PERF_TYPE_HARDWARE, PERF_COUNT_HW_BUS_CYCLES},
		{"cache-misses",            PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES},
		{"cache-references",        PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_REFERENCES},
		{"context-switches",        PERF_TYPE_SOFTWARE, PERF_COUNT_SW_CONTEXT_SWITCHES, true},
		{"cpu-clock",               PERF_TYPE_SOFTWARE, PERF_COUNT_SW_CPU_CLOCK},
		{"cpu-cycles",              PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
		{"cpu-migrations",          PERF_TYPE_SOFTWARE, PERF_COUNT_SW_CPU_MIGRATIONS, true},
		{"instructions",            PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
		{"major-faults",            PERF_TYPE_SOFTWARE, PERF_COUNT_SW_PAGE_FAULTS_MAJ},
		{"minor-faults",            PERF_TYPE_SOFTWARE, PERF_COUNT_SW_PAGE_FAULTS_MIN},
		{"page-faults",             PERF_TYPE_SOFTWARE, PERF_COUNT_SW_PAGE_FAULTS},
		{"stalled-cycles-backend",  PERF_TYPE_HARDWARE, PERF_COUNT_HW_STALLED_CYCLES_BACKEND},
		{"stalled-cycles-frontend", PERF_TYPE_HARDWARE, PERF_COUNT_HW_STALLED_CYCLES_FRONTEND},
		{"task-clock",              PERF_TYPE_SOFTWARE, PERF_COUNT_SW_TASK_CLOCK},
	};

	class PerfCounter;  // full definition after Global is complete
#endif

	/** Class for thread local singleton.

		This class will be allocated in a copy/thead in order to perform the
		events emission completely thread free.  The constructor of this object
		takes place the first time an event is emitted from some thread; so it
		is not very accurate to use it to measure total thread
		duration. However, it is the best we have until we can enforce some
		thread hooks. */
	class InfoThread {
	public:
		Buffer &eventsBuffer;

		/** Thread local Info initialization.

			The class is actually constructed the first time the thread local
			variables is accesses. But the buffer is not destroyed on thread
			finalization because the same threadID may be reused in the future.
			This emits the thread start event. */
		InfoThread();

		~InfoThread();

		/** Emit the thread stop event, once. */
		void stop();

		/// Outlives this object: ~Global runs before or after ~InfoThread, depending on the platform.
		static inline thread_local bool stopped = false;

#ifdef __linux__
		/** Returns the shared PerfCounter for the given counter names on this thread,
		    creating and resetting it once if it does not yet exist.
		    All INSTRUMENT_PERF call sites with the same names share one FD and one
		    reset point, so emitted values are thread-absolute. */
		PerfCounter &getOrCreatePerfCounter(std::initializer_list<const char *> names);
	private:
		std::map<std::vector<std::string>, std::unique_ptr<PerfCounter>> _perfCounters;
#endif
	}; // InfoThread


	/** Info container with global variables.

		This gives access to the thread and global static variables.  It owns
		the buffers and the names, and writes the trace files at exit. */
	class Global {
		/** Static utility function to build the trace directory */
		static std::string getTraceDirectory(uint64_t systemTimePoint)
		{
			const time_t localTime = static_cast<time_t>(systemTimePoint);

			const std::tm localTm = detail::getLocalTime(localTime);

			std::stringstream ss;
			ss << "TRACEDIR_" << std::put_time(&localTm, "%Y-%m-%d_%H_%M_%S") << "_" << detail::getPid();
			return ss.str();
		}

	public:

		static InfoThread &getInfoThread()
		{
			thread_local static InfoThread threadInfo;
			return threadInfo;
		}

		Global()
			: startSystemTimePoint(std::chrono::time_point_cast<std::chrono::seconds>(std::chrono::system_clock::now()).time_since_epoch().count())
			, traceDirectory(getTraceDirectory(startSystemTimePoint))
			, _buffersSet()
			, _namesSet()
			, threadEventID(_namesSet.registerEventName("ThreadRunning"))
			, mutexID(_namesSet.registerEventName("mutex"))
			, flushEventID(_namesSet.registerEventName("ProfilerFlush"))
		{
			// Create the directory
			if (!std::filesystem::create_directory(traceDirectory))
				throw profilerError("Cannot create traces directory: " + traceDirectory);

			_namesSet.registerValueName("Waiting", "", 0, mutexID, mutexWaitingValue);
			_namesSet.registerValueName("Writing", "", 0, flushEventID, 1);

#ifdef __linux__
			// Pre-register all known perf counter names so their IDs are assigned
			// deterministically at startup, regardless of which counters are actually
			// opened at runtime.  Syscall tracepoints are dynamic and registered on
			// first use by PerfCounter.
			for (const PerfCounterSpec &spec : allCounters)
				_namesSet.registerEventName(std::string(spec.name));
#endif

			// getInfoThread() is NOT called here: InfoThread's constructor calls
			// getInfoGlobal(), which would re-enter this constructor and trigger
			// a recursive_init_error. InfoThread initializes lazily on the first
			// instrumented call, at which point Global is already fully constructed.
		}

		~Global()
		{
			detail::killPool(); // kills the thread pool when needed.

			if (!InfoThread::stopped)
				getInfoThread().stop();

			_buffersSet.createROW(traceDirectory);

			_namesSet.createPCF(traceDirectory);

			std::cout << "# Profiler TraceDir: " << traceDirectory
			          << " (clock: " << (detail::useCounter ? "hardware counter" : "steady_clock") << ")" << std::endl;
		}

		static Global & getInfoGlobal()
		{
			static Global instance;
			return instance;
		}

		const uint64_t startSystemTimePoint;
		const std::string traceDirectory;

		BufferSet _buffersSet;    // Buffers register
		NameSet _namesSet;        // Events names register

		const EventId threadEventID;
		const EventId mutexID;
		const EventId flushEventID;  //!< 1 while a thread writes its buffer, 0 after

		static constexpr EventId mutexWaitingValue = 1;  //!< mutexID value while waiting for a lock

	};

	/** Reference to the global profiler instance.
	    Declaring it here (after Global is fully defined) ensures every
	    translation unit that includes this header initializes the profiler
	    before main() starts, while avoiding the static-initialization-order
	    fiasco. */
	inline Global & infoGlobal = Global::getInfoGlobal();

	/** Register an event name; returns its id.
	    A name that is already registered returns the existing id. */
	inline EventId registerEvent(
		const std::string &name, const std::string &fileName, size_t line,
		EventId event = EventId()
	) {
		return infoGlobal._namesSet.registerEventName(name, fileName, line, event);
	}

	/** Register a name for \a value of \a event; returns \a value. */
	inline EventId registerValue(
		std::string_view name, const std::string &fileName, size_t line,
		EventId event, EventId value
	) {
		return infoGlobal._namesSet.registerValueName(std::string(name), fileName, line, event, value);
	}

	/** Register a function event and name its value 1; returns the event id.
	    An empty \a name selects \a signature. */
	inline EventId registerFunction(
		std::string_view name, const char *signature, const char *function,
		const std::string &fileName, size_t line
	) {
		const EventId id = registerEvent(
			std::string(name.empty() ? std::string_view(signature) : name), fileName, line);
		registerValue(function, fileName, line, id, 1);
		return id;
	}


	/** Guard class (more info in the constructor docstring).

		This is a tricky variable to rely event pairs emission (start-end) with
		RAII. This simplifies instrumentation on the user side and may rely on
		the instrumentation macro.  The constructor emits an event that will be
		paired with the equivalent one emitted in the destructor. */
	class ProfilerGuard {
		const EventId _id;  //< Event id for this guard. remembered to emit on the destructor

	public:
		// Profile guard should be unique and not transferable.
		ProfilerGuard(ProfilerGuard &&) = delete;
		ProfilerGuard(const ProfilerGuard &) = delete;
		ProfilerGuard& operator=(const ProfilerGuard &) = delete;

		//! Guard constructor
		ProfilerGuard(EventId id, EventValue value)
			: _id(id)
		{
			PROFILER_ASSERT(value != 0);
			Global::getInfoThread().eventsBuffer.emplaceEvent(_id, value);
		}

		//! Guard destructor
		~ProfilerGuard()
		{
			Global::getInfoThread().eventsBuffer.emplaceEvent(_id, 0);
		}

	}; // ProfilerGuard


	/** Intrumented mutex

		This is an intrumented mutex wrapper intended to register information
		about lock contentions.

		At most 65534 mutexes per run (16-bit ids, never reused); the
		constructor throws profilerError beyond that.
		*/
	class mutex {
	public:
		mutex()
			: _id(nextId())
		{
			registerValue("mutex_" + std::to_string(_id), "", 0, infoGlobal.mutexID, _id);
		}

		mutex(const mutex &) = delete;

		void lock()
		{
			emit(Global::mutexWaitingValue);
			_lock.lock();
			emit(_id);
		}

		void unlock()
		{
			_lock.unlock();
			emit(0);
		}

		bool try_lock()
		{
			const bool locked = _lock.try_lock();
			if (locked)
				emit(_id);
			return locked;
		}

	private:
		static void emit(EventValue value)
		{
			Global::getInfoThread().eventsBuffer.emplaceEvent(infoGlobal.mutexID, value);
		}

		static EventId nextId()
		{
			const uint64_t id = _counter.fetch_add(1, std::memory_order_relaxed);
			if (id > NameSet::maxEvent)
				throw profilerError(
					"Too many profiler::mutex objects: at most "
					+ std::to_string(NameSet::maxEvent - Global::mutexWaitingValue)
					+ " can be constructed per run");
			return static_cast<EventId>(id);
		}

		/// Starts after the reserved values; 64 bits to detect exhaustion.
		static inline std::atomic<uint64_t> _counter = Global::mutexWaitingValue + 1;

		const EventId _id;
		std::mutex _lock;
	};

#ifdef __linux__
	/** Wrapper around a Linux perf event group.

	    Opens N counters as a kernel group: the first as leader
	    (read_format=PERF_FORMAT_GROUP), the rest as members.  A single
	    ::read(leader_fd) returns all N values atomically.

	    The group is reset to zero at construction via
	    PERF_EVENT_IOC_RESET, so emitAll() emits absolute values since
	    that reset — no baseline tracking is needed.

	    Opened with pid=0, cpu=-1: each event follows the calling thread
	    across CPU migrations.

	    If any perf_event_open call fails, all FDs are closed and the
	    constructor throws profilerError.  No fallback to standalone
	    counters.

	    At most maxGroupSize counters per instance; enforced at the call
	    site by a static_assert in INSTRUMENT_PERF. */
	class PerfCounter
	{
	public:
		static constexpr size_t maxGroupSize = 4;

	private:
		int _fd = -1;

		std::array<int, maxGroupSize>              _memberFds {};
		std::array<EventId, maxGroupSize>          _ids {};
		size_t                                     _n = 0;

		/** Low-level wrapper around perf_event_open.
		    groupFd == -1: open as group leader and set PERF_FORMAT_GROUP.
		    groupFd >= 0: open as group member. */
		static int openPerfEvent(uint32_t type, uint64_t config, bool excludeKernel, int groupFd) noexcept
		{
			perf_event_attr attr{};
			attr.type           = type;
			attr.size           = sizeof(perf_event_attr);
			attr.config         = config;
			attr.read_format    = (groupFd < 0) ? static_cast<uint64_t>(PERF_FORMAT_GROUP) : 0ULL;
			attr.exclude_kernel = excludeKernel ? 1u : 0u;
			attr.exclude_hv     = excludeKernel ? 1u : 0u;
			return static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, groupFd, 0));
		}

		/** Current perf_event_paranoid level, for error messages. */
		static std::string describeParanoid()
		{
			if (int val = 0; std::ifstream("/proc/sys/kernel/perf_event_paranoid") >> val)
				return "perf_event_paranoid is " + std::to_string(val);
			return "perf_event_paranoid is not readable";
		}

		/** Returns a hint string for common group-open errno values. */
		static std::string groupOpenHint(int err)
		{
			if (err == EINVAL)
				return " (counters may be incompatible types;"
				       " hardware and software counters cannot be grouped on most kernels)";
			if (err == ENOENT)
				return " (hardware PMU not available;"
				       " this counter may not be supported by the CPU or hypervisor)";
			if (err == EACCES || err == EPERM)
				return " (" + describeParanoid() + "; user-space counters require <= 2,"
				       " counters that include kernel activity and syscall tracepoints"
				       " require <= 1; or grant CAP_PERFMON)";
			return {};
		}

		/** Search the kernel tracing filesystem for the tracepoint ID of a syscall.

		    Tracepoint IDs are assigned dynamically by the kernel at boot so they
		    cannot live in a static table; they must be read from tracefs at runtime.

		    Returns the ID (always > 0) if found and readable.
		    Throws profilerError if the syscall name is unknown, or if tracefs
		    or the id file is not readable. */
		static uint64_t findSyscallTracepointId(std::string_view syscallName)
		{
			const std::string entryName = "sys_enter_" + std::string(syscallName);
			bool accessible = false;

			for (const char *base : {"/sys/kernel/tracing", "/sys/kernel/debug/tracing"}) {
				const std::string syscallsDir = std::string(base) + "/events/syscalls";
				const std::string entryDir = syscallsDir + "/" + entryName;

				// error_code: no exception when tracefs is not mounted or not accessible.
				std::error_code ec;
				if (!std::filesystem::exists(syscallsDir, ec))
					continue;
				accessible = true;

				if (!std::filesystem::exists(entryDir, ec))
					continue;

				// Tracepoint exists; try to read its id file.
				// This may still fail with EACCES on locked-down systems.
				if (uint64_t traceId = 0; std::ifstream(entryDir + "/id") >> traceId)
					return traceId;
				throw profilerError(
					"INSTRUMENT_PERF: syscall tracepoint 'syscall:" + std::string(syscallName)
					+ "' exists in tracefs but its id file is not readable"
					" (check the tracefs permissions)");
			}

			if (!accessible)
				throw profilerError(
					"INSTRUMENT_PERF: cannot look up 'syscall:" + std::string(syscallName)
					+ "': tracefs is not readable (/sys/kernel/tracing is root-only by default)");

			throw profilerError("INSTRUMENT_PERF: unknown syscall 'syscall:" + std::string(syscallName) + "'");
		}

		/** What perf_event_open needs for one counter, plus its profiler event id. */
		struct Resolved
		{
			uint32_t type;
			uint64_t config;
			bool excludeKernel;
			EventId id;
		};

		/** Resolve a counter name: "syscall:<name>" or an entry of allCounters.
		    Throws profilerError if the name is not supported. */
		static Resolved resolve(std::string_view name)
		{
			static constexpr std::string_view syscallPrefix = "syscall:";
			if (name.substr(0, syscallPrefix.size()) == syscallPrefix)
				// Tracepoints fire in kernel space: exclude_kernel must be 0.
				return {PERF_TYPE_TRACEPOINT,
				        findSyscallTracepointId(name.substr(syscallPrefix.size())),
				        false,
				        registerEvent(std::string(name), "", 0)};

			const auto it = std::lower_bound(std::begin(allCounters), std::end(allCounters), name);
			if (it == std::end(allCounters) || it->name != name)
				throw profilerError("INSTRUMENT_PERF: unsupported counter '" + std::string(name) + "'");

			return {it->type, it->config, !it->countKernel,
			        infoGlobal._namesSet.lookupEventName(name)};
		}

		/** Close all open FDs and reset _fd to -1. */
		void closeAll() noexcept
		{
			if (_fd >= 0) { ::close(_fd); _fd = -1; }
			for (int &fd : _memberFds)
				if (fd >= 0) { ::close(fd); fd = -1; }
		}

		/** Returns the human-readable PMU class name for a PERF_TYPE_* constant. */
		static std::string_view typeName(uint32_t type) noexcept
		{
			switch (type)
			{
				case PERF_TYPE_HARDWARE:   return "hardware";
				case PERF_TYPE_SOFTWARE:   return "software";
				case PERF_TYPE_TRACEPOINT: return "tracepoint";
				default:                   return "unknown";
			}
		}

	public:
		explicit PerfCounter(const std::vector<std::string> &names)
		{
			_n = names.size();
			_memberFds.fill(-1);

			// Pass 1: resolve the names and check group type compatibility.
			// All counters in a perf event group must share the same PMU
			// (hardware, software, or tracepoint — mixing is not supported).
			std::array<Resolved, maxGroupSize> counters;
			for (size_t i = 0; i < _n; ++i)
			{
				counters[i] = resolve(names[i]);
				_ids[i] = counters[i].id;
				if (counters[i].type != counters[0].type)
					throw profilerError(
						"INSTRUMENT_PERF: cannot mix " + std::string(typeName(counters[0].type))
						+ " and " + std::string(typeName(counters[i].type))
						+ " counters in one group (different PMUs)");
			}

			// Pass 2: open FDs.  Nothing was opened before this point.
			for (size_t i = 0; i < _n; ++i)
			{
				const int fd = openPerfEvent(
					counters[i].type, counters[i].config, counters[i].excludeKernel, _fd);
				if (fd < 0)
				{
					const int err = errno;
					closeAll();
					throw profilerError(
						"INSTRUMENT_PERF: failed to open counter '" + names[i]
						+ "' in group " + formatGroup(names) + ": "
						+ strerror(err) + groupOpenHint(err));
				}

				if (i == 0)
					_fd = fd;
				else
					_memberFds[i - 1] = fd;
			}

			ioctl(_fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
		}

		~PerfCounter() noexcept { closeAll(); }

		PerfCounter(const PerfCounter &) = delete;
		PerfCounter & operator=(const PerfCounter &) = delete;

		/** Formats counter names as "['a', 'b']" for error messages. */
		static std::string formatGroup(const std::vector<std::string> &names)
		{
			std::string s = "[";
			for (size_t i = 0; i < names.size(); ++i) {
				if (i > 0) s += ", ";
				s += "'" + names[i] + "'";
			}
			return s + "]";
		}

		/** Read all N counters in one syscall and emit their absolute values
		    since reset.  A failed read emits zeros. */
		void emitAll(Buffer &buf) const
		{
			// buffer[0] == nr; counter values at [1.._n]
			std::array<uint64_t, 1 + maxGroupSize> buffer;
			const size_t size = (1 + _n) * sizeof(uint64_t);
			if (::read(_fd, buffer.data(), size) != static_cast<ssize_t>(size))
				buffer.fill(0);

			std::array<std::pair<EventId, EventValue>, maxGroupSize> events;
			for (size_t i = 0; i < _n; ++i)
				events[i] = {_ids[i], buffer[i + 1]};
			buf.emplaceMultipleEvents(events.data(), _n);
		}
	};

	inline PerfCounter &InfoThread::getOrCreatePerfCounter(
		std::initializer_list<const char *> names)
	{
		std::vector<std::string> key(names.begin(), names.end());
		std::sort(key.begin(), key.end());

		const auto it = _perfCounters.find(key);
		if (it != _perfCounters.end())
			return *it->second;

		// Reject any new group that shares a counter name with an existing group
		// but is not identical to it.  Two independent groups that count the same
		// event produce independent FDs with different reset points, making their
		// values incomparable in the trace.
		for (const auto &[existingKey, ignored] : _perfCounters)
		{
			std::vector<std::string> overlap;
			std::set_intersection(
				key.begin(), key.end(),
				existingKey.begin(), existingKey.end(),
				std::back_inserter(overlap));
			if (!overlap.empty())
				throw profilerError(
					"INSTRUMENT_PERF: counter group " + PerfCounter::formatGroup(key)
					+ " overlaps with existing group " + PerfCounter::formatGroup(existingKey)
					+ " on counter(s) " + PerfCounter::formatGroup(overlap)
					+ "; each counter name must belong to at most one group per thread"
					" — use the identical counter combination at every call site"
					" that includes " + PerfCounter::formatGroup(overlap));
		}

		auto [newIt, ok] = _perfCounters.emplace(key, std::make_unique<PerfCounter>(key));
		return *newIt->second;
	}
#endif // __linux__

	// ==================================================
	// Outline function definitions (depend on Global).
	// ==================================================

	// =================== BufferSet ===========================================

	inline Buffer &BufferSet::getThreadBuffer(size_t tid)
	{
		// We attempt to take the read lock first. If this tid was
		// already used, the buffer must be already created, and we
		// don't need the exclusive access.
		{
			std::shared_lock sharedlock(_mapMutex);
			if (auto it = _eventsMap.find(tid); it != _eventsMap.end())
				return it->second;
		}

		// === else === create new entry: <tid, id>
		// Else, this is the first time we use this tid, so, we need
		// exclusive access to modify the map. So, let's release the
		// read lock and try to take the write (unique) lock.
		std::unique_lock uniquelock(_mapMutex); // Now lock exclusively

		const std::string filename
			= infoGlobal.traceDirectory + "/Trace_" + std::to_string(_tcounter) + ".bin";

		auto [it, inserted] = _eventsMap.try_emplace(
			tid, _tcounter, tid, filename, infoGlobal.startSystemTimePoint, infoGlobal.flushEventID
		);

		if (inserted)
			++_tcounter;

		return it->second;
	}

	// =================== InfoThread ==========================================
	inline InfoThread::InfoThread()
		: eventsBuffer(infoGlobal._buffersSet.getThreadBuffer(
			std::hash<std::thread::id>()(std::this_thread::get_id())))
	{
		eventsBuffer.emplaceEvent(infoGlobal.threadEventID, 1);
	}

	inline InfoThread::~InfoThread()
	{
		stop();
	}

	inline void InfoThread::stop()
	{
		if (stopped)
			return;

		eventsBuffer.emplaceEvent(infoGlobal.threadEventID, 0);
		stopped = true;
	}


} // profiler


/** \defgroup public interface
	\brief The instrumentation macros

	Here starts what is intended to be the public interface:
	A set of macros that generate instrumentation when PROFILER_ENABLED > 0
	otherwise they expand to nothing.
   @{
*/

#define PROFILER_TOKEN_PASTE(x, y) x##y
#define PROFILER_CAT(X,Y) PROFILER_TOKEN_PASTE(X,Y)

/** Shared body of the *_UPDATE macros: emit VALUE on event ID; name it on first use. */
#define PROFILER_UPDATE(ID, VALUE, ...)                                             \
	do {                                                                            \
		const profiler::EventValue profiler_value = VALUE;                          \
		[[maybe_unused]] static const profiler::EventId profiler_registered =       \
			profiler::registerValue(std::string_view(__VA_ARGS__), __FILE__, __LINE__, \
				ID, static_cast<profiler::EventId>(profiler_value));                \
		profiler::Global::getInfoThread().eventsBuffer.emplaceEvent(              \
			ID, profiler_value);                                                    \
	} while (0)

/** Emit VALUE on the event called NAME.

   NAME is a constant string, read once; the same name anywhere in the
   program is the same event.  VALUE is read on every call. */
#define INSTRUMENT_EVENT(NAME, VALUE)                                               \
	do {                                                                            \
		static const profiler::EventId profiler_event_id =                          \
			profiler::registerEvent(NAME, __FILE__, __LINE__);                      \
		profiler::Global::getInfoThread().eventsBuffer.emplaceEvent(              \
			profiler_event_id, VALUE);                                              \
	} while (0)

/** Instrument a named scope.

   TAG is a plain identifier used as the event name and to connect
   INSTRUMENT_SCOPE_UPDATE calls to this scope. VALUE is the numeric value
   emitted on entry (must be != 0). The end event (value = 0) is emitted
   automatically when the scope exits. */
#define INSTRUMENT_SCOPE(TAG, VALUE)                                                \
	static const profiler::EventId PROFILER_CAT(profiler_scope_id_,TAG) =           \
		profiler::registerEvent(#TAG, __FILE__, __LINE__);                          \
	profiler::ProfilerGuard PROFILER_CAT(profiler_guard_,TAG)(                      \
		PROFILER_CAT(profiler_scope_id_,TAG), VALUE)

/** Emit a new value on the event opened by INSTRUMENT_SCOPE(TAG, ...).

   Must be called in the same scope or a nested scope after INSTRUMENT_SCOPE(TAG).
   VALUE is the numeric value to emit (must be != 0); it is read on every call.
   An optional constant string names the first value emitted; otherwise
   __FILE__:__LINE__ is used. */
#define INSTRUMENT_SCOPE_UPDATE(TAG, VALUE, ...)                                    \
	PROFILER_UPDATE(PROFILER_CAT(profiler_scope_id_,TAG), VALUE, __VA_ARGS__)

/** Main macro to instrument functions.

   This macro creates a new event value = 1 for the profiler_function_id event.
   The event start is emitted when the macro is called and extend until the
   calling scope finalizes.
   This is intended to be called immediately after a function starts.
   The optional name is read once: it must be constant. */
#define INSTRUMENT_FUNCTION(...)                                                    \
	static const profiler::EventId profiler_function_id =                           \
		profiler::registerFunction(std::string_view(__VA_ARGS__),                   \
			PROFILER_FUNC_NAME, __func__, __FILE__, __LINE__);                      \
	profiler::ProfilerGuard profiler_function_guard(profiler_function_id, 1)


/** Emit a new value on the event opened by INSTRUMENT_FUNCTION.

	Must be called in a scope already instrumented by INSTRUMENT_FUNCTION —
	it references profiler_function_id which that macro declares. A missing
	INSTRUMENT_FUNCTION will produce a compiler error:
	  "undeclared identifier 'profiler_function_id'"
	An optional constant string names the first value emitted; otherwise
	__FILE__:__LINE__ is used.
	@param VALUE the numeric value for the event (must be != 0 and != 1);
	it is read on every call. */
#define INSTRUMENT_FUNCTION_UPDATE(VALUE, ...)                                      \
	PROFILER_UPDATE(profiler_function_id, VALUE, __VA_ARGS__)

/** Emit one or more hardware/software performance counter values.

    Accepts 1–4 counter name strings (matching names shown in `perf list`
    or "syscall:<name>" for syscall tracepoints).  All counters at a given
    call site are opened as a single kernel perf event group so that one
    ::read() syscall returns all values atomically.  Each counter produces
    its own EventEntry sharing the same _time and _core.

    A thread_local PerfCounter group is opened once per (call site, thread).
    The group is reset to zero at construction; subsequent calls emit
    absolute values since that reset.

    If the group cannot be opened a profilerError is thrown.
    Counter names are read once per thread: they must be constant.

    Only available on Linux. On other platforms this macro expands to nothing. */
#ifdef __linux__
#define INSTRUMENT_PERF(...)                                                          \
	do {                                                                              \
		static_assert(profiler::detail::countArguments(__VA_ARGS__) >= 1,             \
			"INSTRUMENT_PERF: at least one counter name is required");                \
		static_assert(profiler::detail::countArguments(__VA_ARGS__)                   \
		              <= profiler::PerfCounter::maxGroupSize,                         \
			"INSTRUMENT_PERF: at most 4 counters per call");                          \
		thread_local static profiler::PerfCounter &profiler_perf_counter =            \
			profiler::Global::getInfoThread().getOrCreatePerfCounter({__VA_ARGS__});  \
		profiler_perf_counter.emitAll(                                                \
			profiler::Global::getInfoThread().eventsBuffer);                          \
	} while (0)
#else
#define INSTRUMENT_PERF(...) do {} while (0)
#endif

//!@}

#undef PROFILER_ASSERT

#else // PROFILER_ENABLED

#include <mutex>

// Each use still needs its ';', so no empty statement is left behind.
#define INSTRUMENT_EVENT(...) do {} while (0)
#define INSTRUMENT_SCOPE(...) static_assert(true, "")
#define INSTRUMENT_SCOPE_UPDATE(...) do {} while (0)
#define INSTRUMENT_FUNCTION(...) static_assert(true, "")
#define INSTRUMENT_FUNCTION_UPDATE(...) do {} while (0)
#define INSTRUMENT_PERF(...) do {} while (0)

namespace profiler {
	using mutex = std::mutex;
}

#endif // PROFILER_ENABLED

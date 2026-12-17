#pragma once

#if PROFILER_ENABLED > 0

#include <iostream>
#include <string.h>
#include <vector>
#include <fstream>
#include <cstdlib>
#include <cerrno>
#include <system_error>
#include <chrono>
#include <atomic>
#include <mutex>
#include <thread>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <map>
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

#if (defined(WIN32) || defined(_WIN32) || defined(__WIN32)) && !defined(__CYGWIN__)

#include <windows.h>
#include <processthreadsapi.h>
#include <winbase.h>

namespace {
	inline int getNumberOfCores() {
		SYSTEM_INFO sysinfo;
		GetSystemInfo(&sysinfo);
		return sysinfo.dwNumberOfProcessors;
	}

	//! Return the cpuID starting by 1
	inline unsigned int getCPUId()
	{
		return GetCurrentProcessorNumber() + 1;
		// PROCESSOR_NUMBER procNumber;
		// GetCurrentProcessorNumberEx(&procNumber);
		// return procNumber.Group * 64 + procNumber.Number + 1;
	}

	inline std::string getHostName()
	{
		char   infoBuf[MAX_COMPUTERNAME_LENGTH + 1];
		DWORD  bufCharCount = sizeof(infoBuf);

		// Get and display the name of the computer.
		if (!GetComputerNameA( infoBuf, &bufCharCount ) )
			{
				perror("GetComputerName failed");
				abort();
			}

		return infoBuf;
	}

	inline int getPid()
	{
		return GetCurrentProcessId();
	}

	// In MSWindows this seems possible, but unneeded.
	inline void killPool()
	{
	}

	#ifdef _MSC_VER
	#define FUNC_NAME __FUNCSIG__
	#else  // MinGW
	#define FUNC_NAME __PRETTY_FUNCTION__
	#endif
}

#elif defined(__linux__) || defined(__CYGWIN__)

#include <unistd.h>
#include <sched.h>
#include <algorithm>
#include <array>
#include <numeric>

#ifdef __linux__  // perf counters
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#endif

#ifdef __CYGWIN__
extern "C" int sched_getcpu(void);  // <sched.h> hides it without _GNU_SOURCE
#endif

#ifdef _PSTL_PAR_BACKEND_TBB // This macro is defined in gcc libraries
#include <oneapi/tbb/global_control.h>
#include <new>
#endif

namespace {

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

	#define FUNC_NAME __PRETTY_FUNCTION__

}

#else

#error "Profiler.hpp supports only Windows, Linux and Cygwin"

#endif // platform

// Not anonymous: the statics must be shared by all translation units.
namespace profiler::detail {

	//! Get nanoseconds since the trace begins for a given timePoint
	inline uint64_t getNanoseconds()
	{
		// Store the very first time we enter this function and then return the
		// number of nanoseconds AFTER this first call.
		static const std::chrono::steady_clock::time_point begin
			= std::chrono::steady_clock::now();

		thread_local std::chrono::steady_clock::time_point last
			= std::chrono::steady_clock::now();

		std::chrono::steady_clock::time_point current
			= std::chrono::steady_clock::now();

		if (current < last)
			throw std::runtime_error("Consecutive time error");

		last = current;

		return std::chrono::duration_cast<std::chrono::nanoseconds>(current - begin).count();
	}


}

namespace profiler {

	constexpr size_t bSize = (1 << 20);  //! Default buffer size in bytes (1Mb)

	/** Type used for event IDs and sub-value indices throughout the profiler. */
	using EventId = uint16_t;

	/** Type used for event measurement values; EventEntry stores 48 bits. */
	using EventValue = uint64_t;

	inline constexpr EventValue maxEventValue = (EventValue{1} << 48) - 1;
	inline constexpr uint64_t maxEventTime = (uint64_t{1} << 48) - 1;  // ns, ~78 hours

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

	/** Buffer class to store the events.

		This class will always have a file associated to it to flush all the
		data when needed.  There will be 1 Buffer/Core in order to make the
		tracing events registration completely lock free. */
	class Buffer {

		/** Header struct

			This is the struct that will be written in the header of the
			file. This is update don every flush and keeps information needed in
			the head of the file to read it latter. */
		struct TraceHeader {
			const uint32_t _id;   // Can be ThreadID
			uint32_t _totalFlushed {0};
			const uint64_t _tid;
			uint64_t _startGTime;    /**< Start global time >*/

			TraceHeader(uint32_t id, uint64_t tid, uint64_t startGTime)
				: _id(id), _tid(tid), _startGTime(startGTime)
			{}

		};

		//! Event struct that will be reported (and saved into the traces files in binary format)
		/** I reserve all the negative values for internal events. And positive
			values for user/application events.
			Every starting event needs and end event. But I cannot ensure that they
			will be in the same cpu (due to thread migration), but they will in the
			same thread. So, I also save the threadId with every event in order to
			make a right reconstruction latter.

			16 bytes, no padding. One declared type so MSVC packs the bit-fields. */
		struct EventEntry {
			const uint64_t _time  : 48;
			const uint64_t _id    : 16;
			const uint64_t _core  : 16;
			const uint64_t _value : 48;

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

			EventEntry(EventId id, EventValue value, uint64_t time, uint16_t core)
				: _time(saturate(time, maxEventTime, "time", id, timeOverflowReported))
				, _id(id)
				, _core(core)
				, _value(saturate(value, maxEventValue, "value", id, valueOverflowReported))
			{
			}

			explicit EventEntry(EventId id, EventValue value)
				: EventEntry(id, value, detail::getNanoseconds(), getCPUId())
			{
			}
		};

		static_assert(sizeof(EventEntry) == 16 && alignof(EventEntry) == 8,
		              "EventEntry must be 16 bytes, 8-byte aligned, without padding");

		/** Maximum size for the buffers = 1Mb */
		static constexpr size_t _maxEntries = ( bSize + sizeof(EventEntry) - 1 ) / sizeof(EventEntry);

		const std::string _fileName;      //< Name of the binary file with trace information
		std::ofstream _file;		      //< fstream with file open; every write will be appended and binary. >/

		EventEntry *_entries {nullptr};   //< Buffer with entries; it will be flushed when the number of entries reach _maxEntries;
		size_t _nEntries {0};
		bool _writeFailed {false};        //< A write error was already reported for this file

		void flushBuffer()
		{
			if (_nEntries == 0)
				return;

			// We open the file the first time we need t flush the data.
			if (!_file.is_open()) {
				_file.open(_fileName, std::ios::out | std::ios::binary);

				// Reserve space for the header
				_file.write(reinterpret_cast<char *>(&_header), sizeof(TraceHeader));
			}

			for (size_t i = 1; i < _nEntries; ++i) {
				if (_entries[i - 1]._time > _entries[i]._time)
					std::cerr << "Two events are not time consecutive: " <<  std::to_string(i) << std::endl;
			}

			std::cout << "# Flushed: " << _fileName << " << " << _header._totalFlushed << " + " << _nEntries << std::endl;
			_header._totalFlushed += _nEntries;

			// Go to beginning and write the header
			_file.seekp(0, std::ios_base::beg);
			_file.write(reinterpret_cast<char *>(&_header), sizeof(TraceHeader));

			// Go to end and write the data
			_file.seekp(0, std::ios_base::end);
			_file.write(reinterpret_cast<char *>(_entries), _nEntries * sizeof(EventEntry));
			_file.flush();  // surface write errors now, not at close

			if (!_file && !_writeFailed) {
				_writeFailed = true;
				std::cerr << "Profiler error: cannot write " << _fileName << ": "
				          << std::generic_category().message(errno)
				          << "; this trace file is incomplete" << std::endl;
			}

			// Clear the buffer.
			_nEntries = 0;
		}

	public:
		// No copy
		Buffer(Buffer &&) = delete;
		Buffer(const Buffer &) = delete;
		Buffer &operator=(const Buffer &) = delete;

		Buffer(
			uint32_t id, uint64_t tid, const std::string &fileName, uint64_t startGTime
		) : _fileName(fileName)
			, _header(id, tid, startGTime)
		{
			// Reserve memory for the buffer.
			_entries = (EventEntry *) malloc(_maxEntries * sizeof(EventEntry));
			PROFILER_ASSERT(_entries);
		}

		~Buffer()
		{
			flushBuffer(); // Flush all remaining events
			free(_entries);
			_file.close(); // close the file only at the end.
		}

		void emplaceEvent(EventId id, EventValue value)
		{
			new (&_entries[_nEntries++]) EventEntry(id, value);

			if (_nEntries > 1 && _entries[_nEntries - 2]._time > _entries[_nEntries - 1]._time)
				throw profilerError("Registered event is not time consecutive: " + std::to_string(_nEntries - 1));

			PROFILER_ASSERT(_nEntries <= _maxEntries);
			if (_nEntries == _maxEntries)
				flushBuffer();
		}

		void emplaceMultipleEvents(const std::pair<EventId, EventValue> *events, size_t count)
		{
			const uint64_t t    = detail::getNanoseconds();
			const uint16_t core = static_cast<uint16_t>(getCPUId());
			for (size_t i = 0; i < count; ++i)
			{
				new (&_entries[_nEntries++]) EventEntry(events[i].first, events[i].second, t, core);

				if (_nEntries > 1 && _entries[_nEntries - 2]._time > _entries[_nEntries - 1]._time)
					throw profilerError("Registered event is not time consecutive: " + std::to_string(_nEntries - 1));

				PROFILER_ASSERT(_nEntries <= _maxEntries);
				if (_nEntries == _maxEntries)
					flushBuffer();
			}
		}

		TraceHeader _header;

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

			// Needed to compare entries
			bool operator==(const nameInfo &other) const
			{
				return name == other.name
					&& fileName == other.fileName
					&& line == other.line;
			}
			bool operator!=(const nameInfo &other) const
			{
				return !(*this == other);
			}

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
		#undef max
		static constexpr EventId maxUserEvent = std::numeric_limits<EventId>::max() / 2;
		static constexpr EventId maxEvent = std::numeric_limits<EventId>::max();

		EventId registerEventName(
			std::string eventName,
			const std::string &fileName = "profiler",
			size_t line = 0,
			EventId event = EventId()
		) {
			if (eventName.empty())
			{
				std::filesystem::path p(fileName);
				eventName = p.filename().string()+":"+std::to_string(line);
			}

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
			{
				std::filesystem::path p(fileName);
				valueName = p.filename().string()+":"+std::to_string(line);
			}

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
				= "Cannot cannot register event value: '" + valueName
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
			for (auto it : _namesEventMap)
			{
				const nameEntry &eventEntry = it.second;

				pcffile << "# " << eventEntry.fileName << ":" <<  eventEntry.line << std::endl;
				pcffile << "EVENT_TYPE" << std::endl;
				pcffile << "0 " << it.first << " " << eventEntry.name << std::endl;

				// Create a "VALUES" sections if some value is registered for this event
				if (!eventEntry._namesValuesMap.empty())
				{
					pcffile << "VALUES" << std::endl;
					for (auto itValues : eventEntry._namesValuesMap)
						pcffile << itValues.first << " "
						        << eventEntry.name << ":" << itValues.second.name << std::endl;
				}

				pcffile << std::endl;

			}
			pcffile.close();
		}

	private:
		mutable std::shared_mutex _namesMutex;                    /**< mutex needed to write in the global file */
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
		std::map<size_t, Buffer> _eventsMap;     /**< This map contains the relation tid->id */

		uint32_t _tcounter = 1;                  /**< tid counter always > 0 */

		friend EventId registerName(const std::string &name, EventId value);

	public:

		void createROW(const std::string &traceDirectory) const
		{
			const std::string hostname = getHostName();
			const int ncores = getNumberOfCores();
			const size_t nthreads = _tcounter - 1;

			// ROW File
			std::ofstream rowfile(traceDirectory + "/Trace.row", std::ios::out);

			rowfile << "LEVEL CPU SIZE " << ncores << std::endl;
			for (int i = 1; i <= ncores; ++i)
				rowfile << i << "." << hostname << std::endl;

			rowfile << "\nLEVEL NODE SIZE 1" << std::endl;
			rowfile << hostname << std::endl;

			rowfile << "\nLEVEL THREAD SIZE " << nthreads << std::endl;
			for (size_t i = 1; i <= nthreads; ++i)
				rowfile << "THREAD 1.1." << i << std::endl;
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
		const uint64_t _tid;
	public:
		Buffer &eventsBuffer;

		const uint32_t _id;

		/** Thread local Info initialization.

			The class is actually constructed the first time the thread local
			variables is accesses. But the buffer is not destroyed on thread
			finalization because the same threadID may be reused in the future.
			This emits an event of type 2 and value tid (which is always bigger
			than zero). */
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

		This gives access to the thread and global static variables. And only
		holds one pointer to the BufferSet object to avoid its premature
		deletion. */
	class Global {
		/** Static utility function to build the trace directory */
		static std::string getTraceDirectory(uint64_t systemTimePoint)
		{
			const time_t localTime = static_cast<time_t>(systemTimePoint);

			std::stringstream ss;
			ss << "TRACEDIR_" << std::put_time(std::localtime(&localTime), "%Y-%m-%d_%H_%M_%S") << "_" << getPid();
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
		{
			// Create the directory
			if (!std::filesystem::create_directory(traceDirectory))
				throw profilerError("Cannot create traces directory: " + traceDirectory);

			_namesSet.registerValueName("Waiting", "", 0, mutexID, mutexWaitingValue);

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
			killPool(); // kills the thread pool when needed.

			if (!InfoThread::stopped)
				getInfoThread().stop();

			_buffersSet.createROW(traceDirectory);

			_namesSet.createPCF(traceDirectory);

			std::cout << "# Profiler TraceDir: " << traceDirectory << std::endl;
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

		static constexpr EventId mutexWaitingValue = 1;  //!< mutexID value while waiting for a lock

	};

	/** Reference to the global profiler instance.
	    Declaring it here (after Global is fully defined) ensures every
	    translation unit that includes this header initializes the profiler
	    before main() starts, while avoiding the static-initialization-order
	    fiasco. */
	inline Global & infoGlobal = Global::getInfoGlobal();

	/** Public function to create new events.

	   This registers a new pair eventName -> value wrapping Object oriented
	   calls. */
	inline EventId registerName(
		const std::string &name,
		const std::string &fileName, size_t line,
		EventId event, EventId value
	) {
		if (value == 0)
			return infoGlobal._namesSet.registerEventName(name, fileName, line, event);
		else
			return infoGlobal._namesSet.registerValueName(name, fileName, line, event, value);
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

#define INSTRUMENT_EVENT(ID, VALUE) \
	profiler::Global::getInfoThread().eventsBuffer.emplaceEvent(ID, VALUE);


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
			registerName("mutex_" + std::to_string(_id), "", 0, infoGlobal.mutexID, _id);
		}

		mutex(const mutex &) = delete;

		void lock()
		{
			INSTRUMENT_EVENT(infoGlobal.mutexID, Global::mutexWaitingValue)
			_lock.lock();
			INSTRUMENT_EVENT(infoGlobal.mutexID, _id)
		}

		void unlock()
		{
			_lock.unlock();
			INSTRUMENT_EVENT(infoGlobal.mutexID, 0)
		}

		bool try_lock()
		{
			const bool locked = _lock.try_lock();
			if (locked) {
				INSTRUMENT_EVENT(infoGlobal.mutexID, _id)
			}
			return locked;
		}

	private:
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
	    PERF_EVENT_IOC_RESET, so readAll() returns absolute values since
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
		mutable std::array<uint64_t, 1 + maxGroupSize> _readBuf {};

		/** Low-level wrapper around perf_event_open.
		    groupFd == -1: open as group leader and set PERF_FORMAT_GROUP.
		    groupFd >= 0: open as group member. */
		static int openPerfEvent(uint32_t type, uint64_t config, bool excludeKernel, int groupFd) noexcept
		{
			perf_event_attr attr{
				.type           = type,
				.size           = sizeof(perf_event_attr),
				.config         = config,
				.read_format    = (groupFd < 0) ? static_cast<uint64_t>(PERF_FORMAT_GROUP) : 0ULL,
				.exclude_kernel = excludeKernel ? 1u : 0u,
				.exclude_hv     = excludeKernel ? 1u : 0u,
			};
			return static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, groupFd, 0));
		}

		/** Open a named hardware or software counter from the static table. */
		static std::pair<int, EventId> openNamedCounter(std::string_view name, int groupFd)
		{
			const auto it = std::lower_bound(std::begin(allCounters), std::end(allCounters), name);
			if (it == std::end(allCounters) || it->name != name)
				throw profilerError("INSTRUMENT_PERF: unsupported counter '" + std::string(name) + "'");
			return {openPerfEvent(it->type, it->config, !it->countKernel, groupFd),
			        infoGlobal._namesSet.lookupEventName(name)};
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
			bool listed = false;

			for (const char *base : {"/sys/kernel/tracing", "/sys/kernel/debug/tracing"}) {
				const std::string syscallsDir = std::string(base) + "/events/syscalls";

				// Use error_code to avoid exceptions when the tracing filesystem
				// root is inaccessible (e.g. debugfs not mounted).
				std::error_code ec;
				const std::filesystem::directory_iterator it(syscallsDir, ec);
				if (ec)
					continue;  // directory not accessible; try next base path
				listed = true;

				if (!std::any_of(it, std::filesystem::directory_iterator{},
					[&entryName](const auto &entry) {
						return entry.path().filename() == entryName;
					}))
					continue;

				// Tracepoint exists; try to read its id file.
				// This may still fail with EACCES on locked-down systems.
				if (uint64_t traceId = 0; std::ifstream(syscallsDir + "/" + entryName + "/id") >> traceId)
					return traceId;
				throw profilerError(
					"INSTRUMENT_PERF: syscall tracepoint 'syscall:" + std::string(syscallName)
					+ "' exists in tracefs but its id file is not readable"
					" (check the tracefs permissions)");
			}

			if (!listed)
				throw profilerError(
					"INSTRUMENT_PERF: cannot look up 'syscall:" + std::string(syscallName)
					+ "': tracefs is not readable (/sys/kernel/tracing is root-only by default)");

			throw profilerError("INSTRUMENT_PERF: unknown syscall 'syscall:" + std::string(syscallName) + "'");
		}

		/** Open a syscall tracepoint counter by syscall name (e.g. "read", "write").

		    Unlike hardware/software counters, tracepoints fire in kernel space so
		    exclude_kernel must be 0. The pid=0/cpu=-1 binding keeps the counter
		    thread-local: only syscalls from the calling thread are counted.

		    Returns -1 (with errno set) if the tracepoint exists but cannot be opened
		    due to permissions. Throws profilerError if the syscall name is unknown. */
		static std::pair<int, EventId> openSyscallTracepoint(std::string_view syscallName, int groupFd)
		{
			const uint64_t traceId = findSyscallTracepointId(syscallName);
			const EventId id = registerName("syscall:" + std::string(syscallName), "", 0, 0, 0);
			return {openPerfEvent(PERF_TYPE_TRACEPOINT, traceId, false, groupFd), id};
		}

		/** Open one counter (named or syscall tracepoint) into the given group.
		    Returns the file descriptor and the profiler event ID for the counter. */
		std::pair<int, EventId> openOne(std::string_view name, int groupFd)
		{
			static constexpr std::string_view syscallPrefix = "syscall:";
			if (name.substr(0, syscallPrefix.size()) == syscallPrefix)
				return openSyscallTracepoint(name.substr(syscallPrefix.size()), groupFd);
			return openNamedCounter(name, groupFd);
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

		/** Returns the PERF_TYPE_* for a counter name, validating that the name is
		    known.  Syscall tracepoints ("syscall:X") return PERF_TYPE_TRACEPOINT
		    without checking whether the specific syscall exists in tracefs (that
		    check is deferred to findSyscallTracepointId).
		    Throws profilerError for unrecognised named counters. */
		static uint32_t counterType(std::string_view name)
		{
			static constexpr std::string_view syscallPrefix = "syscall:";
			if (name.substr(0, syscallPrefix.size()) == syscallPrefix)
				return PERF_TYPE_TRACEPOINT;
			const auto it = std::lower_bound(std::begin(allCounters), std::end(allCounters), name);
			if (it == std::end(allCounters) || it->name != name)
				throw profilerError("INSTRUMENT_PERF: unsupported counter '" + std::string(name) + "'");
			return it->type;
		}

	public:
		explicit PerfCounter(const std::vector<std::string> &names)
		{
			_n = names.size();
			_memberFds.fill(-1);

			// Pass 1: validate names and check group type compatibility.
			// All counters in a perf event group must share the same PMU
			// (hardware, software, or tracepoint — mixing is not supported).
			uint32_t groupType = std::numeric_limits<uint32_t>::max();
			for (const std::string &name : names)
			{
				const uint32_t type = counterType(std::string_view(name));
				if (groupType == std::numeric_limits<uint32_t>::max())
					groupType = type;
				else if (type != groupType)
					throw profilerError(
						"INSTRUMENT_PERF: cannot mix " + std::string(typeName(groupType))
						+ " and " + std::string(typeName(type))
						+ " counters in one group (different PMUs)");
			}

			// Pass 2: open FDs.
			try
			{
				size_t idx = 0;
				size_t memberIdx = 0;
				for (const std::string &name : names)
				{
					const auto [fd, id] = openOne(std::string_view(name), _fd);
					_ids[idx++] = id;
					if (_fd < 0 && fd >= 0)
						_fd = fd;
					else if (_fd >= 0 && fd >= 0)
						_memberFds[memberIdx++] = fd;
					else
					{
						const int err = errno;
						const auto makeGroupDesc = [&names]() {
							return std::accumulate(
								names.begin(), names.end(),
								std::string("["),
								[](std::string acc, const std::string &n) {
									if (acc.size() > 1) acc += ", ";
									return acc + "'" + n + "'";
								}) + ']';
						};
						throw profilerError(
							"INSTRUMENT_PERF: failed to open counter '" + name
							+ "' in group " + makeGroupDesc() + ": "
							+ strerror(err) + groupOpenHint(err));
					}
				}
			}
			catch (...)
			{
				closeAll();
				throw;
			}

			ioctl(_fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
		}

		~PerfCounter() noexcept { closeAll(); }

		PerfCounter(const PerfCounter &) = delete;
		PerfCounter & operator=(const PerfCounter &) = delete;

		bool valid() const noexcept
		{
			return _fd >= 0;
		}

		/** Read all N counters in one syscall; returns absolute values since reset.
		    Only valid entries [0.._n) are meaningful. */
		std::array<EventValue, maxGroupSize> readAll() const noexcept
		{
			std::array<EventValue, maxGroupSize> values {};
			const size_t expected = (1 + _n) * sizeof(uint64_t);
			if (::read(_fd, _readBuf.data(), expected) != static_cast<ssize_t>(expected))
				return values;

			// _readBuf[0] == nr; counter values at [1.._n]
			for (size_t i = 0; i < _n; ++i)
				values[i] = _readBuf[i + 1];
			return values;
		}

		void emitAll(Buffer &buf)
		{
			if (!valid())
				return;

			const std::array<EventValue, maxGroupSize> values = readAll();
			std::array<std::pair<EventId, EventValue>, maxGroupSize> events;
			for (size_t i = 0; i < _n; ++i)
				events[i] = {_ids[i], values[i]};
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
		const auto formatGroup = [](const std::vector<std::string> &v) {
			std::string s = "[";
			for (size_t i = 0; i < v.size(); ++i) {
				if (i > 0) s += ", ";
				s += "'" + v[i] + "'";
			}
			return s + "]";
		};

		for (const auto &[existingKey, ignored] : _perfCounters)
		{
			std::vector<std::string> overlap;
			std::set_intersection(
				key.begin(), key.end(),
				existingKey.begin(), existingKey.end(),
				std::back_inserter(overlap));
			if (!overlap.empty())
				throw profilerError(
					"INSTRUMENT_PERF: counter group " + formatGroup(key)
					+ " overlaps with existing group " + formatGroup(existingKey)
					+ " on counter(s) " + formatGroup(overlap)
					+ "; each counter name must belong to at most one group per thread"
					" — use the identical counter combination at every call site"
					" that includes " + formatGroup(overlap));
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
			if (auto it = _eventsMap.lower_bound(tid); it != _eventsMap.end() && it->first == tid)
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
			tid, _tcounter, tid, filename, infoGlobal.startSystemTimePoint
		);

		if (inserted)
			++_tcounter;

		return it->second;
	}

	// =================== InfoThread ==========================================
	inline InfoThread::InfoThread()
		: _tid(std::hash<std::thread::id>()(std::this_thread::get_id()))
		, eventsBuffer(infoGlobal._buffersSet.getThreadBuffer(_tid))
		, _id(eventsBuffer._header._id)
	{
		PROFILER_ASSERT(_tid == eventsBuffer._header._tid);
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
	\brief This is the simpler linker list and its functions

	Here starts what is intended to be the public interface:
	A set of macros that generate instrumentation when PROFILER_ENABLED > 0
	otherwise they expand to nothing.
   @{
*/

#define TOKEN_PASTE(x, y) x##y
#define CAT(X,Y) TOKEN_PASTE(X,Y)

/** Instrument a named scope.

   TAG is a plain identifier used as the event name and to connect
   INSTRUMENT_SCOPE_UPDATE calls to this scope. VALUE is the numeric value
   emitted on entry (must be != 0). The end event (value = 0) is emitted
   automatically when the scope exits. */
#define INSTRUMENT_SCOPE(TAG, VALUE)                                                \
	static const profiler::EventId CAT(__profiler_scope_id_,TAG) =                 \
		profiler::registerName(#TAG, __FILE__, __LINE__, 0, 0);                     \
	profiler::ProfilerGuard CAT(__profiler_guard_,TAG)(                           \
		CAT(__profiler_scope_id_,TAG), VALUE);

/** Emit a new value on the event opened by INSTRUMENT_SCOPE(TAG, ...).

   Must be called in the same scope or a nested scope after INSTRUMENT_SCOPE(TAG).
   VALUE is the numeric value to emit (must be != 0); it is read on every call.
   An optional constant string names the first value emitted; otherwise
   __FILE__:__LINE__ is used. */
#define INSTRUMENT_SCOPE_UPDATE(TAG, VALUE, ...)                                    \
	{                                                                               \
		const profiler::EventValue __profiler_value = VALUE;                        \
		[[maybe_unused]] static const profiler::EventId __profiler_registered =     \
			profiler::registerName(std::string(__VA_ARGS__), __FILE__, __LINE__,    \
				CAT(__profiler_scope_id_,TAG),                                      \
				static_cast<profiler::EventId>(__profiler_value));                  \
		profiler::Global::getInfoThread().eventsBuffer.emplaceEvent(              \
			CAT(__profiler_scope_id_,TAG), __profiler_value);                       \
	}

/** Main macro to instrument functions.

   This macro creates a new event value = 1 for the __profiler_function_id event.
   The event start is emitted when the macro is called and extend until the
   calling scope finalizes.
   This is intended to be called immediately after a function starts.
   The optional name is read once: it must be constant. */
#define INSTRUMENT_FUNCTION(...)										\
	static const std::string __profiler_function_name =                       \
		std::string_view(__VA_ARGS__).empty() ? FUNC_NAME : std::string(__VA_ARGS__); \
	static const profiler::EventId __profiler_function_id =						\
		profiler::registerName(__profiler_function_name, __FILE__, __LINE__, 0, 0);  \
    static profiler::EventId CAT(__profiler_function_,__LINE__) =			\
        profiler::registerName(__func__, __FILE__, __LINE__, __profiler_function_id, 1); \
	profiler::ProfilerGuard __guard(__profiler_function_id, CAT(__profiler_function_,__LINE__));


/** Emit a new value on the event opened by INSTRUMENT_FUNCTION.

	Must be called in a scope already instrumented by INSTRUMENT_FUNCTION —
	it references __profiler_function_id which that macro declares. A missing
	INSTRUMENT_FUNCTION will produce a compiler error:
	  "undeclared identifier '__profiler_function_id'"
	An optional constant string names the first value emitted; otherwise
	__FILE__:__LINE__ is used.
	@param VALUE the numeric value for the event (must be != 0 and != 1);
	it is read on every call. */
#define INSTRUMENT_FUNCTION_UPDATE(VALUE, ...)                                      \
	{                                                                               \
		const profiler::EventValue __profiler_value = VALUE;                        \
		[[maybe_unused]] static const profiler::EventId __profiler_registered =     \
			profiler::registerName(std::string(__VA_ARGS__), __FILE__, __LINE__,    \
				__profiler_function_id,                                             \
				static_cast<profiler::EventId>(__profiler_value));                  \
		profiler::Global::getInfoThread().eventsBuffer.emplaceEvent(              \
			__profiler_function_id, __profiler_value);                              \
	}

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
#define PROFILER_NARGS(...) \
	PROFILER_NARGS_I(__VA_ARGS__, 8, 7, 6, 5, 4, 3, 2, 1, 0)
#define PROFILER_NARGS_I(_1,_2,_3,_4,_5,_6,_7,_8,N,...) N
#define INSTRUMENT_PERF(...)                                                          \
	{                                                                                 \
		static_assert(sizeof(#__VA_ARGS__) > 1,                                       \
			"INSTRUMENT_PERF: at least one counter name is required");                \
		static_assert(PROFILER_NARGS(__VA_ARGS__) <= 4,                               \
			"INSTRUMENT_PERF: at most 4 counters per call");                          \
		thread_local static profiler::PerfCounter &                                   \
			CAT(__profiler_perf_ctr_, __LINE__) =                                     \
				profiler::Global::getInfoThread().getOrCreatePerfCounter({__VA_ARGS__}); \
		CAT(__profiler_perf_ctr_, __LINE__).emitAll(profiler::Global::getInfoThread().eventsBuffer);                       \
	}
#else
#define INSTRUMENT_PERF(...)
#endif

//!@}

#undef PROFILER_ASSERT

#else // PROFILER_ENABLED

#include <mutex>

#define INSTRUMENT_EVENT(...)
#define INSTRUMENT_SCOPE(...)
#define INSTRUMENT_SCOPE_UPDATE(...)
#define INSTRUMENT_FUNCTION(...)
#define INSTRUMENT_FUNCTION_UPDATE(...)
#define INSTRUMENT_PERF(...)

namespace profiler {
    using mutex = std::mutex;
}

#endif // PROFILER_ENABLED

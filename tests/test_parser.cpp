/*
 * Copyright (C) 2024  Jimmy Aguilar Mena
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

#include <cstdint>
#include <string>
#include <fstream>
#include <filesystem>
#include <vector>
#include <iostream>
#include <random>
#include <cstdlib>

#undef NDEBUG  // the tests check with assert
#include <cassert>

#include "test_framework.hpp"

// ============================================================
// Binary format — must match the structs in Parser.cpp exactly
// ============================================================

struct TraceHeader {
	uint32_t _id;
	uint32_t _nentries;
	uint64_t _tid;
	uint64_t _startGTime;
	uint64_t _endTicks;
	uint64_t _endNs;
};
static_assert(sizeof(TraceHeader) == 40, "TraceHeader must match Parser.cpp");

struct EventEntry {
	uint64_t _time  : 48;
	uint64_t _id    : 16;
	uint64_t _core  : 16;
	uint64_t _value : 48;
};
static_assert(sizeof(EventEntry) == 16 && alignof(EventEntry) == 8,
              "EventEntry must match the record layout of Parser.cpp");

// ============================================================
// Helpers
// ============================================================

static void writeTraceFile(
	const std::filesystem::path &path,
	uint32_t id,
	uint64_t tid,
	uint64_t startGTime,
	const std::vector<EventEntry> &events,
	uint64_t endTicks = 0, uint64_t endNs = 0)  // default anchor: 1 tick = 1 ns
{
	std::ofstream f(path, std::ios::binary);
	if (!f)
		throw std::runtime_error("Cannot open for writing: " + path.string());

	if (endTicks == 0 && !events.empty())
		endTicks = endNs = events.back()._time;

	TraceHeader hdr{id, static_cast<uint32_t>(events.size()), tid, startGTime, endTicks, endNs};
	f.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));

	if (!events.empty())
		f.write(reinterpret_cast<const char *>(events.data()),
		        static_cast<std::streamsize>(events.size() * sizeof(EventEntry)));
}

static int runParser(const std::string &parserPath, const std::filesystem::path &dir)
{
#ifdef _WIN32
	const std::string cmd = parserPath + " " + dir.string() + " > NUL 2>&1";
#else
	const std::string cmd = parserPath + " " + dir.string() + " > /dev/null 2>&1";
#endif
	return std::system(cmd.c_str());
}

static std::vector<std::string> readPRV(const std::filesystem::path &dir)
{
	std::ifstream f(dir / "Trace.prv");
	if (!f)
		throw std::runtime_error("Trace.prv not found in " + dir.string());

	std::vector<std::string> lines;
	std::string line;
	while (std::getline(f, line)) {
		if (!line.empty())
			lines.push_back(line);
	}
	return lines;
}

/** RAII wrapper for a temporary directory. */
struct TempDir {
	std::filesystem::path path;

	TempDir()
	{
		// Random: ctest -j runs each test in its own process.
		path = std::filesystem::temp_directory_path()
		     / ("test_parser_" + std::to_string(std::random_device{}()));
		std::filesystem::create_directory(path);
	}

	~TempDir() noexcept
	{
		std::filesystem::remove_all(path);
	}
};

static std::string gParserPath;

// ============================================================
// Tests
// ============================================================

/** Single-thread trace: verify event count, header duration, and exact PRV lines. */
DEFINE_TEST(test_single_thread)
{
	TempDir tmp;

	const std::vector<EventEntry> events = {
		{100, 1, 0, 1},
		{200, 1, 0, 2},
		{300, 1, 0, 0},
	};
	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, events);

	assert(runParser(gParserPath, tmp.path) == 0);

	const std::vector<std::string> lines = readPRV(tmp.path);

	// 1 header line + 3 event lines
	assert(lines.size() == 4);
	assert(lines[0].substr(0, 8) == "#Paraver");

	// Duration = lastTime = 300
	assert(lines[0].find("300_ns") != std::string::npos);

	// 1 file → (1:1) at end of header
	assert(lines[0].find("(1:1)") != std::string::npos);

	// PRV format: 2:<core>:1:1:<thread>:<time>:<event_id>:<value>
	assert(lines[1] == "2:0:1:1:1:100:1:1");
	assert(lines[2] == "2:0:1:1:1:200:1:2");
	assert(lines[3] == "2:0:1:1:1:300:1:0");
}

/** Two-thread trace: events must emerge from the heap in strict time order. */
DEFINE_TEST(test_two_thread_merge_order)
{
	TempDir tmp;

	// Thread 1: events at times 100, 300, 500
	const std::vector<EventEntry> ev1 = {
		{100, 1, 0, 1},
		{300, 1, 0, 2},
		{500, 1, 0, 0},
	};
	// Thread 2: events at times 200, 400, 600
	const std::vector<EventEntry> ev2 = {
		{200, 2, 1, 10},
		{400, 2, 1, 20},
		{600, 2, 1,  0},
	};

	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, ev1);
	writeTraceFile(tmp.path / "thread_2.bin", 2, 1002, 1000000000ULL, ev2);

	assert(runParser(gParserPath, tmp.path) == 0);

	const std::vector<std::string> lines = readPRV(tmp.path);

	// 1 header + 6 event lines
	assert(lines.size() == 7);
	assert(lines[0].substr(0, 8) == "#Paraver");

	// Duration = 600
	assert(lines[0].find("600_ns") != std::string::npos);

	// Events must appear strictly ordered by time
	assert(lines[1].find(":100:") != std::string::npos);
	assert(lines[2].find(":200:") != std::string::npos);
	assert(lines[3].find(":300:") != std::string::npos);
	assert(lines[4].find(":400:") != std::string::npos);
	assert(lines[5].find(":500:") != std::string::npos);
	assert(lines[6].find(":600:") != std::string::npos);

	// Spot-check thread attribution on two events
	assert(lines[1] == "2:0:1:1:1:100:1:1");
	assert(lines[2] == "2:1:1:1:2:200:2:10");
}

/** Max core value must appear correctly in the Paraver header. */
DEFINE_TEST(test_max_core_in_header)
{
	TempDir tmp;

	// Events on cores 0, 3, 7 — header must report 7
	const std::vector<EventEntry> events = {
		{100, 1, 0, 1},
		{200, 1, 3, 2},
		{300, 1, 7, 0},
	};
	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, events);

	assert(runParser(gParserPath, tmp.path) == 0);

	const std::vector<std::string> lines = readPRV(tmp.path);
	assert(!lines.empty());

	// Paraver header: ...<duration>_ns:1(<maxCore>):...
	assert(lines[0].find(":1(7):") != std::string::npos);
}

/** Thread-count field in the Paraver header must equal the number of .bin files. */
DEFINE_TEST(test_thread_count_in_header)
{
	TempDir tmp;

	const std::vector<EventEntry> events = {{100, 1, 0, 1}, {200, 1, 0, 0}};

	writeTraceFile(tmp.path / "t1.bin", 1, 1001, 1000000000ULL, events);
	writeTraceFile(tmp.path / "t2.bin", 2, 1002, 1000000000ULL, events);
	writeTraceFile(tmp.path / "t3.bin", 3, 1003, 1000000000ULL, events);

	assert(runParser(gParserPath, tmp.path) == 0);

	const std::vector<std::string> lines = readPRV(tmp.path);
	assert(!lines.empty());

	// 3 files → (3:1) near the end of the header line
	assert(lines[0].find("(3:1)") != std::string::npos);
}

/** Values and times wider than 32 bits must survive the round trip. */
DEFINE_TEST(test_wide_value_and_time)
{
	TempDir tmp;

	const uint64_t maxField = (uint64_t{1} << 48) - 1;

	const std::vector<EventEntry> events = {
		{100,      1, 0, (uint64_t{1} << 40) + 5},
		{maxField, 1, 0, maxField},
	};
	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, events);

	assert(runParser(gParserPath, tmp.path) == 0);

	const std::vector<std::string> lines = readPRV(tmp.path);
	assert(lines.size() == 3);
	assert(lines[1] == "2:0:1:1:1:100:1:1099511627781");
	assert(lines[2] == "2:0:1:1:1:281474976710655:1:281474976710655");
}

/** A directory without events must cause the parser to fail. */
DEFINE_TEST(test_no_events_rejected)
{
	TempDir tmp;

	assert(runParser(gParserPath, tmp.path) != 0);

	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, {});
	assert(runParser(gParserPath, tmp.path) != 0);
}

/** An output file that cannot be created must cause the parser to fail. */
DEFINE_TEST(test_output_not_writable)
{
	TempDir tmp;

	const std::vector<EventEntry> events = {{100, 1, 0, 1}, {200, 1, 0, 0}};
	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, events);
	std::filesystem::create_directory(tmp.path / "Trace.prv");

	assert(runParser(gParserPath, tmp.path) != 0);
}

/** A file with fewer events than its header claims must cause the parser to fail. */
DEFINE_TEST(test_truncated_file_rejected)
{
	TempDir tmp;

	const std::vector<EventEntry> events = {{100, 1, 0, 1}, {200, 1, 0, 2}, {300, 1, 0, 0}};
	const std::filesystem::path file = tmp.path / "thread_1.bin";
	writeTraceFile(file, 1, 1001, 1000000000ULL, events);
	std::filesystem::resize_file(file, std::filesystem::file_size(file) - sizeof(EventEntry));

	assert(runParser(gParserPath, tmp.path) != 0);
}

/** A missing path, a file in place of the directory, or no argument must fail. */
DEFINE_TEST(test_bad_arguments)
{
	TempDir tmp;

	assert(runParser(gParserPath, tmp.path / "missing") != 0);

	std::ofstream(tmp.path / "file") << "x";
	assert(runParser(gParserPath, tmp.path / "file") != 0);

	assert(runParser(gParserPath, "") != 0);
}

/** Ticks are converted with the rate of the file whose anchor spans longest. */
DEFINE_TEST(test_tick_conversion)
{
	TempDir tmp;

	// 2 ns per tick, anchor at 1000 ticks.
	writeTraceFile(tmp.path / "t1.bin", 1, 1001, 1000000000ULL,
	               {{100, 1, 0, 1}, {300, 1, 0, 0}}, 1000, 2000);
	// Shorter anchor with a slightly different rate: must not be used.
	writeTraceFile(tmp.path / "t2.bin", 2, 1002, 1000000000ULL,
	               {{200, 2, 1, 1}, {400, 2, 1, 0}}, 500, 1003);

	assert(runParser(gParserPath, tmp.path) == 0);

	const std::vector<std::string> lines = readPRV(tmp.path);
	assert(lines.size() == 5);
	assert(lines[0].find(":800_ns:") != std::string::npos);
	assert(lines[1] == "2:0:1:1:1:200:1:1");
	assert(lines[2] == "2:1:1:1:2:400:2:1");
	assert(lines[3] == "2:0:1:1:1:600:1:0");
	assert(lines[4] == "2:1:1:1:2:800:2:0");
}

/** Non-monotonic timestamps in a trace file must cause the parser to fail. */
DEFINE_TEST(test_non_monotonic_rejected)
{
	TempDir tmp;

	// Second event timestamp is smaller than the first — invalid
	const std::vector<EventEntry> events = {
		{300, 1, 0, 1},
		{100, 1, 0, 0},
	};
	writeTraceFile(tmp.path / "thread_1.bin", 1, 1001, 1000000000ULL, events);

	assert(runParser(gParserPath, tmp.path) != 0);
}

// ============================================================
// Entry point
// ============================================================

int main(int argc, char **argv)
{
	if (argc < 3) {
		std::cerr << "Usage: " << argv[0] << " <test_name> <parser_path>\n";
		return 1;
	}

	gParserPath = argv[2];
	return runTest(argv[1]);
}

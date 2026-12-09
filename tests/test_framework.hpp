// Test registration and dispatch shared by the test programs.

#pragma once

#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <string>

inline std::map<std::string, std::function<void()>> &getTestRegistry()
{
	static std::map<std::string, std::function<void()>> registry;
	return registry;
}

struct TestRegistrar {
	TestRegistrar(const std::string &name, std::function<void()> fn) {
		getTestRegistry().emplace(name, fn);
	}
};

#define DEFINE_TEST(name)                                   \
	static void name();                                     \
	static TestRegistrar registrar_##name(#name, name);    \
	static void name()

/** Run the test called \a name; returns the exit code of the program. */
inline int runTest(const std::string &name)
{
	const auto &tests = getTestRegistry();
	const auto it = tests.find(name);
	if (it == tests.end()) {
		std::cerr << "Unknown test: " << name << "\n";
		return 1;
	}

	try {
		it->second();
		return 0;
	} catch (const std::exception &e) {
		std::cerr << "FAILED: " << e.what() << "\n";
		return 1;
	}
}

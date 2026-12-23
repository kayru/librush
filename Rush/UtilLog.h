#pragma once

#include "Rush.h"

#include <atomic>

namespace Rush
{

void Platform_TerminateProcessFatal(int status);

#ifdef __GNUC__
#define RUSH_PRINTF_FORMAT(formatIndex, firstArg) __attribute__((format(printf, formatIndex, firstArg)))
#else
#define RUSH_PRINTF_FORMAT(formatIndex, firstArg)
#endif

struct Log
{
	typedef void (*LogMessageCallback)(const char* msg);

	static void debug(const char* msg, ...) RUSH_PRINTF_FORMAT(1, 2);
	static void message(const char* msg, ...) RUSH_PRINTF_FORMAT(1, 2);
	static void warning(const char* msg, ...) RUSH_PRINTF_FORMAT(1, 2);
	static void error(const char* msg, ...) RUSH_PRINTF_FORMAT(1, 2);
	static void fatal(const char* msg, ...) RUSH_PRINTF_FORMAT(1, 2);

	static bool breakOnWarning;
	static bool breakOnError;

	// Swapped at runtime (tests) while other threads log
	static std::atomic<LogMessageCallback> callbackDebug;
	static std::atomic<LogMessageCallback> callbackMessage;
	static std::atomic<LogMessageCallback> callbackWarning;
	static std::atomic<LogMessageCallback> callbackError;
	static std::atomic<LogMessageCallback> callbackFatal;

	static const char* prefixMessage;
	static const char* prefixWarning;
	static const char* prefixError;
	static const char* prefixFatal;
};

#ifdef __GNUC__
#define RUSH_LOG(text, ...) do { Rush::Log::message(text, ##__VA_ARGS__); } while (0)
#define RUSH_LOG_WARNING(text, ...) \
	do { Rush::Log::warning(text, ##__VA_ARGS__); if (Rush::Log::breakOnWarning) RUSH_BREAK; } while (0)
#define RUSH_LOG_ERROR(text, ...) \
	do { Rush::Log::error(text, ##__VA_ARGS__); if (Rush::Log::breakOnError) RUSH_BREAK; } while (0)
#define RUSH_LOG_FATAL(text, ...) \
	do { Rush::Log::fatal(text, ##__VA_ARGS__); if (Rush::Log::breakOnError) RUSH_BREAK; else Platform_TerminateProcessFatal(0x80000003); } while (0)
#else
#define RUSH_LOG(text, ...) do { Rush::Log::message(text, __VA_ARGS__); } while (0)
#define RUSH_LOG_WARNING(text, ...) \
	do { Rush::Log::warning(text, __VA_ARGS__); if (Rush::Log::breakOnWarning) RUSH_BREAK; } while (0)
#define RUSH_LOG_ERROR(text, ...) \
	do { Rush::Log::error(text, __VA_ARGS__); if (Rush::Log::breakOnError) RUSH_BREAK; } while (0)
#define RUSH_LOG_FATAL(text, ...) \
	do { Rush::Log::fatal(text, __VA_ARGS__); if (Rush::Log::breakOnError) RUSH_BREAK; else Platform_TerminateProcessFatal(0x80000003); } while (0)
#endif

#if (defined(RUSH_DEBUG) || defined(FORCE_ASSERTS) || defined(RUSH_FORCE_ASSERTS))
#define RUSH_ASSERT(v) do { if (!(v)) { RUSH_LOG_FATAL("Assert '%s' failed in '%s'.", #v, RUSH_FUNCTION); } } while (0)
#ifdef __GNUC__
#define RUSH_ASSERT_MSG(v, msg, ...) \
	do { if (!(v)) { RUSH_LOG_FATAL("Assert '%s' failed in '%s'. " msg, #v, RUSH_FUNCTION, ##__VA_ARGS__); } } while (0)
#else
#define RUSH_ASSERT_MSG(v, msg, ...) \
	do { if (!(v)) { RUSH_LOG_FATAL("Assert '%s' failed in '%s'. " msg, #v, RUSH_FUNCTION, __VA_ARGS__); } } while (0)
#endif
#else
#define RUSH_ASSERT(v) do { RUSH_UNUSED(v); } while (0)
#define RUSH_ASSERT_MSG(v, msg, ...) do { RUSH_UNUSED(v); } while (0)
#endif

}

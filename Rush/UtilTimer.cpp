#include "UtilTimer.h"

#include <chrono>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#endif

namespace Rush
{

const Timer Timer::global;

u64 Timer::nowNs()
{
	const auto now = std::chrono::steady_clock::now().time_since_epoch();
	return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

void Timer::sleepNs(u64 ns)
{
	if (ns == 0)
	{
		return;
	}

#if defined(_WIN32)
	struct WaitableTimer
	{
		HANDLE handle = nullptr;

		WaitableTimer()
		{
			handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			if (!handle)
			{
				handle = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
			}
		}

		~WaitableTimer()
		{
			if (handle)
			{
				CloseHandle(handle);
			}
		}
	};

	thread_local const WaitableTimer timer;

	LARGE_INTEGER due;
	due.QuadPart = -LONGLONG(ns / 100 > 0 ? ns / 100 : 1);
	if (timer.handle && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE))
	{
		WaitForSingleObject(timer.handle, INFINITE);
		return;
	}
#elif defined(__APPLE__)
	static const mach_timebase_info_data_t timebase = []
	{
		mach_timebase_info_data_t info = {};
		mach_timebase_info(&info);
		return info;
	}();

	if (timebase.numer != 0)
	{
		const u64 waitTicks = u64(__uint128_t(ns) * timebase.denom / timebase.numer);
		mach_wait_until(mach_absolute_time() + waitTicks);
		return;
	}
#endif

	std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
}

Timer::Timer(void) { reset(); }

Timer::~Timer(void) {}

void Timer::reset() { m_start = nowNs(); }

u64 Timer::microTime() const { return ticks() / 1000; }

double Timer::time() const { return double(ticks()) / 1e9; }

u64 Timer::ticks() const { return nowNs() - m_start; }

u64 Timer::ticksPerSecond() const { return 1'000'000'000ull; }

}

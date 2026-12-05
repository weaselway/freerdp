/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The vblank of the monitor a window is on, for weaselway
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

#include <windows.h>

struct IDXGIOutput;

/* A thread that waits for every vblank of the monitor @hwnd is on
 * (IDXGIOutput::WaitForVBlank) and follows the window to another monitor.
 * DWM's timing would be the primary monitor's only; it is the fallback
 * for outputs whose WaitForVBlank returns at once. */
class SdlWin32VBlank
{
  public:
	explicit SdlWin32VBlank(HWND hwnd);
	SdlWin32VBlank(const SdlWin32VBlank& other) = delete;
	SdlWin32VBlank(SdlWin32VBlank&& other) = delete;
	SdlWin32VBlank& operator=(const SdlWin32VBlank& other) = delete;
	SdlWin32VBlank& operator=(SdlWin32VBlank&& other) = delete;
	~SdlWin32VBlank();

	/* How long after the QueryPerformanceCounter() time @qpc the monitor's
	 * next vblank is, in microseconds. In (0, one refresh]; -1 if unknown. */
	[[nodiscard]] int32_t slackUs(int64_t qpc);
	/* One refresh in microseconds; -1 if unknown. */
	[[nodiscard]] int32_t periodUs();
	/* The monitor's real refresh period in nanoseconds, fitted over 10 s of
	 * vblanks, and @seq, which changes with every new fit. 0 while there is
	 * no fit to trust, or the last is older than 30 s. */
	[[nodiscard]] uint32_t periodNs(uint64_t* seq);

  private:
	void run();
	void vblank(int64_t qpc);
	/* Takes the last vblank and the period from DWM; false if it has none. */
	bool dwmTiming();
	/* The vblank at @qpc is number @count; @dwm: counted by DWM. */
	void fitSample(int64_t qpc, int64_t count, bool dwm);
	void publish(uint32_t periodNs, int64_t qpc);

	HWND _hwnd;
	int64_t _freq = 0;
	std::atomic<bool> _stop = false;

	std::mutex _lock;
	int64_t _last = 0;   /* QPC of the last vblank, 0 if unknown */
	int64_t _period = 0; /* in QPC ticks, 0 if unknown */
	unsigned _outliers = 0;

	/* The sums of a least-squares fit of the vblank times (as @r, their
	 * offset from @count0 * @p0 ticks after @qpc0) against their count. */
	struct Fit
	{
		bool dwm = false;
		int64_t count0 = 0, qpc0 = 0, lastCount = 0, lastQpc = 0;
		double p0 = 0, n = 0, sx = 0, sr = 0, sxx = 0, sxr = 0, srr = 0;
	} _fit;
	int64_t _count = 0;    /* WaitForVBlank's vblanks */
	bool _lastDwm = false; /* @_last came from DWM */
	uint32_t _periodNs = 0;
	int64_t _periodAt = 0;
	uint64_t _periodSeq = 0;

	std::thread _thread; /* last: starts in the constructor */
};

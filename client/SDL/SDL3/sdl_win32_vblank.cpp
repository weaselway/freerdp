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

#include "sdl_win32_vblank.hpp"

#include <algorithm>
#include <cmath>

#include <dwmapi.h>
#include <dxgi.h>

#include <winpr/library.h>

/* The output that shows @monitor, on whichever adapter drives it; it need
 * not be the one the presenter renders on. */
static IDXGIOutput* find_output(HMONITOR monitor)
{
	IDXGIFactory1* factory = nullptr;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return nullptr;

	IDXGIOutput* found = nullptr;
	IDXGIAdapter1* adapter = nullptr;
	for (UINT a = 0; !found && SUCCEEDED(factory->EnumAdapters1(a, &adapter)); a++)
	{
		IDXGIOutput* output = nullptr;
		for (UINT o = 0; !found && SUCCEEDED(adapter->EnumOutputs(o, &output)); o++)
		{
			DXGI_OUTPUT_DESC desc = {};
			if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor)
				found = output;
			else
				output->Release();
		}
		adapter->Release();
	}
	factory->Release();
	return found;
}

SdlWin32VBlank::SdlWin32VBlank(HWND hwnd) : _hwnd(hwnd)
{
	LARGE_INTEGER freq = {};
	(void)QueryPerformanceFrequency(&freq);
	_freq = freq.QuadPart;
	_thread = std::thread([this] { run(); });
}

SdlWin32VBlank::~SdlWin32VBlank()
{
	/* WaitForVBlank() returns within a refresh. */
	_stop = true;
	_thread.join();
}

void SdlWin32VBlank::run()
{
	/* The wake-up is the measurement: the less it is delayed the better. */
	(void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

	HMONITOR monitor = nullptr;
	IDXGIOutput* output = nullptr;
	int64_t prev = 0;
	unsigned early = 0;
	while (!_stop)
	{
		const auto now = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST);
		if (now != monitor)
		{
			if (output)
				output->Release();
			output = find_output(now);
			monitor = now;
			std::scoped_lock lock(_lock);
			_last = 0;
			_period = 0;
			early = 0;
			_fit.n = 0;
			publish(0, 0);
		}

		/* Some outputs return from WaitForVBlank at once: an Arc 140V at
		 * 120 Hz, or any while the screen is off. DWM's timing is the next
		 * best then, exact with one monitor. The output gets another try
		 * every 5 s. */
		if (early >= 8)
		{
			if (!dwmTiming() || ++early >= 8 + 50)
				early = 0;
			Sleep(100);
			continue;
		}

		if (!output || FAILED(output->WaitForVBlank()))
		{
			/* Monitor off or gone: look again later. */
			Sleep(100);
			monitor = nullptr;
			continue;
		}
		LARGE_INTEGER qpc = {};
		(void)QueryPerformanceCounter(&qpc);
		const bool tooSoon = (prev != 0) && (qpc.QuadPart - prev < _freq / 1000);
		prev = qpc.QuadPart;
		if (tooSoon)
		{
			early++;
			continue;
		}
		early = 0;
		vblank(qpc.QuadPart);
	}
	if (output)
		output->Release();
}

/* The period is smoothed over the intervals between wake-ups. One that is
 * far off (a vblank slept through) is skipped, unless they all are: then the
 * rate changed. */
void SdlWin32VBlank::vblank(int64_t qpc)
{
	std::scoped_lock lock(_lock);
	const auto delta = (_last != 0) ? qpc - _last : 0;
	/* After DWM's timing, the output's one try every 5 s must not end DWM's
	 * fit. */
	const bool afterDwm = _lastDwm;
	_last = qpc;
	_lastDwm = false;
	if (delta <= 0)
		return;

	/* Missed vblanks still count; a gap longer than a few does not. */
	if ((_period != 0) && !afterDwm)
	{
		const auto k = (delta + _period / 2) / _period;
		if (k >= 1 && k <= 4)
		{
			_count += k;
			fitSample(qpc, _count, false);
		}
	}

	if (_period == 0 || _outliers >= 8)
	{
		_period = delta;
		_outliers = 0;
	}
	else if (delta > _period * 3 / 4 && delta < _period * 5 / 4)
	{
		_period += (delta - _period) / 16;
		_outliers = 0;
	}
	else
		_outliers++;
}

bool SdlWin32VBlank::dwmTiming()
{
	using TimingFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
	static const auto timing = []
	{
		HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		return dwm ? GetProcAddressAs(dwm, "DwmGetCompositionTimingInfo", TimingFn) : nullptr;
	}();
	DWM_TIMING_INFO info = {};
	info.cbSize = sizeof(info);
	if (!timing || FAILED(timing(nullptr, &info)) || (info.qpcRefreshPeriod == 0))
		return false;

	std::scoped_lock lock(_lock);
	_last = static_cast<int64_t>(info.qpcVBlank);
	_period = static_cast<int64_t>(info.qpcRefreshPeriod);
	_outliers = 0;
	_lastDwm = true;
	fitSample(_last, static_cast<int64_t>(info.cRefresh), true);
	return true;
}

/* The EMA in vblank() leaves the period up to 16 ticks off, and DWM's may be
 * the nominal one. The fit gives the real one, for the server's vblank to run
 * at; a window that does not fit a straight line well is dropped. */
void SdlWin32VBlank::fitSample(int64_t qpc, int64_t count, bool dwm)
{
	auto& f = _fit;
	if ((f.n > 0) && (f.dwm == dwm))
	{
		const auto k = count - f.lastCount;
		if (k == 0)
			return;
		const auto off = static_cast<double>(qpc - f.lastQpc) - static_cast<double>(k) * f.p0;
		if ((k < 0) || (k > 100) || (std::abs(off) > f.p0 / 4))
			f.n = 0;
	}
	if ((f.n == 0) || (f.dwm != dwm))
	{
		if (_period == 0)
			return;
		f = Fit{};
		f.dwm = dwm;
		f.count0 = count;
		f.qpc0 = qpc;
		f.p0 = static_cast<double>(_period);
	}

	const auto x = static_cast<double>(count - f.count0);
	const auto r = static_cast<double>(qpc - f.qpc0) - x * f.p0;
	f.n += 1;
	f.sx += x;
	f.sr += r;
	f.sxx += x * x;
	f.sxr += x * r;
	f.srr += r * r;
	f.lastCount = count;
	f.lastQpc = qpc;
	if (qpc - f.qpc0 < 10 * _freq)
		return;

	const auto d = f.n * f.sxx - f.sx * f.sx;
	if ((f.n >= 50) && (d > 0))
	{
		const auto b = (f.n * f.sxr - f.sx * f.sr) / d;
		const auto a = (f.sr - b * f.sx) / f.n;
		const auto rms = std::sqrt(std::max(0.0, (f.srr - a * f.sr - b * f.sxr) / f.n));
		if ((rms < f.p0 / 10) && (std::abs(b) < f.p0 / 100))
			publish(
			    static_cast<uint32_t>(std::llround((f.p0 + b) * 1e9 / static_cast<double>(_freq))),
			    qpc);
	}
	f.n = 0;
}

void SdlWin32VBlank::publish(uint32_t periodNs, int64_t qpc)
{
	if ((periodNs == 0) && (_periodNs == 0))
		return;
	_periodNs = periodNs;
	_periodAt = qpc;
	_periodSeq++;
}

uint32_t SdlWin32VBlank::periodNs(uint64_t* seq)
{
	LARGE_INTEGER now = {};
	(void)QueryPerformanceCounter(&now);
	std::scoped_lock lock(_lock);
	if ((_periodNs != 0) && (now.QuadPart - _periodAt > 30 * _freq))
		publish(0, 0);
	*seq = _periodSeq;
	return _periodNs;
}

int32_t SdlWin32VBlank::periodUs()
{
	std::scoped_lock lock(_lock);
	if (_period == 0 || _freq == 0)
		return -1;
	return static_cast<int32_t>(_period * 1000000 / _freq);
}

int32_t SdlWin32VBlank::slackUs(int64_t qpc)
{
	std::scoped_lock lock(_lock);
	if (_period == 0 || _last == 0 || _freq == 0)
		return -1;

	auto phase = (qpc - _last) % _period;
	if (phase < 0)
		phase += _period;
	return static_cast<int32_t>((_period - phase) * 1000000 / _freq);
}

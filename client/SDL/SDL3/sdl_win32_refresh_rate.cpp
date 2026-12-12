/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The refresh rate and HDR state of the monitor a window is on, for weaselway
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

#include "sdl_win32_refresh_rate.hpp"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <vector>

#include <dxgi1_6.h>

/* Windows 11; older mingw headers lack it. */
#ifndef QDC_VIRTUAL_REFRESH_RATE_AWARE
#define QDC_VIRTUAL_REFRESH_RATE_AWARE 0x00000040
#endif

static uint64_t to_mhz(const DISPLAYCONFIG_RATIONAL& r)
{
	if (r.Denominator == 0)
		return 0;
	return (1000ULL * r.Numerator + r.Denominator / 2) / r.Denominator;
}

static bool query(UINT32 flags, std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                  std::vector<DISPLAYCONFIG_MODE_INFO>& modes, LONG& rc)
{
	for (int attempt = 0; attempt < 3; attempt++)
	{
		UINT32 npaths = 0;
		UINT32 nmodes = 0;
		rc = GetDisplayConfigBufferSizes(flags, &npaths, &nmodes);
		if (rc != ERROR_SUCCESS)
			return false;
		paths.resize(npaths);
		modes.resize(nmodes);
		rc = QueryDisplayConfig(flags, &npaths, paths.data(), &nmodes, modes.data(), nullptr);
		if (rc == ERROR_INSUFFICIENT_BUFFER)
			continue; /* the configuration changed in between */
		if (rc != ERROR_SUCCESS)
			return false;
		paths.resize(npaths);
		modes.resize(nmodes);
		return true;
	}
	return false;
}

/* The active display paths, and the one that shows @monitor. */
static bool path_of(HMONITOR monitor, std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                    std::vector<DISPLAYCONFIG_MODE_INFO>& modes,
                    const DISPLAYCONFIG_PATH_INFO*& found)
{
	MONITORINFOEXW info = {};
	info.cbSize = sizeof(info);
	if (!monitor || !GetMonitorInfoW(monitor, &info))
		return false;

	LONG rc = ERROR_SUCCESS;
	/* Without the flag, Windows before 11 rejects the call: retry plain. */
	if (!query(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_REFRESH_RATE_AWARE, paths, modes, rc) &&
	    (rc != ERROR_INVALID_PARAMETER || !query(QDC_ONLY_ACTIVE_PATHS, paths, modes, rc)))
		return false;

	for (const auto& path : paths)
	{
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
		source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		source.header.size = sizeof(source);
		source.header.adapterId = path.sourceInfo.adapterId;
		source.header.id = path.sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS &&
		    wcscmp(source.viewGdiDeviceName, info.szDevice) == 0)
		{
			found = &path;
			return true;
		}
	}
	return false;
}

uint32_t sdl_win32_refresh_rate_mhz(HWND hwnd)
{
	std::vector<DISPLAYCONFIG_PATH_INFO> paths;
	std::vector<DISPLAYCONFIG_MODE_INFO> modes;
	const DISPLAYCONFIG_PATH_INFO* found = nullptr;
	if (!path_of(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), paths, modes, found))
		return 0;

	const auto& path = *found;

	/* With dynamic refresh rate, the path's rate is the low virtual one
	 * and the target mode's signal is the physical one. VRR runs below
	 * the mode's rate, so that is the highest already. The target mode
	 * is looked up by ID: its index field means something else when
	 * the caller is virtual-mode aware. */
	uint64_t mhz = to_mhz(path.targetInfo.refreshRate);
	for (const auto& mode : modes)
	{
		if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET && mode.id == path.targetInfo.id &&
		    mode.adapterId.LowPart == path.targetInfo.adapterId.LowPart &&
		    mode.adapterId.HighPart == path.targetInfo.adapterId.HighPart)
			mhz = std::max(mhz, to_mhz(mode.targetMode.targetVideoSignalInfo.vSyncFreq));
	}
	return mhz > UINT32_MAX ? 0 : static_cast<uint32_t>(mhz);
}

/* The description of the DXGI output that shows @monitor, from a new factory:
 * an old factory or a swap chain's output keeps stale values after a change. */
static bool output_desc(HMONITOR monitor, DXGI_OUTPUT_DESC1& desc)
{
	IDXGIFactory1* factory = nullptr;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
		return false;
	bool hit = false;
	IDXGIAdapter1* adapter = nullptr;
	for (UINT a = 0; !hit && SUCCEEDED(factory->EnumAdapters1(a, &adapter)); a++)
	{
		IDXGIOutput* output = nullptr;
		for (UINT o = 0; !hit && SUCCEEDED(adapter->EnumOutputs(o, &output)); o++)
		{
			IDXGIOutput6* output6 = nullptr;
			if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
			                                     reinterpret_cast<void**>(&output6))))
			{
				hit = SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor;
				output6->Release();
			}
			output->Release();
		}
		adapter->Release();
	}
	factory->Release();
	return hit;
}

static UINT16 to_chromaticity(float v)
{
	return static_cast<UINT16>(std::clamp(std::lround(v * 50000.0f), 0L, 65535L));
}

static UINT32 to_nits(float v)
{
	return static_cast<UINT32>(std::clamp(std::lround(v), 0L, 100000L));
}

bool sdl_win32_hdr_info(HWND hwnd, WWDISPLAY_HDR_INFO* info)
{
	*info = {};
	HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	DXGI_OUTPUT_DESC1 desc = {};
	if (!output_desc(monitor, desc))
		return false;

	if (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
		info->flags |= WWDISPLAY_HDR_ON;
	info->maxLuminance = to_nits(desc.MaxLuminance);
	info->maxFullFrame = to_nits(desc.MaxFullFrameLuminance);
	info->minLuminance =
	    static_cast<UINT32>(std::clamp(std::lround(desc.MinLuminance * 10000.0f), 0L, 1000000L));
	const float* xy[] = { desc.RedPrimary, desc.GreenPrimary, desc.BluePrimary, desc.WhitePoint };
	for (size_t i = 0; i < 4; i++)
	{
		info->primaries[2 * i] = to_chromaticity(xy[i][0]);
		info->primaries[2 * i + 1] = to_chromaticity(xy[i][1]);
	}

	/* Windows reports the SDR white level only while HDR is on. */
	info->sdrWhite = 80;
	std::vector<DISPLAYCONFIG_PATH_INFO> paths;
	std::vector<DISPLAYCONFIG_MODE_INFO> modes;
	const DISPLAYCONFIG_PATH_INFO* path = nullptr;
	if (path_of(monitor, paths, modes, path))
	{
		DISPLAYCONFIG_SDR_WHITE_LEVEL white = {};
		white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
		white.header.size = sizeof(white);
		white.header.adapterId = path->targetInfo.adapterId;
		white.header.id = path->targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0)
			info->sdrWhite = white.SDRWhiteLevel * 80 / 1000;
	}
	return true;
}

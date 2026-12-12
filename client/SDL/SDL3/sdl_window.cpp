/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client
 *
 * Copyright 2023 Armin Novak <armin.novak@thincast.com>
 * Copyright 2023 Thincast Technologies GmbH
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
#include <SDL3/SDL_render.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <limits>
#include <sstream>
#include <cmath>
#include <condition_variable>
#include <thread>
#include <utility>

#include "sdl_window.hpp"
#include "sdl_utils.hpp"
#include "sdl_overlay.hpp"

#if defined(_WIN32)
#include "sdl_d3d11_presenter.hpp"
#include "sdl_win32_vblank.hpp"
#else
/* Never created, but the window holds pointers to them. */
class SdlD3D11Presenter
{
};
class SdlWin32VBlank
{
};
#endif

#include <freerdp/utils/string.h>

/* Runs the newest job posted to it on a thread of its own; a newer job
 * replaces one not started yet. */
class SdlOverlayWorker
{
  public:
	SdlOverlayWorker() : _thread([this] { run(); })
	{
	}

	~SdlOverlayWorker()
	{
		{
			std::scoped_lock lock(_lock);
			_stop = true;
		}
		_wake.notify_one();
		_thread.join();
		SDL_DestroySurface(_done);
	}

	SdlOverlayWorker(const SdlOverlayWorker&) = delete;
	SdlOverlayWorker& operator=(const SdlOverlayWorker&) = delete;

	void post(std::function<SDL_Surface*()> job)
	{
		{
			std::scoped_lock lock(_lock);
			_job = std::move(job);
		}
		_wake.notify_one();
	}

	/* The newest finished surface, or nullptr; the caller owns it. */
	SDL_Surface* take()
	{
		std::scoped_lock lock(_lock);
		return std::exchange(_done, nullptr);
	}

  private:
	void run()
	{
		std::unique_lock lock(_lock);
		for (;;)
		{
			_wake.wait(lock, [this] { return _stop || _job; });
			if (_stop)
				return;
			auto job = std::exchange(_job, nullptr);
			lock.unlock();
			auto surface = job();
			lock.lock();
			SDL_DestroySurface(std::exchange(_done, surface));
		}
	}

	std::mutex _lock;
	std::condition_variable _wake;
	std::function<SDL_Surface*()> _job;
	SDL_Surface* _done = nullptr;
	bool _stop = false;
	std::thread _thread; /* last: run() uses the others */
};

SdlWindow::SdlWindow(SDL_DisplayID id, const std::string& title, const SDL_Rect& rect,
                     [[maybe_unused]] Uint32 flags, [[maybe_unused]] bool waylandInsets,
                     [[maybe_unused]] bool presenter)
    : _initialW(rect.w), _initialH(rect.h), _displayID(id)
{
	float pd = SDL_GetDisplayContentScale(id);
	if (pd <= 0.0f)
		pd = 1.0f;
	const int createW = static_cast<int>(std::ceil(static_cast<float>(rect.w) / pd));
	const int createH = static_cast<int>(std::ceil(static_cast<float>(rect.h) / pd));

	auto props = SDL_CreateProperties();
	SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title.c_str());
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, rect.x);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, rect.y);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, createW);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, createH);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);

	if (flags & SDL_WINDOW_HIGH_PIXEL_DENSITY)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);

	if (flags & SDL_WINDOW_FULLSCREEN)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);

	if (flags & SDL_WINDOW_BORDERLESS)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, true);

	if (flags & SDL_WINDOW_TRANSPARENT)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_TRANSPARENT_BOOLEAN, true);

	/* RAIL windows are created hidden until first paint to avoid black flash. */
	if (flags & SDL_WINDOW_HIDDEN)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);

#if SDL_VERSION_ATLEAST(3, 5, 0)
	if (waylandInsets)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_WAYLAND_ENABLE_INSETS_BOOLEAN, true);
#endif

	_window = SDL_CreateWindowWithProperties(props);
	SDL_DestroyProperties(props);
	SDL_SetHint(SDL_HINT_APP_NAME, "");
	std::ignore = SDL_SyncWindow(_window);

#if defined(_WIN32)
	if (presenter && presenterEnabled())
	{
		auto hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(_window),
		                                   SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
		_presenter = SdlD3D11Presenter::create(hwnd, vsync(), zeroCopyEnabled());
		if (!_presenter)
		{
			SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
			            "Direct3D 11 presenter unavailable, using the SDL renderer");
			setPresenter(false);
		}
	}
#endif

	if (!_presenter)
		_renderer = SDL_CreateRenderer(_window, nullptr);

	/* SDL3 creates renderers with vsync disabled, so presents tear. Enabling it
	 * makes SDL_RenderPresent block until the next refresh, which throttles the
	 * update path in updateSurface() to the display rate. */
	if (_renderer)
	{
		if (!SDL_SetRenderVSync(_renderer, vsync() ? 1 : SDL_RENDERER_VSYNC_DISABLED))
			SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "SDL_SetRenderVSync: %s", SDL_GetError());
	}

	std::ignore = resizeToScale();

	_monitor = query(_window, id, true);
}

SdlWindow::SdlWindow(SdlWindow&& other) noexcept
    : _presenter(std::move(other._presenter)), _presentPending(other._presentPending),
      _presentSlot(other._presentSlot), _presentPendingSince(other._presentPendingSince),
      _presentPendingQpc(other._presentPendingQpc), _vblank(std::move(other._vblank)),
      _timingSlackUs(std::move(other._timingSlackUs)), _timingSince(other._timingSince),
      _periodSentSeq(other._periodSentSeq), _window(other._window),
      _videoOverlays(std::move(other._videoOverlays)), _renderer(other._renderer),
      _renderTarget(other._renderTarget), _gdiTexture(other._gdiTexture),
      _overlayPainter(std::move(other._overlayPainter)),
      _gdiTextureW(other._gdiTextureW), _gdiTextureH(other._gdiTextureH),
      _initialW(other._initialW), _initialH(other._initialH), _displayID(other._displayID),
      _layoutPosition(other._layoutPosition), _offset_x(other._offset_x),
      _offset_y(other._offset_y), _monitor(other._monitor),
      _monitorIndex(other._monitorIndex.load()), _sdrWhite(other._sdrWhite.load()),
      _notificationText(std::move(other._notificationText)),
      _notificationColor(other._notificationColor), _notification(std::move(other._notification)),
      _notificationChanged(other._notificationChanged),
      _notificationBottom(other._notificationBottom), _cursor(std::move(other._cursor))
{
	other._videoOverlays.clear();
	other._window = nullptr;
	other._renderer = nullptr;
	other._renderTarget = nullptr;
	other._gdiTexture = nullptr;
}

SdlWindow::~SdlWindow()
{
	_overlayWorker.reset();
	/* Before the window it draws to. */
	_presenter.reset();
	_vblank.reset();
	for (auto& o : _videoOverlays)
		SDL_DestroyTexture(o.second.texture);
	/* its text lives in the renderer */
	_overlayPainter.reset();
	if (_gdiTexture)
		SDL_DestroyTexture(_gdiTexture);
	if (_renderTarget)
		SDL_DestroyTexture(_renderTarget);
	if (_renderer)
		SDL_DestroyRenderer(_renderer);
	if (_window)
		SDL_DestroyWindow(_window);
}

SDL_WindowID SdlWindow::id() const
{
	if (!_window)
		return 0;
	return SDL_GetWindowID(_window);
}

SDL_DisplayID SdlWindow::displayIndex() const
{
	if (!_window)
		return 0;
	return SDL_GetDisplayForWindow(_window);
}

SDL_Rect SdlWindow::rect() const
{
	return rect(_window);
}

SDL_Rect SdlWindow::bounds() const
{
	SDL_Rect rect = {};
	if (_window)
	{
		if (!SDL_GetWindowPosition(_window, &rect.x, &rect.y))
			return {};
		if (!SDL_GetWindowSize(_window, &rect.w, &rect.h))
			return {};
	}
	return rect;
}

SDL_Window* SdlWindow::window() const
{
	return _window;
}

SDL_Renderer* SdlWindow::renderer() const
{
	return _renderer;
}

Sint32 SdlWindow::offsetX() const
{
	return _offset_x;
}

void SdlWindow::setOffsetX(Sint32 x)
{
	_offset_x = x;
}

void SdlWindow::setOffsetY(Sint32 y)
{
	_offset_y = y;
}

Sint32 SdlWindow::offsetY() const
{
	return _offset_y;
}

SDL_Point SdlWindow::layoutPosition() const
{
	return _layoutPosition;
}

void SdlWindow::setLayoutPosition(const SDL_Point& pos)
{
	_layoutPosition = pos;
}

rdpMonitor SdlWindow::monitor(bool isPrimary) const
{
	auto m = _monitor;
	if (isPrimary)
	{
		m.x = 0;
		m.y = 0;
	}
	return m;
}

void SdlWindow::setMonitor(rdpMonitor monitor)
{
	_monitor = monitor;
}

UINT16 SdlWindow::monitorIndex() const
{
	return _monitorIndex;
}

void SdlWindow::setMonitorIndex(UINT16 index)
{
	_monitorIndex = index;
}

float SdlWindow::scale() const
{
	return SDL_GetWindowDisplayScale(_window);
}

SDL_DisplayOrientation SdlWindow::orientation() const
{
	const auto did = displayIndex();
	return SDL_GetCurrentDisplayOrientation(did);
}

bool SdlWindow::grabKeyboard(bool enable)
{
	if (!_window)
		return false;
	SDL_SetWindowKeyboardGrab(_window, enable);
	return true;
}

bool SdlWindow::grabMouse(bool enable)
{
	if (!_window)
		return false;
	/* The rect held the cursor where the server's pointer was. */
	if (!enable && !SDL_SetWindowMouseRect(_window, nullptr))
		return false;
	return SDL_SetWindowRelativeMouseMode(_window, enable);
}

void SdlWindow::setBordered(bool bordered)
{
	if (_window)
		SDL_SetWindowBordered(_window, bordered);
	/* No SDL_SyncWindow: this runs for every window event, and on macOS each one waited for SDL's
	 * sync timeout (2.5 s) while a full screen change was pending. SDL ignores an unchanged border
	 * anyway. */
}

void SdlWindow::raise()
{
	SDL_RaiseWindow(_window);
	std::ignore = SDL_SyncWindow(_window);
}

void SdlWindow::resizeable(bool use)
{
	SDL_SetWindowResizable(_window, use);
	std::ignore = SDL_SyncWindow(_window);
}

void SdlWindow::fullscreen(bool enter, bool forceOriginalDisplay)
{
	if (enter && forceOriginalDisplay && _displayID != 0)
	{
		/* Move the window to the desired display. We should not wait
		 * for the window to be moved, because some backends can refuse
		 * the move. The intent of moving the window is enough for SDL
		 * to decide which display will be used for fullscreen. */
		SDL_Rect rect = {};
		std::ignore = SDL_GetDisplayBounds(_displayID, &rect);
		std::ignore = SDL_SetWindowPosition(_window, rect.x, rect.y);
	}
	std::ignore = SDL_SetWindowFullscreen(_window, enter);
	std::ignore = SDL_SyncWindow(_window);
}

void SdlWindow::minimize()
{
	SDL_MinimizeWindow(_window);
	std::ignore = SDL_SyncWindow(_window);
}

bool SdlWindow::resizeToScale()
{
	if (!_window || _initialW <= 0 || _initialH <= 0)
		return false;
	if ((SDL_GetWindowFlags(_window) & SDL_WINDOW_FULLSCREEN) != 0)
		return true;

	float pd = SDL_GetWindowPixelDensity(_window);
	if (pd <= 0.0f)
		pd = 1.0f;

	/* On macOS window sizes are in points, and a HighDPI display has more than one pixel
	 * per point. Keep the requested size in points, like the native mac client did, and let
	 * local scaling fill the window. Dividing by the pixel density would make the window a
	 * quarter of the expected area on a Retina display. */
	if (isHighDPIWindowsMode(_window) == MODE_MACOS)
		pd = 1.0f;

	const int targetW = static_cast<int>(std::ceil(static_cast<float>(_initialW) / pd));
	const int targetH = static_cast<int>(std::ceil(static_cast<float>(_initialH) / pd));

	int curW = 0;
	int curH = 0;
	if (!SDL_GetWindowSize(_window, &curW, &curH))
		return false;

	if (curW == targetW && curH == targetH)
		return true;

	return resize({ targetW, targetH });
}

bool SdlWindow::resize(const SDL_Point& size)
{
	return SDL_SetWindowSize(_window, size.x, size.y);
}

void SdlWindow::ensureRenderTarget()
{
	if (!_renderer)
		return;

	int w = 0;
	int h = 0;
	if (!SDL_GetWindowSizeInPixels(_window, &w, &h))
		return;
	if (w <= 0 || h <= 0)
		return;

	/* Recreate if missing or if window size changed */
	if (_renderTarget)
	{
		float tw = 0;
		float th = 0;
		if (!SDL_GetTextureSize(_renderTarget, &tw, &th))
			return;
		if (static_cast<int>(tw) == w && static_cast<int>(th) == h)
			return;

		SDL_LogInfo(SDL_LOG_CATEGORY_RENDER, "render target %dx%d -> %dx%d", static_cast<int>(tw),
		            static_cast<int>(th), w, h);
		SDL_DestroyTexture(_renderTarget);
		/* Must not stay set: if the create below fails we would keep using a
		 * destroyed texture. */
		_renderTarget = nullptr;
	}

	_renderTarget =
	    SDL_CreateTexture(_renderer, SDL_PIXELFORMAT_BGRA32, SDL_TEXTUREACCESS_TARGET, w, h);
	if (!_renderTarget)
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_CreateTexture (render target): %s",
		             SDL_GetError());
		return;
	}
	/* Verbatim, never blended: a transparent window's alpha<0xFF regions would render black. */
	std::ignore = SDL_SetTextureBlendMode(_renderTarget, SDL_BLENDMODE_NONE);

	/* Clear once: transparent so windows never flash black before painting. */
	if (SDL_SetRenderTarget(_renderer, _renderTarget))
	{
		std::ignore = SDL_SetRenderDrawColor(_renderer, 0x00, 0x00, 0x00, 0x00);
		std::ignore = SDL_RenderClear(_renderer);
	}
}

bool SdlWindow::drawRect(SDL_Surface* surface, SDL_Point offset, const SDL_Rect& srcRect)
{
	WINPR_ASSERT(surface);
	SDL_Rect dstRect = { offset.x + srcRect.x, offset.y + srcRect.y, srcRect.w, srcRect.h };
	return blit(surface, srcRect, dstRect);
}

void* SdlWindow::createShared(Uint64 id, int w, int h, Uint32 fourcc, Uint32 luidLow,
                              Sint32 luidHigh)
{
#if defined(_WIN32)
	if (_presenter)
		return _presenter->createShared(id, w, h, fourcc, luidLow, luidHigh);
#endif
	return nullptr;
}

bool SdlWindow::drawShared(Uint64 id, int w, int h, SDL_Point offset, const SDL_FPoint& scale,
                           const std::vector<SDL_Rect>& rects, Uint32 colorspace, Uint32 eotf)
{
	if (!_presenter)
		return false;
#if defined(_WIN32)
	_presenter->setColorTag(colorspace, eotf);
#else
	WINPR_UNUSED(colorspace);
	WINPR_UNUSED(eotf);
#endif
	return presenterUpload(nullptr, id, w, h, offset, scale, rects);
}

void SdlWindow::dropShared(Uint64 id)
{
#if defined(_WIN32)
	if (_presenter)
		_presenter->dropShared(id);
#endif
}

bool SdlWindow::presenterUpload(SDL_Surface* surface, Uint64 sharedId, int w, int h,
                                SDL_Point offset, const SDL_FPoint& scale,
                                const std::vector<SDL_Rect>& rects)
{
#if defined(_WIN32)
	_presenter->setMapping(offset, scale);

	const auto start = SDL_GetTicksNS();
	SdlD3D11Presenter::UploadInfo info;
	const auto uploaded = surface ? _presenter->upload(surface, rects, &info)
	                              : _presenter->uploadShared(sharedId, rects, &info);
	if (!uploaded)
		return false;
	const auto now = SDL_GetTicksNS();
	addStat(STAT_UPLOAD, now - start);

	using Path = SdlD3D11Presenter::UploadPath;
	const auto path = static_cast<int>(info.path);
	/* Not the gdi buffer: in a weaselway session it only fills the window
	 * until the first frame comes through shared memory or VAIL. */
	if ((info.bytes > 0) && (info.path != Path::cpu) && (path != _uploadPath))
	{
		/* The SDL thread tells the user; this may be the render thread. */
		_uploadPath = path;
		SDL_Event ev = {};
		ev.type = SDL_EVENT_USER_UPLOAD_PATH;
		ev.user.code = path;
		(void)SDL_PushEvent(&ev);
	}

	if (showStats())
	{
		_statsBlits += rects.empty() ? 1 : rects.size();
		_statsBytes += info.bytes;
		if (info.bytes > 0)
		{
			auto& stat = _statsUploads[(info.path >= Path::vail) ? 2
			                           : (info.path == Path::section) ? 1
			                                                          : 0];
			stat.count++;
			stat.bytes += info.bytes;
			stat.busyNS += now - start;
		}
	}
	_gdiTextureW = w;
	_gdiTextureH = h;

	/* In window pixels, where the presenter draws them. */
	if (showDamage())
	{
		const auto toWindow = [&](const SDL_Rect& r)
		{
			const auto x0 = static_cast<float>(r.x) * scale.x;
			const auto y0 = static_cast<float>(r.y) * scale.y;
			const auto x1 = static_cast<float>(r.x + r.w) * scale.x;
			const auto y1 = static_cast<float>(r.y + r.h) * scale.y;
			_damageRects.push_back({ offset.x + static_cast<int>(std::floor(x0)),
			                         offset.y + static_cast<int>(std::floor(y0)),
			                         static_cast<int>(std::ceil(x1) - std::floor(x0)),
			                         static_cast<int>(std::ceil(y1) - std::floor(y0)) });
		};
		if (rects.empty())
			toWindow({ 0, 0, w, h });
		for (const auto& r : rects)
			toWindow(r);
	}

	_presentCursorOnly = false;
	markPresentPending(now);
	return true;
#else
	return false;
#endif
}

void SdlWindow::markPresentPending([[maybe_unused]] Uint64 now)
{
#if defined(_WIN32)
	if (!_presentPending)
	{
		_presentPendingSince = now;
		LARGE_INTEGER qpc = {};
		(void)QueryPerformanceCounter(&qpc);
		_presentPendingQpc = qpc.QuadPart;
	}
	_presentPending = true;
#endif
}

bool SdlWindow::drawRects(SDL_Surface* surface, SDL_Point offset,
                          const std::vector<SDL_Rect>& rects)
{
	if (_presenter)
		return presenterUpload(surface, 0, surface->w, surface->h, offset, { 1.0f, 1.0f }, rects);
	if (rects.empty())
	{
		return drawRect(surface, offset, { 0, 0, surface->w, surface->h });
	}
	for (auto& srcRect : rects)
	{
		if (!drawRect(surface, offset, srcRect))
			return false;
	}
	return true;
}

static SDL_Rect scaledDstRect(const SDL_FPoint& scale, const SDL_Rect& srcRect)
{
	SDL_Rect dstRect = {};
	float ix = 0.0f;
	float iy = 0.0f;
	const auto modx = std::modf(static_cast<float>(srcRect.x) * scale.x, &ix);
	const auto mody = std::modf(static_cast<float>(srcRect.y) * scale.y, &iy);
	auto sw = std::ceil(static_cast<float>(srcRect.w) * scale.x) + std::ceil(modx);
	auto sh = std::ceil(static_cast<float>(srcRect.h) * scale.y) + std::ceil(mody);
	dstRect.x = static_cast<Sint32>(ix);
	dstRect.w = static_cast<Sint32>(sw);
	dstRect.y = static_cast<Sint32>(iy);
	dstRect.h = static_cast<Sint32>(sh);
	return dstRect;
}

bool SdlWindow::drawScaledRect(SDL_Surface* surface, const SDL_FPoint& scale,
                               const SDL_Rect& srcRect)
{
	auto dstRect = scaledDstRect(scale, srcRect);
	return blit(surface, srcRect, dstRect);
}

bool SdlWindow::drawScaledRects(SDL_Surface* surface, const SDL_FPoint& scale,
                                const std::vector<SDL_Rect>& rects)
{
	if (_presenter)
		return presenterUpload(surface, 0, surface->w, surface->h, { 0, 0 }, scale, rects);
	if (rects.empty())
	{
		return drawScaledRect(surface, scale, { 0, 0, surface->w, surface->h });
	}

	/* Upload every dirty rect before drawing any of them: scaling filters linearly, so the
	 * edge of each drawn rect also samples the texels just outside it. Drawn one by one,
	 * those can be a neighbouring dirty rect that is not uploaded yet, and the old picture
	 * stays behind as a faint line along the edge until that area changes again. */
	for (const auto& srcRect : rects)
	{
		if (!upload(surface, srcRect))
			return false;
	}
	for (const auto& srcRect : rects)
	{
		if (!render(srcRect, scaledDstRect(scale, srcRect)))
			return false;
	}
	return true;
}

bool SdlWindow::fill(Uint8 r, Uint8 g, Uint8 b, Uint8 a)
{
	/* The presenter clears around the desktop on every present, and a window
	 * surface would fight with its swap chain. */
	if (_presenter)
		return true;
	if (_renderer)
	{
		ensureRenderTarget();
		if (!SDL_SetRenderTarget(_renderer, _renderTarget))
			return false;
		if (!SDL_SetRenderDrawColor(_renderer, r, g, b, a))
			return false;
		return SDL_RenderClear(_renderer);
	}
	return fill(_window, r, g, b, a);
}

bool SdlWindow::fill(SDL_Window* window, Uint8 r, Uint8 g, Uint8 b, Uint8 a)
{
	auto surface = SDL_GetWindowSurface(window);
	if (!surface)
		return false;
	SDL_Rect rect = { 0, 0, surface->w, surface->h };
	auto color = SDL_MapSurfaceRGBA(surface, r, g, b, a);

	return SDL_FillSurfaceRect(surface, &rect, color);
}

static rdpMonitor makeMonitor(SDL_DisplayID id, const SDL_Rect& r, float factor,
                              bool forceAsPrimary)
{
	const float dpi = std::roundf(factor * 100.0f);

	/* A compositor without an output can report a display of 0x0 (Xwayland in a headless
	 * mutter), the caller skips such a display. */
	if ((r.w <= 0) || (r.h <= 0))
	{
		SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "display %" PRIu32 ": invalid size %dx%d", id, r.w,
		            r.h);
		return {};
	}

	const auto primary = SDL_GetPrimaryDisplay();
	const auto orientation = SDL_GetCurrentDisplayOrientation(id);
	const auto rdp_orientation = sdl::utils::orientaion_to_rdp(orientation);

	rdpMonitor monitor{};
	monitor.orig_screen = id;
	monitor.x = r.x;
	monitor.y = r.y;
	monitor.width = r.w;
	monitor.height = r.h;
	monitor.is_primary = forceAsPrimary || (id == primary);
	monitor.attributes.desktopScaleFactor = static_cast<UINT32>(dpi);
	monitor.attributes.deviceScaleFactor = 100;
	monitor.attributes.orientation = rdp_orientation;
	/* The physical size is in millimetres and ignored outside 10 to 10000 ([MS-RDPBCGR]
	 * 2.2.1.3.9.1, [MS-RDPEDISP] 2.2.2.2.1). SDL3 does not know a display's physical size, so
	 * leave it at 0 (not given) instead of sending the size in pixels as millimetres. */
	monitor.attributes.physicalWidth = 0;
	monitor.attributes.physicalHeight = 0;

	const auto cat = SDL_LOG_CATEGORY_APPLICATION;
	SDL_LogDebug(cat, "monitor.orig_screen                   %" PRIu32, monitor.orig_screen);
	SDL_LogDebug(cat, "monitor.x                             %" PRId32, monitor.x);
	SDL_LogDebug(cat, "monitor.y                             %" PRId32, monitor.y);
	SDL_LogDebug(cat, "monitor.width                         %" PRId32, monitor.width);
	SDL_LogDebug(cat, "monitor.height                        %" PRId32, monitor.height);
	SDL_LogDebug(cat, "monitor.is_primary                    %" PRIu32, monitor.is_primary);
	SDL_LogDebug(cat, "monitor.attributes.desktopScaleFactor %" PRIu32,
	             monitor.attributes.desktopScaleFactor);
	SDL_LogDebug(cat, "monitor.attributes.deviceScaleFactor  %" PRIu32,
	             monitor.attributes.deviceScaleFactor);
	SDL_LogDebug(cat, "monitor.attributes.orientation        %s",
	             freerdp_desktop_rotation_flags_to_string(monitor.attributes.orientation));
	SDL_LogDebug(cat, "monitor.attributes.physicalWidth      %" PRIu32,
	             monitor.attributes.physicalWidth);
	SDL_LogDebug(cat, "monitor.attributes.physicalHeight     %" PRIu32,
	             monitor.attributes.physicalHeight);
	return monitor;
}

rdpMonitor SdlWindow::query(SDL_Window* window, SDL_DisplayID id, bool forceAsPrimary)
{
	if (!window)
		return {};
	return makeMonitor(id, rect(window, forceAsPrimary), SDL_GetWindowDisplayScale(window),
	                   forceAsPrimary);
}

/* Dummy windows report wrong sizes on Wayland and X11. Windows display data does not
 * depend on a placed window either, so use the display for these drivers. */
static rdpMonitor queryDisplay(SDL_DisplayID id, bool forceAsPrimary)
{
	SDL_Rect r = {};
	const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(id);
	if (!mode || !SDL_GetDisplayBounds(id, &r))
	{
		SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "display %" PRIu32 ": %s", id, SDL_GetError());
		return {};
	}
	if (forceAsPrimary)
	{
		r.x = 0;
		r.y = 0;
	}
	r.w = static_cast<int>(std::roundf(static_cast<float>(r.w) * mode->pixel_density));
	r.h = static_cast<int>(std::roundf(static_cast<float>(r.h) * mode->pixel_density));
	return makeMonitor(id, r, mode->pixel_density * SDL_GetDisplayContentScale(id), forceAsPrimary);
}

SDL_Rect SdlWindow::rect(SDL_Window* window, bool forceAsPrimary)
{
	SDL_Rect rect = {};
	if (!window)
		return {};

	if (!forceAsPrimary)
	{
		if (!SDL_GetWindowPosition(window, &rect.x, &rect.y))
			return {};
	}

	if (!SDL_GetWindowSizeInPixels(window, &rect.w, &rect.h))
		return {};

	const bool placeholder = (rect.w < 200) || (rect.h < 200);
	if (placeholder && tryFallback(true))
	{
		/* On wlroots compositors (Sway, river, etc.), windows that are hidden/unmapped
		 * don't get their actual display dimensions. The dummy window returns its creation size
		 * (64x64) instead of the display size. This causes validation errors since we require >=
		 * 200px. Workaround: If we got dimensions that are too small, query the display directly.
		 */

		const auto displayID = SDL_GetDisplayForWindow(window);
		SDL_Rect displayBounds = {};
		if (SDL_GetDisplayBounds(displayID, &displayBounds))
		{
			if (forceAsPrimary)
			{
				rect.x = 0;
				rect.y = 0;
			}
			else
			{
				/* The dummy window is centered on the display by the compositor, so its
				 * position is not the display origin. Use the display bounds as for w/h. */
				rect.x = displayBounds.x;
				rect.y = displayBounds.y;
			}
			rect.w = displayBounds.w;
			rect.h = displayBounds.h;

			float factor = 1.0f;
			const auto mode = SDL_GetCurrentDisplayMode(displayID);
			if (mode && (mode->pixel_density > 1.0f))
				factor = mode->pixel_density;
			else
			{
				const float contentScale = SDL_GetDisplayContentScale(displayID);
				if (contentScale > 1.0f)
					factor = contentScale;
			}
			if (factor > 1.0f)
			{
				const auto fw = static_cast<float>(rect.w);
				const auto fh = static_cast<float>(rect.h);
				rect.w = static_cast<int>(std::roundf(fw * factor));
				rect.h = static_cast<int>(std::roundf(fh * factor));
			}
		}
	}

	return rect;
}

SdlWindow::HighDPIMode SdlWindow::isHighDPIWindowsMode(SDL_Window* window)
{
	if (!window)
		return MODE_INVALID;

	const auto id = SDL_GetDisplayForWindow(window);
	if (id == 0)
		return MODE_INVALID;

	const auto cs = SDL_GetDisplayContentScale(id);
	const auto ds = SDL_GetWindowDisplayScale(window);
	const auto pd = SDL_GetWindowPixelDensity(window);

	/* mac os x style, but no HighDPI display */
	if ((cs == 1.0f) && (ds == 1.0f) && (pd == 1.0f))
		return MODE_NONE;

	/* mac os x style HighDPI */
	if ((cs == 1.0f) && (ds > 1.0f) && (pd > 1.0f))
		return MODE_MACOS;

	/* rest is windows style */
	return MODE_WINDOWS;
}

/* Lazily create or recreate the persistent streaming GDI texture to match `surface`. */
bool SdlWindow::ensureGdiTexture(SDL_Surface* surface)
{
	if (_gdiTexture && (_gdiTextureW == surface->w) && (_gdiTextureH == surface->h))
		return true;
	if (_gdiTexture)
		SDL_DestroyTexture(_gdiTexture);
	_gdiTexture = SDL_CreateTexture(_renderer, surface->format, SDL_TEXTUREACCESS_STREAMING,
	                                surface->w, surface->h);
	if (!_gdiTexture)
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_CreateTexture: %s", SDL_GetError());
		return false;
	}
	std::ignore = SDL_SetTextureBlendMode(_gdiTexture, SDL_BLENDMODE_NONE);
	_gdiTextureW = surface->w;
	_gdiTextureH = surface->h;
	return true;
}

bool SdlWindow::blit(SDL_Surface* surface, const SDL_Rect& srcRect, SDL_Rect& dstRect)
{
	return upload(surface, srcRect) && render(srcRect, dstRect);
}

bool SdlWindow::upload(SDL_Surface* surface, const SDL_Rect& srcRect)
{
	if (!_renderer || !surface)
		return false;

	/* Before rendering into it, not after: updateSurface() used to be the only
	 * caller, so a missing or stale-sized target meant this blit went to the
	 * window backbuffer instead and was then overwritten by the target's older
	 * contents -- one frame behind, every frame. */
	ensureRenderTarget();

	if (!ensureGdiTexture(surface))
		return false;

	/* Upload only the dirty region */
	const auto* details = SDL_GetPixelFormatDetails(surface->format);
	const int bpp = details ? details->bytes_per_pixel : 4;
	const auto* pixels = static_cast<const uint8_t*>(surface->pixels) +
	                     (1ll * srcRect.y * surface->pitch) + (1ll * srcRect.x * bpp);
	const auto uploadStart = SDL_GetTicksNS();
	if (!SDL_UpdateTexture(_gdiTexture, &srcRect, pixels, surface->pitch))
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_UpdateTexture: %s", SDL_GetError());
		return false;
	}
	addStat(STAT_UPLOAD, SDL_GetTicksNS() - uploadStart);

	if (showStats())
	{
		/* The dirty region, not the whole surface: this is what was actually
		 * handed over, so it tracks the incremental path rather than the
		 * framebuffer size. */
		_statsBlits++;
		_statsBytes += 1ull * srcRect.w * srcRect.h * static_cast<unsigned>(bpp);
	}
	return true;
}

bool SdlWindow::render(const SDL_Rect& srcRect, const SDL_Rect& dstRect)
{
	if (!_renderer || !_gdiTexture)
		return false;

	const auto renderStart = SDL_GetTicksNS();

	/* Render onto persistent render target to accumulate dirty rects */
	if (!SDL_SetRenderTarget(_renderer, _renderTarget))
		return false;

	SDL_FRect fsrc = { static_cast<float>(srcRect.x), static_cast<float>(srcRect.y),
		               static_cast<float>(srcRect.w), static_cast<float>(srcRect.h) };
	SDL_FRect fdst = { static_cast<float>(dstRect.x), static_cast<float>(dstRect.y),
		               static_cast<float>(dstRect.w), static_cast<float>(dstRect.h) };
	if (!SDL_RenderTexture(_renderer, _gdiTexture, &fsrc, &fdst))
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_RenderTexture: %s", SDL_GetError());
		return false;
	}

	if (showStats())
	{
		/* SDL batches draw calls; without the flush the copy would be billed
		 * to whatever flushes next. */
		(void)SDL_FlushRenderer(_renderer);
		addStat(STAT_RENDER, SDL_GetTicksNS() - renderStart);
	}

	if (showDamage())
		_damageRects.push_back(dstRect);

	return true;
}

/* Set from the command line before the first window is created, read from the
 * SDL thread only. */
static std::atomic<bool> s_showDamage{ false }; /* the hotkey toggles it */
static std::atomic<bool> s_showStats{ false }; /* the hotkey toggles it */
static float s_statsScale = 2.0f;
static const float s_statsLineHeight = static_cast<float>(SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE) + 2.0f;
static bool s_vsync = true;
#if defined(_WIN32)
static bool s_presenter = true;
#else
static bool s_presenter = false;
#endif
static bool s_zeroCopy = true;
static FILE* s_statsLog = nullptr; /* never closed, lives as long as the process */

/* Graph and legend colours per stage, 0xRRGGBB, and for late frames. */
static constexpr std::array<Uint32, SdlWindow::STAT_COUNT> s_stageColors = {
	0x64b5f6, 0xffb74d, 0x81c784, 0xf06292, 0xa1887f, 0xba68c8, 0xfff176, 0xbdbdbd, 0xe6e1e5
};
static constexpr Uint32 s_lateColor = 0xef5350;
static constexpr Uint32 s_droppedColor = 0x4dd0e1;

void SdlWindow::setVSync(bool enable)
{
	s_vsync = enable;
}

bool SdlWindow::vsync()
{
	return s_vsync;
}

void SdlWindow::setPresenter(bool enable)
{
#if defined(_WIN32)
	s_presenter = enable;
#else
	(void)enable;
#endif
}

bool SdlWindow::presenterEnabled()
{
	return s_presenter;
}

void SdlWindow::setZeroCopy(bool enable)
{
	s_zeroCopy = enable;
}

bool SdlWindow::zeroCopyEnabled()
{
	return s_zeroCopy;
}

bool SdlWindow::hasPresenter() const
{
	return _presenter != nullptr;
}

void* SdlWindow::presentHandle() const
{
#if defined(_WIN32)
	if (_presenter)
		return _presenter->waitHandle();
#endif
	return nullptr;
}

bool SdlWindow::copyPending() const
{
#if defined(_WIN32)
	if (_presenter)
		return _presenter->copyPending();
#endif
	return false;
}

void* SdlWindow::copyHandle() const
{
#if defined(_WIN32)
	if (_presenter)
		return _presenter->copyHandle();
#endif
	return nullptr;
}

bool SdlWindow::presentPending() const
{
	return _presentPending;
}

bool SdlWindow::hasPresentSlot() const
{
	return _presentSlot;
}

void SdlWindow::presentSlot()
{
	_presentSlot = true;
}

void SdlWindow::presenterPresent(const std::vector<SDL_Rect>& damage)
{
#if defined(_WIN32)
	const auto drawStart = SDL_GetTicksNS();
	addStat(STAT_SWAPWAIT, drawStart - _presentPendingSince);

	/* Only a cursor moved: no frame for the stats or the server's timing. */
	const bool frame = !_presentCursorOnly;
	_presentPending = false;
	_presentSlot = false;
	_presentCursorOnly = false;
	{
		std::unique_lock lock(_notificationLock);
		if (_notificationChanged &&
		    _presenter->setNotification(_notification.get(), _notificationBottom))
			_notificationChanged = false;
	}
	{
		std::unique_lock lock(_cursorLock);
		if (_cursor.imageChanged &&
		    _presenter->setCursor(_cursor.image.get(), _cursor.hotspot))
			_cursor.imageChanged = false;
		_presenter->setCursorPosition(_cursor.pos, _cursor.visible);
		_cursor.changed = false;
	}
	applyOverlay();
	_presenter->setDamage(damage);
	_presenter->setSdrWhite(_sdrWhite);
	if (!_presenter->draw())
		return;
	const auto presentStart = SDL_GetTicksNS();
	addStat(STAT_COMPOSITE, presentStart - drawStart);

	if (!_presenter->present())
		return;
	if (frame)
		recordPresentTiming();
	/* Each step of a fade is a present of its own, one per vblank. */
	if (_presenter->animating())
		markPresentPending(SDL_GetTicksNS());

	if (frame && showStats())
	{
		const auto now = SDL_GetTicksNS();
		addStat(STAT_PRESENT, now - presentStart);
		int late = -1;
		if (_frameStats.frameQueuedAt != 0)
		{
			addStat(STAT_TOTAL, now - _frameStats.frameQueuedAt);
			late = missedVBlank(_frameStats.frameQueuedAt, now);
		}
		commitFrameStats(frameInterval(now), late);
		_statsFrames++;
		/* New numbers twice a second, the graphs ten times. Shows from the
		 * first present after the overlay thread is done. */
		const bool graphs = _statsText.size() > STAT_COUNT;
		if (updateStats() || (graphs && (now - _overlayPostedNs >= 100000000ull)))
		{
			_overlayPostedNs = now;
			updatePresenterOverlay();
		}
	}
#endif
}

static std::atomic<WwDisplayClientContext*> s_presentTiming = nullptr;

void SdlWindow::setPresentTimingChannel(WwDisplayClientContext* ww)
{
	s_presentTiming = ww;
}

/* weaselwayd moves the guest's vblank so that frames are ready a few ms
 * before the monitor's. It gets the late tail, the 10th percentile, about
 * twice a second. Without vsync there is no vblank to line up with. */
void SdlWindow::recordPresentTiming()
{
#if defined(_WIN32)
	auto ww = s_presentTiming.load();
	if (!ww || !s_vsync || !vblank())
		return;
	const auto slack = _vblank->slackUs(_presentPendingQpc);
	if (slack < 0)
		return;

	const auto now = SDL_GetTicksNS();
	if (_timingSince == 0)
		_timingSince = now;
	_timingSlackUs.push_back(slack);
	if (now - _timingSince < 500000000ull)
		return;

	/* A few frames after a pause say little. */
	auto& v = _timingSlackUs;
	if (v.size() >= 10)
	{
		const auto pct = [&v](size_t p)
		{
			auto it = v.begin() + static_cast<std::ptrdiff_t>(v.size() * p / 100);
			std::nth_element(v.begin(), it, v.end());
			return *it;
		};
		const auto p10 = pct(10);
		const auto p50 = pct(50);
		const auto p90 = pct(90);
		const auto frames = static_cast<UINT32>(v.size());
		const auto rc = ww->SendPresentTiming(ww, _monitorIndex, frames, p10);
		if (s_statsLog)
			(void)fprintf(s_statsLog, "[timing] %u frames  slack p10/50/90 %d/%d/%d us  rc %u\n",
			              frames, p10, p50, p90, rc);
	}
	v.clear();
	_timingSince = now;

	/* For the server's vblank to run at the monitor's real rate. */
	uint64_t seq = 0;
	const auto periodNs = _vblank->periodNs(&seq);
	if ((seq != _periodSentSeq) && ww->SendVBlankPeriod)
	{
		const auto rc = ww->SendVBlankPeriod(ww, _monitorIndex, periodNs);
		_periodSentSeq = seq;
		if (s_statsLog)
			(void)fprintf(s_statsLog, "[timing] vblank period %u ns  rc %u\n", periodNs, rc);
	}
#endif
}

SdlWin32VBlank* SdlWindow::vblank()
{
#if defined(_WIN32)
	if (!_vblank)
	{
		auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(
		    SDL_GetWindowProperties(_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
		if (hwnd)
			_vblank = std::make_unique<SdlWin32VBlank>(hwnd);
	}
#endif
	return _vblank.get();
}

/* The swap chain takes a frame at a vblank, so a frame is presented right
 * after the first vblank after it was queued. It is late if it is presented
 * after the second: it shows a refresh later than it could have. */
int SdlWindow::missedVBlank([[maybe_unused]] Uint64 queuedNs, [[maybe_unused]] Uint64 nowNs)
{
#if defined(_WIN32)
	if (!s_vsync || (nowNs < queuedNs) || !vblank())
		return -1;
	LARGE_INTEGER qpc = {};
	LARGE_INTEGER freq = {};
	(void)QueryPerformanceCounter(&qpc);
	(void)QueryPerformanceFrequency(&freq);
	const auto ago = static_cast<double>(SDL_GetTicksNS() - queuedNs) / 1e9 *
	                 static_cast<double>(freq.QuadPart);
	const auto slack = _vblank->slackUs(qpc.QuadPart - static_cast<Sint64>(ago));
	const auto period = _vblank->periodUs();
	if ((slack < 0) || (period <= 0))
		return -1;
	return ((nowNs - queuedNs) / 1000 > static_cast<Uint64>(slack) + static_cast<Uint64>(period))
	           ? 1
	           : 0;
#else
	return -1;
#endif
}

Uint64 SdlWindow::frameInterval(Uint64 nowNs)
{
	const auto interval = (_lastPresentNs != 0) ? nowNs - _lastPresentNs : 0;
	_lastPresentNs = nowNs;
	return interval;
}

void SdlWindow::setCursorImage(const std::shared_ptr<SDL_Surface>& image, SDL_Point hotspot)
{
	std::unique_lock lock(_cursorLock);
	_cursor.image = image;
	_cursor.hotspot = hotspot;
	_cursor.imageChanged = true;
	_cursor.changed = true;
	_cursor.deadlineNs = 0;
}

void SdlWindow::setCursorPosition(SDL_Point pos, bool visible, Uint64 deadlineNs)
{
	std::unique_lock lock(_cursorLock);
	if ((pos.x == _cursor.pos.x) && (pos.y == _cursor.pos.y) && (visible == _cursor.visible))
		return;
	_cursor.pos = pos;
	_cursor.visible = visible;
	/* The earliest of the changes not shown yet decides. */
	_cursor.deadlineNs =
	    _cursor.changed ? std::min(_cursor.deadlineNs, deadlineNs) : deadlineNs;
	_cursor.changed = true;
}

void SdlWindow::cursorPresent([[maybe_unused]] Uint64 nowNs, [[maybe_unused]] Uint64& nextNs)
{
#if defined(_WIN32)
	std::unique_lock lock(_cursorLock);
	if (!_presenter || !_cursor.changed)
		return;
	if (_cursor.deadlineNs > nowNs)
	{
		nextNs = std::min(nextNs, _cursor.deadlineNs);
		return;
	}
	if (!_presentPending)
		_presentCursorOnly = true;
	markPresentPending(nowNs);
#endif
}

void SdlWindow::setSdrWhite(float nits)
{
	_sdrWhite = nits;
}

bool SdlWindow::takeRedrawRequest()
{
#if defined(_WIN32)
	if (_presenter && _presenter->takeRedrawRequest())
	{
		/* It lost the notification and the cursor with its device. */
		{
			std::unique_lock lock(_cursorLock);
			_cursor.imageChanged = true;
		}
		std::unique_lock lock(_notificationLock);
		_notificationChanged = true;
		return true;
	}
#endif
	return false;
}

bool SdlWindow::setStatsLog(const char* path)
{
	s_statsLog = fopen(path, "a");
	if (!s_statsLog)
		return false;
	s_showStats = true;
	return true;
}

void SdlWindow::addStat(StatStage stage, Uint64 ns)
{
	if (!s_showStats)
		return;
	_frameStats.frame[stage] += ns;
	_frameStats.frameHas[stage] = true;
}

void SdlWindow::addAckStat(Uint64 ns)
{
	if (_frameUnshown)
		addStat(STAT_ACK, ns);
}

void SdlWindow::setFrameQueuedAt(Uint64 ns, Uint64 skipped)
{
	/* Only commitFrameStats() clears it, so a value from before the stats were
	 * turned on would count as the first frame's latency. */
	if (!s_showStats)
		return;
	/* The frame drawn before is still waiting for the swap chain. */
	if (_frameUnshown)
		skipped++;
	_frameUnshown = true;
	_frameStats.frameQueuedAt = ns;
	_frameStats.frameDropped += skipped;
}

void SdlWindow::countFramesIn(const std::vector<Uint64>& intervalsNs)
{
	if (!s_showStats)
		return;
	_frameStats.framesIn += intervalsNs.size();
	for (const auto ns : intervalsNs)
	{
		/* shortcut: a gap over 100 ms counts as idle, not jitter; below 10 fps
		 * nothing is measured. */
		if ((ns != 0) && (ns <= 100000000ull))
			_frameStats.arrivalMs.push_back(static_cast<float>(ns) / 1e6f);
	}
}

void SdlWindow::commitFrameStats(Uint64 intervalNs, int late)
{
	auto& fs = _frameStats;
	for (size_t x = 0; x < fs.stages.size(); x++)
	{
		if (!fs.frameHas[x])
			continue;
		auto& stage = fs.stages[x];
		stage.sum += fs.frame[x];
		stage.max = std::max(stage.max, fs.frame[x]);
		stage.count++;
	}
	if (fs.frameHas[STAT_TOTAL])
		fs.latencyMs.push_back(static_cast<float>(fs.frame[STAT_TOTAL]) / 1e6f);
	if (late >= 0)
	{
		fs.deadlineFrames++;
		if (late > 0)
			fs.lateFrames++;
	}

	auto& sample = fs.history[fs.historyNext];
	for (size_t x = 0; x < sample.ms.size(); x++)
		sample.ms[x] = static_cast<float>(fs.frame[x]) / 1e6f;
	sample.intervalMs = static_cast<float>(intervalNs) / 1e6f;
	sample.late = late > 0;
	sample.dropped = fs.frameDropped > 0;
	fs.droppedFrames += fs.frameDropped;
	fs.frameDropped = 0;
	_frameUnshown = false;
	fs.historyNext = (fs.historyNext + 1) % fs.history.size();
	fs.historyCount = std::min(fs.historyCount + 1, fs.history.size());
	fs.frame.fill(0);
	fs.frameHas.fill(false);
	fs.frameQueuedAt = 0;
}

void SdlWindow::setShowDamage(bool enable)
{
	s_showDamage = enable;
}

void SdlWindow::setShowStats(bool enable, float scale)
{
	s_showStats = enable;
	if (scale > 0.0f)
		s_statsScale = scale;
}

bool SdlWindow::showDamage()
{
	return s_showDamage;
}

bool SdlWindow::showStats()
{
	return s_showStats;
}

float SdlWindow::statsScale()
{
	return s_statsScale;
}

void SdlWindow::renderStats()
{
	(void)updateStats();
	if (_statsText.empty())
		return;

	const auto scale = statsScale();
	float sx = 1.0f;
	float sy = 1.0f;
	(void)SDL_GetRenderScale(_renderer, &sx, &sy);
	if (!SDL_SetRenderScale(_renderer, scale, scale))
		return;
	renderStatsText(_renderer);
	(void)SDL_SetRenderScale(_renderer, sx, sy);
}

SDL_FRect SdlWindow::statsBox() const
{
	size_t longest = 0;
	for (const auto& text : _statsText)
		longest = std::max(longest, text.size());
	const auto chars = static_cast<float>(longest);
	return { 2.0f, 2.0f, chars * static_cast<float>(SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE) + 8.0f,
		     static_cast<float>(_statsText.size()) * s_statsLineHeight + 6.0f };
}

#if defined(_WIN32)
/* A Material surface: colours 0xRRGGBB, sizes in multiples of the font
 * size. */
struct BoxStyle
{
	Uint32 surface;
	float alpha;
	Uint32 text;
	float radius;
	float padX;
	float padY;
};
/* A Material 3 snackbar (inverse surface, 4dp corners at 14sp). */
static constexpr BoxStyle s_snackbarStyle = { SdlWindow::notificationColor, 1.0f, 0xf4eff4, 0.3f, 1.15f, 1.0f };
/* A dark Material 3 card (surface container high, 12dp corners). */
static constexpr BoxStyle s_cardStyle = { 0x2b2930, 0.94f, 0xe6e1e5, 0.9f, 1.2f, 1.0f };

/* Lines of text for a rounded Material surface with a drop shadow, as
 * premultiplied BGRA32. The surface holds only the text; the presenter draws
 * the box and shadow under it from the SDL_D3D11_OVERLAY_* properties. The
 * box starts marginX/marginY from the top left, or further if the shadow
 * needs the room. Sizes are in points, times scale. GDI draws the text
 * because SDL only has its 8px debug font. colors tints parts of lines (ASCII
 * only, not after a tab). lineRects gets where each line's text goes, for the
 * caller to draw next to it; the box is as wide as the longest, or as what
 * minTextW returns for those rects. */
static SDL_Surface*
renderTextBox(const std::vector<std::string>& lines, const wchar_t* face, float fontSize,
              float scale, float marginX, float marginY, const BoxStyle& style,
              const std::vector<SdlTextColor>& colors = {},
              std::vector<SDL_Rect>* lineRects = nullptr,
              const std::function<int(const std::vector<SDL_Rect>&)>& minTextW = {})
{
	const auto em = fontSize * scale;
	const auto padX = static_cast<int>(std::lround(em * style.padX));
	const auto padY = static_cast<int>(std::lround(em * style.padY));
	const auto radius = std::round(em * style.radius);
	/* Elevation level 3: a shadow blurred over 8dp, 3dp down. */
	const auto blur = 8.0f * scale;
	const auto drop = 3.0f * scale;
	const auto shadowRoom = static_cast<int>(std::ceil(blur + drop));
	const auto left = std::max(static_cast<int>(std::lround(marginX * scale)), shadowRoom);
	const auto top = std::max(static_cast<int>(std::lround(marginY * scale)), shadowRoom);

	std::vector<std::wstring> wide;
	for (const auto& line : lines)
	{
		const auto len =
		    MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
		auto& w = wide.emplace_back(static_cast<size_t>(std::max(len, 0)), L'\0');
		(void)MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), w.data(),
		                          len);
	}

	auto dc = CreateCompatibleDC(nullptr);
	if (!dc)
		return nullptr;
	/* Grayscale antialiasing: ClearType's colour fringes need an opaque
	 * background to look right. */
	auto font = CreateFontW(-static_cast<int>(std::lround(em)), 0, 0, 0, FW_NORMAL, FALSE, FALSE,
	                        FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
	                        ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
	auto oldFont = SelectObject(dc, font);
	/* A tab lines up what follows it on all lines, like a table's second
	 * column, one em right of the longest text before a tab. */
	int tabX = 0;
	for (const auto& line : wide)
	{
		SIZE size = {};
		if (const auto tab = line.find(L'\t'); tab != std::wstring::npos)
		{
			(void)GetTextExtentPoint32W(dc, line.c_str(), static_cast<int>(tab), &size);
			tabX = std::max(tabX, static_cast<int>(size.cx + std::lround(em)));
		}
	}
	const auto split = [](const std::wstring& line)
	{
		const auto tab = line.find(L'\t');
		return (tab == std::wstring::npos) ? std::pair{ line, std::wstring() }
		                                   : std::pair{ line.substr(0, tab), line.substr(tab + 1) };
	};
	int textW = 0;
	int lineH = 0;
	std::vector<int> lineW;
	for (const auto& line : wide)
	{
		SIZE size = {};
		const auto tab = line.find(L'\t');
		const auto from = (tab == std::wstring::npos) ? 0 : tab + 1;
		(void)GetTextExtentPoint32W(dc, line.c_str() + from, static_cast<int>(line.size() - from),
		                            &size);
		if (tab != std::wstring::npos)
			size.cx += tabX;
		lineW.push_back(static_cast<int>(size.cx));
		textW = std::max(textW, static_cast<int>(size.cx));
		lineH = std::max(lineH, static_cast<int>(size.cy));
	}
	std::vector<SDL_Rect> rects;
	for (size_t x = 0; x < lineW.size(); x++)
		rects.push_back({ left + padX, top + padY + lineH * static_cast<int>(x), lineW[x], lineH });
	if (minTextW)
		textW = std::max(textW, minTextW(rects));
	if (lineRects)
		*lineRects = std::move(rects);
	const int textH = lineH * static_cast<int>(wide.size());
	const int boxW = textW + 2 * padX;
	const int boxH = textH + 2 * padY;
	const int w = left + boxW + shadowRoom;
	const int h = top + boxH + shadowRoom;

	struct Tint
	{
		int x0, x1, y0, y1;
		Uint32 rgb;
	};
	std::vector<Tint> tints;
	for (const auto& c : colors)
	{
		if ((c.line >= wide.size()) || (c.begin > c.end) || (c.end > wide[c.line].size()))
			continue;
		SIZE a = {};
		SIZE b = {};
		(void)GetTextExtentPoint32W(dc, wide[c.line].c_str(), static_cast<int>(c.begin), &a);
		(void)GetTextExtentPoint32W(dc, wide[c.line].c_str(), static_cast<int>(c.end), &b);
		const int y = top + padY + lineH * static_cast<int>(c.line);
		tints.push_back({ left + padX + static_cast<int>(a.cx),
		                  left + padX + static_cast<int>(b.cx), y, y + lineH, c.rgb });
	}

	BITMAPINFO info = {};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = w;
	info.bmiHeader.biHeight = -h; /* top down */
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;
	void* bits = nullptr;
	auto bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	SDL_Surface* surface = nullptr;
	if (bitmap && bits)
	{
		auto oldBitmap = SelectObject(dc, bitmap);
		/* White on the black DIB: any channel is the text's coverage. */
		(void)SetTextColor(dc, RGB(0xff, 0xff, 0xff));
		(void)SetBkMode(dc, TRANSPARENT);
		for (size_t x = 0; x < wide.size(); x++)
		{
			const auto y = top + padY + lineH * static_cast<int>(x);
			const auto [before, after] = split(wide[x]);
			(void)TextOutW(dc, left + padX, y, before.c_str(), static_cast<int>(before.size()));
			if (!after.empty())
				(void)TextOutW(dc, left + padX + tabX, y, after.c_str(),
				               static_cast<int>(after.size()));
		}
		(void)GdiFlush();

		surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_BGRA32);
		for (int y = 0; surface && (y < h); y++)
		{
			const auto src = static_cast<const Uint8*>(bits) + 4ll * w * y;
			auto dst = static_cast<Uint8*>(surface->pixels) + 1ll * surface->pitch * y;
			for (int x = 0; x < w; x++)
			{
				const Uint32 ink = src[4 * x + 1];
				Uint32 rgb = style.text;
				if (ink != 0)
					for (const auto& t : tints)
						if ((x >= t.x0) && (x < t.x1) && (y >= t.y0) && (y < t.y1))
							rgb = t.rgb;
				for (int c = 0; c < 3; c++)
					dst[4 * x + c] =
					    static_cast<Uint8>((ink * ((rgb >> (8 * c)) & 0xff) + 127) / 255);
				dst[4 * x + 3] = static_cast<Uint8>(ink);
			}
		}
		const auto props = surface ? SDL_GetSurfaceProperties(surface) : 0;
		if (props)
		{
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_BOX_X, static_cast<float>(left));
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_BOX_Y, static_cast<float>(top));
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_BOX_W, static_cast<float>(boxW));
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_BOX_H, static_cast<float>(boxH));
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_BOX_RADIUS, radius);
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_BOX_ALPHA, style.alpha);
			(void)SDL_SetNumberProperty(props, SDL_D3D11_OVERLAY_BOX_COLOR, style.surface);
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_SHADOW_ALPHA, 0.38f);
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_SHADOW_BLUR, blur);
			(void)SDL_SetFloatProperty(props, SDL_D3D11_OVERLAY_SHADOW_DROP, drop);
		}
		(void)SelectObject(dc, oldBitmap);
	}

	(void)SelectObject(dc, oldFont);
	if (bitmap)
		(void)DeleteObject(bitmap);
	if (font)
		(void)DeleteObject(font);
	(void)DeleteDC(dc);
	return surface;
}

/* One bar per frame in g, newest on the right, ms from 0 to rangeMs; longer
 * times stop at the top. value gives a bar's segments bottom up as
 * (ms, colour, alpha) through add, and a mark at the top through mark. A line
 * at each refresh period. */
template <typename Value>
static void drawGraph(SDL_Surface* surface, const SDL_Rect& g, const SdlWindow::FrameStats& fs,
                      int barW, float rangeMs, float periodMs, Value value)
{
	const auto put = [surface](int x, int y, Uint32 rgb, float a)
	{
		auto p = static_cast<Uint8*>(surface->pixels) + 1ll * surface->pitch * y + 4ll * x;
		for (int c = 0; c < 3; c++)
			p[c] = static_cast<Uint8>(std::lround(static_cast<float>((rgb >> (8 * c)) & 0xff) * a +
			                                      static_cast<float>(p[c]) * (1.0f - a)));
		p[3] = static_cast<Uint8>(std::lround(255.0f * a + static_cast<float>(p[3]) * (1.0f - a)));
	};
	/* Pixel rows from the bottom for a time, at most the graph's height. */
	const auto rows = [&g, rangeMs](float ms)
	{
		return std::clamp(static_cast<int>(std::lround(ms / rangeMs * static_cast<float>(g.h))),
		                  0, g.h);
	};

	const auto fit = static_cast<size_t>(g.w / barW);
	const auto count = std::min(fs.historyCount, fit);
	for (size_t i = 0; i < count; i++)
	{
		const auto& frame =
		    fs.history[(fs.historyNext + fs.history.size() - count + i) % fs.history.size()];
		const int x0 = g.x + g.w - static_cast<int>(count - i) * barW;
		/* A gap between bars once they are wide enough. */
		const int x1 = x0 + ((barW > 2) ? barW - 1 : barW);
		float sum = 0.0f;
		const auto add = [&](float ms, Uint32 rgb, float a)
		{
			const int from = rows(sum);
			sum += ms;
			for (int r = from; r < rows(sum); r++)
				for (int x = x0; x < x1; x++)
					put(x, g.y + g.h - 1 - r, rgb, a);
		};
		const auto mark = [&](Uint32 rgb)
		{
			for (int r = 0; r < std::max(g.h / 16, 1); r++)
				for (int x = x0; x < x1; x++)
					put(x, g.y + r, rgb, 1.0f);
		};
		value(frame, add, mark);
	}
	for (int k = 1; static_cast<float>(k) * periodMs < rangeMs * 0.99f; k++)
	{
		const int r = std::max(rows(static_cast<float>(k) * periodMs), 1);
		for (int x = g.x; x < g.x + g.w; x++)
			put(x, g.y + g.h - r, 0xffffff, 0.35f);
	}
}

/* Two graphs, one bar per frame: the stages stacked in their colours, in red
 * for a late frame, marked if frames were dropped before it, and below the
 * time since the frame before. Scaled to the
 * monitor's refresh period, so a steady frame rate looks the same at any
 * rate. A gap longer than the graph is idle and only a faint stub. */
static void drawStatsGraphs(SDL_Surface* surface, const SDL_Rect& area,
                            const SdlWindow::FrameStats& fs, int barW, int gap, float periodMs)
{
	const int stagesH = (area.h - gap) * 2 / 3;
	drawGraph(surface, { area.x, area.y, area.w, stagesH }, fs, barW, 2.0f * periodMs, periodMs,
	          [](const SdlWindow::FrameStats::Sample& frame, const auto& add, const auto& mark)
	          {
		          for (size_t st = 0; st < SdlWindow::STAT_TOTAL; st++)
			          add(frame.ms[st], frame.late ? s_lateColor : s_stageColors[st], 1.0f);
		          if (frame.dropped)
			          mark(s_droppedColor);
	          });
	const auto rangeMs = 3.0f * periodMs;
	drawGraph(surface, { area.x, area.y + stagesH + gap, area.w, area.h - stagesH - gap }, fs, barW,
	          rangeMs, periodMs,
	          [rangeMs](const SdlWindow::FrameStats::Sample& frame, const auto& add, const auto&)
	          {
		          const auto rgb = frame.late ? s_lateColor : 0x938f99;
		          if (frame.intervalMs > rangeMs)
			          add(rangeMs / 8.0f, rgb, 0.3f);
		          else
			          add(frame.intervalMs, rgb, 1.0f);
	          });
}
#endif

/* shortcut: only the Windows presenter draws notifications; the SDL renderer
 * path (RemoteApp, other platforms) would need its own drawing and a way to
 * present without a new frame. */
bool SdlWindow::setNotification([[maybe_unused]] const std::string& text,
                                [[maybe_unused]] float fontSize, [[maybe_unused]] bool bottom,
                                [[maybe_unused]] Uint32 color)
{
#if defined(_WIN32)
	if (!_presenter || ((text == _notificationText) && (color == _notificationColor)))
		return false;
	_notificationText = text;
	_notificationColor = color;
	SDL_Surface* surface = nullptr;
	if (!text.empty())
	{
		std::vector<std::string> lines;
		for (size_t at = 0; at <= text.size();)
		{
			const auto nl = std::min(text.find('\n', at), text.size());
			lines.push_back(text.substr(at, nl - at));
			at = nl + 1;
		}
		auto style = s_snackbarStyle;
		style.surface = color;
		surface = renderTextBox(lines, L"Segoe UI", fontSize, SDL_GetWindowDisplayScale(_window),
		                        0.0f, 16.0f, style);
	}

	std::unique_lock lock(_notificationLock);
	_notification.reset(surface);
	_notificationChanged = true;
	_notificationBottom = bottom;
	return true;
#else
	return false;
#endif
}

void SdlWindow::updatePresenterOverlay([[maybe_unused]] bool wait)
{
#if defined(_WIN32)
	auto job = overlayJob();
	if (!job)
		return;
	if (wait)
	{
		auto surface = job();
		(void)_presenter->setOverlay(surface);
		SDL_DestroySurface(surface);
		return;
	}
	if (!_overlayWorker)
		_overlayWorker = std::make_unique<SdlOverlayWorker>();
	_overlayWorker->post(std::move(job));
#endif
}

void SdlWindow::applyOverlay()
{
#if defined(_WIN32)
	if (!_overlayWorker)
		return;
	auto surface = _overlayWorker->take();
	if (surface && _statsOn)
		(void)_presenter->setOverlay(surface);
	SDL_DestroySurface(surface);
#endif
}

std::function<SDL_Surface*()> SdlWindow::overlayJob()
{
#if defined(_WIN32)
	if (_statsText.empty())
		return {};

	/* The presenter has no text drawing of its own, so the overlay is drawn
	 * into a surface and handed over as a texture. The stats scale is
	 * relative to its default of 2. */
	const auto fontSize = 6.5f * statsScale();
	const auto scale = SDL_GetWindowDisplayScale(_window);
	const auto em = fontSize * scale;
	auto lines = _statsText;
	auto colors = _statsColors;
	/* 60 Hz until the vblank thread has measured the monitor. */
	const auto periodUs = vblank() ? _vblank->periodUs() : -1;
	const auto periodMs = (periodUs > 0) ? static_cast<float>(periodUs) / 1000.0f : 1000.0f / 60.0f;
	const bool withGraphs = _statsText.size() > STAT_COUNT;
	if (withGraphs)
	{
		char legend[200] = { 0 };
		(void)SDL_snprintf(legend, sizeof(legend),
		                   "graphs per frame: stage times (0-%.0f ms), time since the frame before "
		                   "(0-%.0f ms, longer is idle)",
		                   2.0 * periodMs, 3.0 * periodMs);
		lines.emplace_back(legend);
		(void)SDL_snprintf(legend, sizeof(legend),
		                   "lines at %.0f Hz, late in red, marked if frames were dropped before it",
		                   1000.0 / periodMs);
		lines.emplace_back(legend);
		const auto red = lines.back().find("red");
		const auto marked = lines.back().find("marked");
		colors.push_back({ lines.size() - 1, red, red + 3, s_lateColor });
		colors.push_back({ lines.size() - 1, marked, marked + 6, s_droppedColor });
	}
	const auto statsLines = _statsText.size();
	int winW = 0;
	(void)SDL_GetWindowSizeInPixels(_window, &winW, nullptr);
	FrameStats history;
	history.history = _frameStats.history;
	history.historyNext = _frameStats.historyNext;
	history.historyCount = _frameStats.historyCount;

	return [lines = std::move(lines), colors = std::move(colors), history = std::move(history),
	        fontSize, scale, em, periodMs, withGraphs, statsLines, winW]() -> SDL_Surface*
	{
		/* Right of the stage table, the last lines of _statsText, which is also
		 * the graphs' legend. The card widens to fit all of the history, as far
		 * as the window allows. */
		const auto first = statsLines - STAT_COUNT - 1;
		const auto gap = static_cast<int>(std::lround(em / 2.0f));
		const auto barW = std::max(1, static_cast<int>(std::lround(em / 6.0f)));
		int tableRight = 0;
		int textRight = 0;
		std::function<int(const std::vector<SDL_Rect>&)> widen;
		if (withGraphs)
			widen = [&](const std::vector<SDL_Rect>& rects)
			{
				for (size_t x = 0; x < rects.size(); x++)
				{
					textRight = std::max(textRight, rects[x].x + rects[x].w);
					if ((x >= first) && (x < statsLines))
						tableRight = std::max(tableRight, rects[x].x + rects[x].w);
				}
				const auto left = rects.empty() ? 0 : rects.front().x;
				textRight = std::max(
				    textRight,
				    std::min(tableRight + 2 * gap + static_cast<int>(history.history.size()) * barW,
				             winW - left));
				return textRight - left;
			};
		std::vector<SDL_Rect> rects;
		auto surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>(
		    renderTextBox(lines, L"Consolas", fontSize, scale, 8.0f, 8.0f, s_cardStyle, colors,
		                  &rects, widen),
		    SDL_DestroySurface);
		if (!surface)
			return nullptr;
		if (withGraphs && (rects.size() == lines.size()))
		{
			const auto& top = rects[first];
			const SDL_Rect graphs = { tableRight + 2 * gap, top.y, textRight - tableRight - 2 * gap,
				                      top.h * static_cast<int>(STAT_COUNT + 1) };
			if (graphs.w > 0)
				drawStatsGraphs(surface.get(), graphs, history, barW, gap, periodMs);
		}
		return surface.release();
	};
#else
	return {};
#endif
}

void SdlWindow::syncStatsToggle()
{
	const bool on = showStats();
	if (on == _statsOn)
		return;
	_statsOn = on;

	/* Counted before the toggle, or not at all while off. */
	_statsWindowStart = 0;
	_statsFrames = 0;
	_statsBlits = 0;
	_statsBytes = 0;
	_statsUploads.fill({});
	_frameStats = {};
	_frameUnshown = false;
	_lastPresentNs = 0;
	/* Something to show until the first numbers, half a second of frames
	 * later; an idle desktop sends none. */
	_statsText.clear();
	_statsColors.clear();
	if (on)
		_statsText.emplace_back("stats: waiting for frames");
#if defined(_WIN32)
	if (_overlayWorker)
		SDL_DestroySurface(_overlayWorker->take());
	if (_presenter && on)
		updatePresenterOverlay(true);
	else if (_presenter)
		(void)_presenter->setOverlay(nullptr);
#endif
}

bool SdlWindow::updateStats()
{
	const auto now = SDL_GetTicksNS();
	if (_statsWindowStart == 0)
		_statsWindowStart = now;
	bool changed = false;

	/* Recompute at most twice a second: at frame rate the numbers flicker too
	 * fast to read, and the averaging is what makes them meaningful. */
	const auto elapsed = now - _statsWindowStart;
	if (elapsed >= 500000000ull)
	{
		const auto secs = static_cast<double>(elapsed) / 1000000000.0;
		const auto fps = static_cast<double>(_statsFrames) / secs;
		const auto mbps = static_cast<double>(_statsBytes) / secs / (1024.0 * 1024.0);
		const auto bpf = static_cast<double>(_statsBlits) /
		                 static_cast<double>(std::max<Uint64>(_statsFrames, 1));

		auto& fs = _frameStats;
		const auto in = static_cast<double>(std::exchange(fs.framesIn, 0)) / secs;
		int vsync = 0;
		if (_renderer)
			(void)SDL_GetRenderVSync(_renderer, &vsync);
		const char* name = _presenter ? "presenter" : SDL_GetRendererName(_renderer);
		if (_presenter)
			vsync = s_vsync ? 1 : 0;

		char buffer[160] = { 0 };
		_statsText.clear();
		_statsColors.clear();
		(void)SDL_snprintf(buffer, sizeof(buffer),
		                   "%5.1f fps (%5.1f in)  %7.2f MiB/s  %5.1f blits/frame  %dx%d  %s%s", fps,
		                   in, mbps, bpf, _gdiTextureW, _gdiTextureH, name ? name : "?",
		                   (vsync != 0) ? " vsync" : "");
		_statsText.emplace_back(buffer);
#if defined(_WIN32)
		if (_presenter)
			_statsText.push_back(std::string("swap chain ") + _presenter->colorSpaceName() +
			                     ", frames " + _presenter->compositionMode());
#endif

		/* Latency from the frame's arrival to its present, and how many frames
		 * missed the first vblank after they arrived, and how many were
		 * replaced by a newer one before they were shown. */
		const auto percentile = [](std::vector<float>& v, size_t p)
		{
			auto it = v.begin() + static_cast<std::ptrdiff_t>((v.size() - 1) * p / 100);
			std::nth_element(v.begin(), it, v.end());
			return static_cast<double>(*it);
		};
		std::string latency = "latency ms";
		auto& v = fs.latencyMs;
		if (!v.empty())
		{
			const auto pct = [&](size_t p) { return percentile(v, p); };
			double sum = 0.0;
			for (const auto ms : v)
				sum += static_cast<double>(ms);
			(void)SDL_snprintf(buffer, sizeof(buffer), "  avg %.2f  p50 %.2f  p95 %.2f  max %.2f",
			                   sum / static_cast<double>(v.size()), pct(50), pct(95), pct(100));
			latency += buffer;
		}
		else
			latency += "  -";
		if (fs.deadlineFrames > 0)
		{
			const auto begin = latency.size() + 4;
			(void)SDL_snprintf(buffer, sizeof(buffer), "    late %llu of %llu (%.1f%%)",
			                   static_cast<unsigned long long>(fs.lateFrames),
			                   static_cast<unsigned long long>(fs.deadlineFrames),
			                   100.0 * static_cast<double>(fs.lateFrames) /
			                       static_cast<double>(fs.deadlineFrames));
			latency += buffer;
			_statsColors.push_back({ _statsText.size(), begin, begin + 4, s_lateColor });
		}
		else
			latency += "    late: no vblank to check against";
		{
			const auto begin = latency.size() + 4;
			(void)SDL_snprintf(buffer, sizeof(buffer), "    dropped %llu",
			                   static_cast<unsigned long long>(fs.droppedFrames));
			latency += buffer;
			_statsColors.push_back({ _statsText.size(), begin, begin + 7, s_droppedColor });
		}
		_statsText.push_back(latency);
		v.clear();

		/* How evenly frames arrive: the median time between them, and how far
		 * apart the 10th and 90th percentile are. */
		auto& arrivals = fs.arrivalMs;
		std::string arrival = "arrival interval ms";
		if (!arrivals.empty())
		{
			const auto p10 = percentile(arrivals, 10);
			const auto p50 = percentile(arrivals, 50);
			const auto p90 = percentile(arrivals, 90);
			(void)SDL_snprintf(buffer, sizeof(buffer), "  median %.2f  spread p10-p90 %.2f", p50,
			                   p90 - p10);
			arrival += buffer;
		}
		else
			arrival += "  -";
		_statsText.push_back(arrival);
		arrivals.clear();
		fs.lateFrames = 0;
		fs.deadlineFrames = 0;
		fs.droppedFrames = 0;

		/* Per upload path, to compare them on the same content: run once with
		 * and once with -sdl-zero-copy. */
		static const std::array<const char*, 3> paths = { "cpu copy ", "zero copy", "vail     " };
		for (size_t x = 0; x < _statsUploads.size(); x++)
		{
			const auto& path = _statsUploads[x];
			if (path.count == 0)
				continue;
			const auto n = static_cast<double>(path.count);
			const auto mib = static_cast<double>(path.bytes) / (1024.0 * 1024.0);
			(void)SDL_snprintf(buffer, sizeof(buffer),
			                   "upload %s: busy %.3f ms/upload  %.3f ms/MiB  %.2f MiB/upload",
			                   paths[x], static_cast<double>(path.busyNS) / n / 1e6,
			                   static_cast<double>(path.busyNS) / 1e6 / mib, mib / n);
			_statsText.emplace_back(buffer);
		}
		_statsUploads.fill({});

		/* avg/max in ms per stage, one per line and last: the presenter
		 * draws the graphs next to it. */
		static const std::array<const char*, STAT_COUNT> names = {
			"wait", "lock", "upload", "render", "ack", "swapwait", "composite", "present", "total"
		};
		(void)SDL_snprintf(buffer, sizeof(buffer), "%-9s %7s %7s", "ms", "avg", "max");
		_statsText.emplace_back(buffer);
		for (size_t x = 0; x < fs.stages.size(); x++)
		{
			const auto& stage = fs.stages[x];
			_statsColors.push_back(
			    { _statsText.size(), 0, SDL_strlen(names[x]), s_stageColors[x] });
			const auto avg = (stage.count > 0) ? static_cast<double>(stage.sum) /
			                                         static_cast<double>(stage.count) / 1e6
			                                   : 0.0;
			(void)SDL_snprintf(buffer, sizeof(buffer), "%-9s %7.2f %7.2f", names[x], avg,
			                   static_cast<double>(stage.max) / 1e6);
			_statsText.emplace_back(buffer);
		}
		fs.stages.fill({});

		/* The overlay can't be copied out of, so the same numbers go to stderr
		 * or the stats log. */
		auto out = s_statsLog ? s_statsLog : stderr;
		for (const auto& text : _statsText)
			(void)fprintf(out, "[stats %u] %s\n", static_cast<unsigned>(monitorIndex()),
			              text.c_str());
		(void)fflush(out);

		_statsWindowStart = now;
		_statsFrames = 0;
		_statsBlits = 0;
		_statsBytes = 0;
		changed = true;
	}
	return changed;
}

void SdlWindow::renderStatsText(SDL_Renderer* renderer)
{
	/* Backing box, so the text stays legible over arbitrary desktop content.
	 * The caller has set the text scale; coordinates are in scaled units. */
	const auto box = statsBox();
	SDL_BlendMode blend = SDL_BLENDMODE_NONE;
	(void)SDL_GetRenderDrawBlendMode(renderer, &blend);

	if (SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND) &&
	    SDL_SetRenderDrawColor(renderer, 0x00, 0x00, 0x00, 0xc0))
		(void)SDL_RenderFillRect(renderer, &box);

	if (SDL_SetRenderDrawColor(renderer, 0xff, 0xff, 0xff, 0xff))
	{
		auto y = box.y + 4.0f;
		for (const auto& text : _statsText)
		{
			(void)SDL_RenderDebugText(renderer, box.x + 4.0f, y, text.c_str());
			y += s_statsLineHeight;
		}
	}

	(void)SDL_SetRenderDrawBlendMode(renderer, blend);
}

void SdlWindow::updateSurface(const SdlOverlay* overlay)
{
	/* Taken by move so the rects are dropped even if a step below bails out;
	 * otherwise a failed present would leave them to be drawn again next
	 * frame, which is exactly what this is meant to show is not happening. */
	const auto damage = std::move(_damageRects);
	_damageRects.clear();
	syncStatsToggle();

	if (_presenter)
	{
		presenterPresent(damage);
		return;
	}

	if (!_renderer)
		return;

	/* blit() creates the target before rendering into it, so normally there is
	 * nothing to do here. Only create it if it is missing entirely -- calling
	 * ensureRenderTarget() unconditionally would destroy and recreate it on a
	 * size change, discarding exactly the content we are about to present. */
	if (!_renderTarget)
	{
		ensureRenderTarget();
		if (!_renderTarget)
		{
			SDL_LogError(SDL_LOG_CATEGORY_RENDER, "updateSurface: no render target");
			return;
		}
	}

	const auto compositeStart = SDL_GetTicksNS();

	/* Copy accumulated render target to screen and present. Each step is
	 * logged on failure: these used to return silently, which looks exactly
	 * like a healthy draw path that never reaches the screen. */
	if (!SDL_SetRenderTarget(_renderer, nullptr))
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "updateSurface: SDL_SetRenderTarget: %s",
		             SDL_GetError());
		return;
	}
	if (!SDL_RenderTexture(_renderer, _renderTarget, nullptr, nullptr))
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "updateSurface: SDL_RenderTexture: %s",
		             SDL_GetError());
		return;
	}
	drawVideoOverlays();

	/* Tint what was updated this frame.
	 *
	 * Deliberately drawn here, onto the backbuffer, rather than into
	 * _renderTarget: the target accumulates dirty rects across frames, so a
	 * tint drawn there would never be painted over and the whole screen would
	 * slowly turn pink. On the backbuffer it lives for exactly this present,
	 * and the next frame starts again from a clean copy of the target.
	 *
	 * The target is created at the window's pixel size and stretched over the
	 * whole output above, so the blit coordinates carry over unchanged. */
	if (!damage.empty())
	{
		std::vector<SDL_FRect> rects;
		rects.reserve(damage.size());
		for (const auto& r : damage)
			rects.push_back({ static_cast<float>(r.x), static_cast<float>(r.y),
			                  static_cast<float>(r.w), static_cast<float>(r.h) });

		if (!SDL_SetRenderDrawColor(_renderer, 0xFF, 0x00, 0x80, 0xff) ||
		    !SDL_RenderRects(_renderer, rects.data(), static_cast<int>(rects.size())))
		{
			SDL_LogError(SDL_LOG_CATEGORY_RENDER, "updateSurface: damage overlay: %s",
			             SDL_GetError());
		}
	}

	/* Drawn onto the backbuffer for the same reason as the damage tint: the
	 * render target accumulates across frames, so an overlay there would smear. */
	if (showStats())
	{
		_statsFrames++;
		renderStats();
	}

	/* over the picture, never into it */
	if (overlay && overlay->drawn())
		drawOverlay(*overlay);
	Uint64 presentStart = 0;
	if (showStats())
	{
		(void)SDL_FlushRenderer(_renderer);
		presentStart = SDL_GetTicksNS();
		addStat(STAT_COMPOSITE, presentStart - compositeStart);
	}

	if (!SDL_RenderPresent(_renderer))
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "updateSurface: SDL_RenderPresent: %s",
		             SDL_GetError());
		return;
	}

	if (showStats())
	{
		const auto now = SDL_GetTicksNS();
		addStat(STAT_PRESENT, now - presentStart);
		if (_frameStats.frameQueuedAt != 0)
			addStat(STAT_TOTAL, now - _frameStats.frameQueuedAt);
		commitFrameStats(frameInterval(now), -1);
	}
}

void SdlWindow::drawVideoOverlays()
{
	for (const auto& entry : _videoOverlays)
	{
		const auto& o = entry.second;
		if (!o.visible || !o.texture || (o.dst.w <= 0) || (o.dst.h <= 0))
			continue;
		if (o.clip.empty())
		{
			std::ignore = SDL_RenderTexture(_renderer, o.texture, nullptr, &o.dst);
			continue;
		}
		/* each visible part, with the part of the texture it shows */
		const float sx = static_cast<float>(o.w) / o.dst.w;
		const float sy = static_cast<float>(o.h) / o.dst.h;
		for (const auto& c : o.clip)
		{
			SDL_FRect part{};
			if (!SDL_GetRectIntersectionFloat(&c, &o.dst, &part))
				continue;
			const SDL_FRect src{ (part.x - o.dst.x) * sx, (part.y - o.dst.y) * sy, part.w * sx,
				                 part.h * sy };
			std::ignore = SDL_RenderTexture(_renderer, o.texture, &src, &part);
		}
	}
}

bool SdlWindow::setVideoOverlay(Uint64 id, const void* pixels, int pitch, int w, int h,
                                const SDL_FRect& dst, const std::vector<SDL_FRect>& clip,
                                bool visible)
{
	if (!_renderer || (w <= 0) || (h <= 0))
		return false;
	auto& o = _videoOverlays[id];
	if (!o.texture || (o.w != w) || (o.h != h))
	{
		if (o.texture)
			SDL_DestroyTexture(o.texture);
		o.texture =
		    SDL_CreateTexture(_renderer, SDL_PIXELFORMAT_BGRA32, SDL_TEXTUREACCESS_STREAMING, w, h);
		if (!o.texture)
		{
			SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_CreateTexture: %s", SDL_GetError());
			_videoOverlays.erase(id);
			return false;
		}
		/* the video is opaque: its alpha is not for us to blend */
		std::ignore = SDL_SetTextureBlendMode(o.texture, SDL_BLENDMODE_NONE);
		o.w = w;
		o.h = h;
	}
	if (pixels && !SDL_UpdateTexture(o.texture, nullptr, pixels, pitch))
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "SDL_UpdateTexture: %s", SDL_GetError());
		return false;
	}
	o.dst = dst;
	o.clip = clip;
	o.visible = visible;
	return true;
}

void SdlWindow::pruneVideoOverlays(const std::function<bool(Uint64)>& keep)
{
	for (auto it = _videoOverlays.begin(); it != _videoOverlays.end();)
	{
		if (keep(it->first))
			++it;
		else
		{
			SDL_DestroyTexture(it->second.texture);
			it = _videoOverlays.erase(it);
		}
	}
}

const char* SdlWindow::rendererName() const
{
	return _renderer ? SDL_GetRendererName(_renderer) : nullptr;
}

void SdlWindow::drawOverlay(const SdlOverlay& overlay)
{
	if (!_overlayPainter)
		_overlayPainter = std::make_unique<SdlOverlayPainter>(_renderer);

	int w = 0;
	int h = 0;
	if (!SDL_GetCurrentRenderOutputSize(_renderer, &w, &h))
		return;
	_overlayPainter->draw(overlay, w, h, SDL_GetWindowDisplayScale(_window));
}

bool SdlWindow::paintResizeFrame(SDL_Surface* surface, SDL_Point off, bool contentChanged,
                                 const SDL_Rect& inset, bool fillRevealed, bool dashedBorder)
{
	if (!_renderer || !surface)
		return false;
	ensureRenderTarget();

	const int prevW = _gdiTextureW;
	const int prevH = _gdiTextureH;
	if (!ensureGdiTexture(surface))
		return false;
	/* A recreated texture is empty, so upload even when the content did not change. */
	const bool recreated = (_gdiTextureW != prevW) || (_gdiTextureH != prevH);
	if ((contentChanged || recreated) &&
	    !SDL_UpdateTexture(_gdiTexture, nullptr, surface->pixels, surface->pitch))
		return false;

	if (!SDL_SetRenderTarget(_renderer, _renderTarget))
		return false;

	int ww = 0;
	int wh = 0;
	if (!SDL_GetWindowSizeInPixels(_window, &ww, &wh))
		return false;
	/* The visible frame; the ring outside it (the resize band) stays fully transparent. */
	const SDL_FRect frame = { static_cast<float>(inset.x), static_cast<float>(inset.y),
		                      static_cast<float>(ww - inset.x - inset.w),
		                      static_cast<float>(wh - inset.y - inset.h) };

	/* Translucent fill in revealed area awaiting server frame. */
	constexpr Uint8 kFillAlpha = 0x80;
	std::ignore = SDL_SetRenderDrawBlendMode(_renderer, SDL_BLENDMODE_NONE);
	std::ignore = SDL_SetRenderDrawColor(_renderer, 0, 0, 0, 0);
	std::ignore = SDL_RenderClear(_renderer);
	if (fillRevealed)
	{
		std::ignore = SDL_SetRenderDrawColor(_renderer, 0x2B, 0x2B, 0x2B, kFillAlpha);
		std::ignore = SDL_RenderFillRect(_renderer, &frame);
	}
	SDL_FRect fdst = { static_cast<float>(off.x), static_cast<float>(off.y),
		               static_cast<float>(surface->w), static_cast<float>(surface->h) };
	/* Anchored frame clipped to visible bounds. */
	const SDL_Rect clip = { inset.x, inset.y, ww - inset.x - inset.w, wh - inset.y - inset.h };
	std::ignore = SDL_SetRenderClipRect(_renderer, &clip);
	std::ignore = SDL_RenderTexture(_renderer, _gdiTexture, nullptr, &fdst);
	std::ignore = SDL_SetRenderClipRect(_renderer, nullptr);

	/* Dashed border indicating pending resize target. */
	if (dashedBorder)
	{
		std::ignore = SDL_SetRenderDrawColor(_renderer, 0xC8, 0xC8, 0xC8, 0xFF);
		const float dash = 8.0F;
		const float gap = 5.0F;
		const float fx2 = frame.x + frame.w;
		const float fy2 = frame.y + frame.h;
		const float lo = frame.y + 0.5F;
		const float by = fy2 - 0.5F;
		const float lx = frame.x + 0.5F;
		const float rx = fx2 - 0.5F;
		const float step = dash + gap;
		const auto steps = [step](float len)
		{ return (len <= 0.0F) ? 0 : static_cast<int>(std::ceil(len / step)); };
		for (int i = 0; i < steps(fx2 - frame.x); i++)
		{
			const float x = frame.x + (static_cast<float>(i) * step);
			const float x2 = (x + dash < fx2) ? (x + dash) : rx;
			std::ignore = SDL_RenderLine(_renderer, x, lo, x2, lo);
			std::ignore = SDL_RenderLine(_renderer, x, by, x2, by);
		}
		for (int i = 0; i < steps(fy2 - frame.y); i++)
		{
			const float y = frame.y + (static_cast<float>(i) * step);
			const float y2 = (y + dash < fy2) ? (y + dash) : by;
			std::ignore = SDL_RenderLine(_renderer, lx, y, lx, y2);
			std::ignore = SDL_RenderLine(_renderer, rx, y, rx, y2);
		}
	}

	if (!SDL_SetRenderTarget(_renderer, nullptr))
		return false;
	std::ignore = SDL_RenderTexture(_renderer, _renderTarget, nullptr, nullptr);
	drawVideoOverlays();
	std::ignore = SDL_RenderPresent(_renderer);
	return true;
}

SdlWindow SdlWindow::create(SDL_DisplayID id, const std::string& title, Uint32 flags, Uint32 width,
                            Uint32 height, bool presenter)
{
	flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;

	SDL_Rect rect = { static_cast<int>(SDL_WINDOWPOS_CENTERED_DISPLAY(id)),
		              static_cast<int>(SDL_WINDOWPOS_CENTERED_DISPLAY(id)), static_cast<int>(width),
		              static_cast<int>(height) };

	if ((flags & SDL_WINDOW_FULLSCREEN) != 0)
	{
		std::ignore = SDL_GetDisplayBounds(id, &rect);
	}

	SdlWindow window{ id, title, rect, flags, false, presenter };

	if ((flags & SDL_WINDOW_FULLSCREEN) != 0)
	{
		window.setOffsetX(rect.x);
		window.setOffsetY(rect.y);
	}

	return window;
}

SdlWindow SdlWindow::create(SDL_DisplayID id, const std::string& title, Uint32 flags,
                            const SDL_Rect& rect)
{
	return SdlWindow{ id, title, rect, flags, true };
}

/* Popup constructor: positioned relative to the parent origin. */
SdlWindow::SdlWindow(SDL_Window* parent, const SDL_Rect& rect, bool transparent, bool tooltip)
    : _initialW(rect.w), _initialH(rect.h)
{
	auto props = SDL_CreateProperties();
	SDL_SetPointerProperty(props, SDL_PROP_WINDOW_CREATE_PARENT_POINTER, parent);
	SDL_SetBooleanProperty(props,
	                       tooltip ? SDL_PROP_WINDOW_CREATE_TOOLTIP_BOOLEAN
	                               : SDL_PROP_WINDOW_CREATE_MENU_BOOLEAN,
	                       true);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, false);
#if defined(SDL_PROP_WINDOW_CREATE_CONSTRAIN_POPUP_BOOLEAN)
	/* The server places RemoteApp popups; a moved one would map clicks to other points. */
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_CONSTRAIN_POPUP_BOOLEAN, false);
#endif
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, true);
	/* Transparent so menus' genuine per-pixel alpha (corners/shadow) isn't rendered black. */
	if (transparent)
		SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_TRANSPARENT_BOOLEAN, true);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, rect.x);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, rect.y);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, rect.w);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, rect.h);
	/* Hidden until first paint, like the app constructor. */
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);

	auto isHighDpi = true;
	if (parent)
	{
		auto flags = SDL_GetWindowFlags(parent);
		if ((flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) != 0)
			isHighDpi = true;
	}

	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, isHighDpi);

	_window = SDL_CreateWindowWithProperties(props);
	SDL_DestroyProperties(props);
	if (_window)
	{
		std::ignore = SDL_SyncWindow(_window);
		_renderer = SDL_CreateRenderer(_window, nullptr);
		_displayID = SDL_GetDisplayForWindow(_window);
	}
}

SdlWindow SdlWindow::createPopup(SDL_Window* parent, const SDL_Rect& rect, bool transparent,
                                 bool tooltip)
{
	return SdlWindow{ parent, rect, transparent, tooltip };
}

static SDL_Window* createDummy(SDL_DisplayID id)
{
	const auto x = SDL_WINDOWPOS_CENTERED_DISPLAY(id);
	const auto y = SDL_WINDOWPOS_CENTERED_DISPLAY(id);
	const int w = 64;
	const int h = 64;

	auto props = SDL_CreateProperties();
	std::stringstream ss;
	ss << "SdlWindow::query(" << id << ")";
	SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, ss.str().c_str());
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, x);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, y);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);

	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, false);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, true);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, false);

	auto window = SDL_CreateWindowWithProperties(props);
	SDL_DestroyProperties(props);

	/* Workaround: we need to properly position the window on the correct monitor
	 * before going fullscreen. Otherwise we will get the primary monitor details.
	 */
	if (window)
	{
		SDL_Rect rect = {};
		std::ignore = SDL_GetDisplayBounds(id, &rect);
		std::ignore = SDL_SetWindowPosition(window, rect.x, rect.y);
		std::ignore = SDL_SetWindowFullscreen(window, true);
	}
	return window;
}

rdpMonitor SdlWindow::query(SDL_DisplayID id, bool forceAsPrimary)
{
	if (sdl::utils::isWaylandDriver() || sdl::utils::isX11Driver() || sdl::utils::isWindowsDriver())
		return queryDisplay(id, forceAsPrimary);

	std::unique_ptr<SDL_Window, void (*)(SDL_Window*)> window(createDummy(id), SDL_DestroyWindow);
	if (!window)
		return {};

	std::unique_ptr<SDL_Renderer, void (*)(SDL_Renderer*)> renderer(
	    SDL_CreateRenderer(window.get(), nullptr), SDL_DestroyRenderer);

	if (!SDL_SyncWindow(window.get()))
		return {};

	SDL_Event event{};
	while (SDL_PollEvent(&event))
		;

	return query(window.get(), id, forceAsPrimary);
}

SDL_Rect SdlWindow::rect(SDL_DisplayID id, bool forceAsPrimary)
{
	std::unique_ptr<SDL_Window, void (*)(SDL_Window*)> window(createDummy(id), SDL_DestroyWindow);
	if (!window)
		return {};

	std::unique_ptr<SDL_Renderer, void (*)(SDL_Renderer*)> renderer(
	    SDL_CreateRenderer(window.get(), nullptr), SDL_DestroyRenderer);

	if (!SDL_SyncWindow(window.get()))
		return {};

	SDL_Event event{};
	while (SDL_PollEvent(&event))
		;

	return rect(window.get(), forceAsPrimary);
}

bool SdlWindow::tryFallback(bool isFullscreen)
{
	/* If we define a custom env variable to use the wlroots hack
	 * then enable/disable according to this setting only.
	 */
	const auto wlroots_hack = SDL_getenv("FREERDP_WLROOTS_HACK");
	if (wlroots_hack != nullptr)
	{
		const auto enabled = strcmp(wlroots_hack, "0") != 0;
		if (strcmp(wlroots_hack, "force") == 0)
			isFullscreen = true;
		return enabled && isFullscreen;
	}

	const auto platform = SDL_GetPlatform();
	if ((platform == nullptr) || (strcmp(platform, "Linux") != 0))
		return false;

	const auto driver = SDL_GetCurrentVideoDriver();
	if ((driver == nullptr) || (strcmp(driver, "wayland") != 0))
		return false;

	/* These compositors report hidden/unmapped windows as 64x64, not the display size. */
	if (sdl::utils::isTilingCompositor())
		return isFullscreen;

	return false;
}

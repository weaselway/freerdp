/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client
 *
 * Copyright 2022 Armin Novak <armin.novak@thincast.com>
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

#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <vector>
#include <set>
#include <mutex>
#include <queue>
#include <thread>
#include <atomic>

#include <freerdp/freerdp.h>
#include <freerdp/client/window_info_service.h>
#include <freerdp/client/gfxredir.h>
#include <freerdp/client/wwdisplay.h>

#include <SDL3/SDL.h>

#include <sdl_common_utils.hpp>

#include "sdl_input_mapping.hpp"
#include "sdl_window.hpp"
#include "sdl_disp.hpp"
#include "sdl_clip.hpp"
#include "sdl_input.hpp"
#include "sdl_pen.hpp"
#include "sdl_rail.hpp"
#include "sdl_overlay.hpp"
#include "sdl_wheel.hpp"

#include "dialogs/sdl_connection_dialog_wrapper.hpp"

class SdlContext
{
  public:
	enum CursorType
	{
		CURSOR_NULL,
		CURSOR_DEFAULT,
		CURSOR_IMAGE
	};

	explicit SdlContext(rdpContext* context);
	SdlContext(const SdlContext& other) = delete;
	~SdlContext();
	SdlContext(SdlContext&& other) = delete;

	SdlContext& operator=(const SdlContext& other) = delete;
	SdlContext& operator=(SdlContext&& other) = delete;

	[[nodiscard]] bool redraw(bool suppress = false) const;

	void setConnected(bool val);
	[[nodiscard]] bool isConnected() const;
	[[nodiscard]] bool abortConnect() const;
	void cleanup();

	[[nodiscard]] bool resizeable() const;
	[[nodiscard]] bool toggleResizeable();
	[[nodiscard]] bool setResizeable(bool enable);

	[[nodiscard]] bool fullscreen() const;
	[[nodiscard]] bool toggleFullscreen();
	[[nodiscard]] bool setFullscreen(bool enter, bool forceOriginalDisplay = false);

	[[nodiscard]] bool setMinimized();

	/** The stats and info overlay, SDL's thread */
	[[nodiscard]] bool toggleOverlay();
	[[nodiscard]] bool showOverlay(bool on);
	[[nodiscard]] bool updateOverlay();

	[[nodiscard]] bool grabMouse() const;
	[[nodiscard]] bool toggleGrabMouse();
	[[nodiscard]] bool setGrabMouse(bool enter);

	[[nodiscard]] bool grabKeyboard() const;
	[[nodiscard]] bool toggleGrabKeyboard();
	[[nodiscard]] bool setGrabKeyboard(bool enter);

	/* Show text in every window, hidden after hideAfterMs if that is not 0 and
	 * nothing else was shown since. hideNotification() is for the
	 * SDL_EVENT_USER_HIDE_NOTIFICATION that timer sends; once, it shows the help
	 * hotkey in place of the first notification it hides. color is the
	 * background, 0xRRGGBB. */
	void notify(const std::string& text, Uint32 hideAfterMs,
	            Uint32 color = SdlWindow::notificationColor);
	void hideNotification(Uint32 serial);
	/* For SDL_EVENT_USER_UPLOAD_PATH: say how frames reach the windows when
	 * that changes (a SdlD3D11Presenter::UploadPath). */
	void notifyUploadPath(int path);
	/* Text shown smaller at the bottom while no notification is; empty for none. */
	void setHint(const std::string& text);
	/* Show each window's monitor number in it for a few seconds. */
	void identifyMonitors();

	[[nodiscard]] rdpContext* context() const;
	[[nodiscard]] rdpClientContext* common() const;

	[[nodiscard]] bool setCursor(CursorType type);
	[[nodiscard]] bool setCursor(const rdpPointer* cursor);
	[[nodiscard]] rdpPointer* cursor() const;
	[[nodiscard]] bool restoreCursor();
	/* The window the cursor belongs to: under the mouse, else the last one the pen was in. */
	[[nodiscard]] SDL_Window* cursorWindow() const;

	void setMonitorIds(const std::vector<SDL_DisplayID>& ids);
	[[nodiscard]] const std::vector<SDL_DisplayID>& monitorIds() const;
	[[nodiscard]] int64_t monitorId(uint32_t index) const;

	/* Queue dirty rects for the SDL thread. At most one SDL_EVENT_USER_UPDATE
	 * is pending at a time: popAll() takes everything queued since, so a slow
	 * SDL thread draws one merged frame instead of falling further behind. */
	[[nodiscard]] bool pushUpdate(std::vector<SDL_Rect>&& rects);
	[[nodiscard]] std::vector<SDL_Rect> popAll();

	/* /sdl-presenter: with windows drawn by SdlD3D11Presenter, uploads and
	 * presents happen on a thread of their own, so a present waiting for the
	 * display neither holds up input nor the upload of the next frame. The
	 * SDL thread only asks for redraws. The thread must not run while
	 * _windows changes; RenderPause stops it for a scope. */
	[[nodiscard]] bool usesRenderThread() const;
	[[nodiscard]] bool desktopPresenter() const;
	void requestRedraw();
	void startRenderThread();
	void stopRenderThread();
	class RenderPause
	{
	  public:
		explicit RenderPause(SdlContext* sdl, bool restart = true) : _sdl(sdl), _restart(restart)
		{
			_sdl->stopRenderThread();
		}
		~RenderPause()
		{
			if (_restart)
				_sdl->startRenderThread();
		}
		RenderPause(const RenderPause& other) = delete;
		RenderPause& operator=(const RenderPause& other) = delete;

	  private:
		SdlContext* _sdl;
		bool _restart;
	};

	/* /stop-after-seconds: true once the process has run that long. */
	[[nodiscard]] bool stopTimeReached() const;

	void setHasCursor(bool val);
	[[nodiscard]] std::optional<bool> allowScreenSaver() const;
	[[nodiscard]] bool hasCursor() const;

	void setMetadata();

	/* /sdl-touchpad-gestures: forward 3+ finger touchpad gestures as
	 * touch contacts (Windows only). Off by default: only a server that
	 * turns such contacts back into gestures (weaselway's mutter) wants
	 * them. */
	[[nodiscard]] bool touchpadGestures() const;
	/* /sdl-touchpad-raw: forward every contact, and the server moves its
	 * pointer, taps and scrolls with them too. Implies touchpadGestures(). */
	[[nodiscard]] bool touchpadRaw() const;

	/* /sdl-windows:<n>: the desktop is n monitors side by side, each in a
	 * window of its own. 0 or 1 is the usual single window. */
	[[nodiscard]] size_t virtualMonitors() const;

	/* Hotkeys: one more window right of the newest (on its display), or close the given one but
	 * never the last. Both switch to the /sdl-windows layout. */
	[[nodiscard]] bool addVirtualMonitor();
	[[nodiscard]] bool removeVirtualMonitor(SDL_WindowID id);

	[[nodiscard]] int start();
	[[nodiscard]] int join();
	[[nodiscard]] bool shallAbort(bool ignoreDialogs = false);

	[[nodiscard]] bool createWindows();

	/** main thread: recomputes what rdpContext::windowInfoService tells about the session
	 *  window after it was created, resized or rescaled, and tells the subscriber */
	void updateWindowInfo();
	/** any thread: a RemoteApp window (`remoteId`) was created, moved, resized or deleted; its
	 *  window info is refreshed on the main thread (flushWindowInfo) */
	void railWindowInfoChanged(uint64_t remoteId);
	/** main thread: refreshes the RemoteApp windows' info railWindowInfoChanged() queued */
	void flushWindowInfo();

	/** main thread: draws the mapped renderers (rdpContext::bitmapRenderService) where the
	 *  Geometry Tracking channel puts them */
	[[nodiscard]] bool presentRenderers();
	[[nodiscard]] bool hasRenderers();

	/* rdpContext::bitmapRenderService's renderers (sdl_render_service.cpp), any thread */
	[[nodiscard]] Uint64 rendererAdd(UINT64 mappingId, IWTSBitmapRendererCallback* callback);
	[[nodiscard]] bool rendererFrame(Uint64 id, const BYTE* data, UINT32 width, UINT32 height,
	                                 LONG stride);
	void rendererRemove(Uint64 id);

	[[nodiscard]] bool updateWindowList();
	[[nodiscard]] bool updateWindow(SDL_WindowID id);

	[[nodiscard]] bool drawToWindows(const std::vector<SDL_Rect>& rects = {});
	[[nodiscard]] bool drawToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects = {});
	/* The part of drawToWindow() that reads the source surface, under
	 * _critical. Presenting (which may block on vsync) is left to the caller,
	 * to do without the lock. */
	[[nodiscard]] bool uploadToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects);

	/* gfxredir presents straight out of the server's shared memory: the
	 * texture upload reads the mapped pool, with no copy into the gdi primary
	 * buffer on the way. queuePresent() runs on the channel thread and only
	 * publishes the buffer; completePresent() runs on the SDL thread once the
	 * upload is done and releases the buffers of presents that have been
	 * superseded by a drawn one back to the server. The newest drawn present
	 * is kept: a redraw that isn't driven by a present (expose, scale change)
	 * uploads from its buffer again, so the server must not reuse it yet. */
	[[nodiscard]] bool gfxRedirQueuePresent(GfxRedirClientContext* redir,
	                                        const GFXREDIR_PRESENT_BUFFER_PDU* present);
	void gfxRedirCompletePresent();
	void gfxRedirReset();
	/* The server destroyed a buffer or closed a pool: forget the surfaces
	 * wrapping its memory, and the windows showing them. */
	void gfxRedirDropBuffer(UINT64 bufferId);
	void gfxRedirDropPool(UINT64 poolId);

	/* VAIL (WEASELWAY.md): two GPU textures per window, shared with the WSL
	 * VM, which the compositor draws into instead of gfxredir's shared
	 * memory; on Windows with the presenter. vailOpen() runs when
	 * Weaselway::Display opens and tells the server whether VAIL works; the
	 * target and present callbacks run on its thread. A VAIL present takes
	 * the place of a gfxredir one for its window, and is acked like one, once
	 * the window no longer reads the other texture. */
	void vailOpen(WwDisplayClientContext* ww);
	void vailClose();
	void vailTarget(UINT16 monitor, UINT32 generation, UINT32 width, UINT32 height, UINT32 format,
	                UINT32 luidLow, INT32 luidHigh);
	void vailPresent(UINT16 monitor, UINT64 presentId, UINT64 bufferId, const SDL_Rect& rect,
	                 UINT32 colorspace, UINT32 eotf);

	/* /sdl-draw-cursor (WEASELWAY.md): the presenters draw the guest's cursor
	 * where Weaselway::Display's CURSOR_POSITION puts it, instead of Windows
	 * showing it at the mouse. cursorOpen() asks the server when the channel
	 * connects; drawing starts with its answer (SDL_EVENT_USER_CURSOR_MODE,
	 * setDrawCursor()) and ends when the channel goes. */
	void cursorOpen(WwDisplayClientContext* ww);
	[[nodiscard]] bool setDrawCursor(bool on);
	[[nodiscard]] bool drawsCursor() const;
	/* SDL thread: the image (BGRA32 with premultiplied alpha, nullptr hides
	 * it) and its hotspot; whether the mouse is over one of the windows. */
	void setDrawnCursorImage(const std::shared_ptr<SDL_Surface>& image, SDL_Point hotspot);
	void setCursorInside(bool inside);
	[[nodiscard]] bool minimizeAllWindows();
	[[nodiscard]] int exitCode() const;
	[[nodiscard]] SDL_PixelFormat pixelFormat() const;

	[[nodiscard]] const SdlWindow* getWindowForId(SDL_WindowID id) const;
	[[nodiscard]] SdlWindow* getWindowForId(SDL_WindowID id);
	[[nodiscard]] bool allWindowsHidden() const;
	[[nodiscard]] SdlWindow* getFirstWindow();
	[[nodiscard]] std::map<SDL_WindowID, SdlWindow>& windows();

	/** Shows message in the title of the first session window, or restores that title when
	 * message is empty.  Can be called from any thread, the title changes on the main thread.
	 */
	[[nodiscard]] bool setNotification(const std::string& message);

	[[nodiscard]] bool addDisplayWindow(SDL_DisplayID id);
	[[nodiscard]] bool removeDisplayWindow(SDL_DisplayID id);
	[[nodiscard]] bool detectDisplays();
	[[nodiscard]] rdpMonitor getDisplay(SDL_DisplayID id) const;
	[[nodiscard]] std::vector<SDL_DisplayID> getDisplayIds() const;
	void applyMonitorScaleOverride(rdpMonitor& monitor) const;

	[[nodiscard]] sdlDispContext& getDisplayChannelContext();
	[[nodiscard]] sdlInput& getInputChannelContext();
	[[nodiscard]] sdlClip& getClipboardChannelContext();
	[[nodiscard]] SdlRail& getRailChannelContext();

	[[nodiscard]] SdlConnectionDialogWrapper& getDialog();

	[[nodiscard]] wLog* getWLog();

	[[nodiscard]] bool moveMouseTo(const SDL_FPoint& pos);

	/* Map a position relative to window id, in points, to mouse input coordinates, the same way
	 * for desktop and RemoteApp windows; see sdl_window_to_input. During capture the window
	 * under the position is used, while the event keeps its window ID for input focus and
	 * capture ownership. delta, if given, is a relative motion, mapped with window id's scale.
	 * Returns false if id is not a session window. */
	[[nodiscard]] bool screenToRdp(SDL_WindowID id, const SDL_FPoint& pos, SDL_FPoint& rpos,
	                               SDL_FPoint* delta = nullptr);

	/* Mouse input origin: top left of the bounding box of the monitor layout sent to the server. */
	[[nodiscard]] SDL_Point inputOrigin() const;
	/* The session's windows for pointer mapping: desktop and RemoteApp windows alike. source is
	 * set to the index of window id, or left empty if id is not a session window. Hidden windows
	 * other than id are left out. */
	[[nodiscard]] std::vector<SdlInputWindow> inputWindows(SDL_WindowID id, const SDL_Point& origin,
	                                                       std::optional<size_t>& source);
	/* Local bounds and pixel density of an SDL window, for pointer mapping. */
	[[nodiscard]] static SdlInputWindow inputWindowGeometry(SDL_Window* window,
	                                                        SDL_Renderer* renderer);

	[[nodiscard]] SDL_FPoint pixelToScreen(SDL_WindowID id, const SDL_FPoint& pos);
	[[nodiscard]] SDL_FRect pixelToScreen(SDL_WindowID id, const SDL_FRect& pos,
	                                      bool round = false);

	[[nodiscard]] bool handleEvent(const SDL_Event& ev);

	[[nodiscard]] COMMAND_LINE_ARGUMENT_A* args();
	[[nodiscard]] size_t argsCount() const;

	[[nodiscard]] static int argumentHandler(const COMMAND_LINE_ARGUMENT_A* arg, void* custom);

	[[nodiscard]] CriticalSection& lock();

	[[nodiscard]] std::vector<rdpPointer*>& pointers();
	[[nodiscard]] bool contains(const rdpPointer* ptr) const;

	[[nodiscard]] bool credentialsRead() const;
	void setCredentialsRead();

	/* the wheel rotation not yet sent, one axis each */
	[[nodiscard]] SdlWheelAxis& wheelAxis(bool horizontal);

  private:
	/** The window that shows the overlay, nullptr for none (RemoteApp) */
	[[nodiscard]] SdlWindow* overlayWindow();
	[[nodiscard]] bool resizeToScale(SdlWindow* window);
	[[nodiscard]] bool useLocalScale() const;

	[[nodiscard]] static BOOL preConnect(freerdp* instance);
	[[nodiscard]] static BOOL postConnect(freerdp* instance);
	static void postDisconnect(freerdp* instance);
	static void postFinalDisconnect(freerdp* instance);
	[[nodiscard]] static BOOL getAccessToken(freerdp* instance, AccessTokenType tokenType,
	                                         char** token, size_t count, ...);
	[[nodiscard]] static BOOL desktopResize(rdpContext* context);
	[[nodiscard]] static BOOL playSound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound);
	[[nodiscard]] static BOOL beginPaint(rdpContext* context);
	[[nodiscard]] static BOOL endPaint(rdpContext* context);
	[[nodiscard]] static DWORD WINAPI rdpThreadRun(SdlContext* sdl);

	[[nodiscard]] SDL_FPoint applyLocalScaling(const SDL_FPoint& val) const;

	[[nodiscard]] bool handleEvent(const SDL_WindowEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_DisplayEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseButtonEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseMotionEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseWheelEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_TouchFingerEvent& ev);
	[[nodiscard]] bool handlePenEvent(const SDL_Event& ev);

	void addOrUpdateDisplay(SDL_DisplayID id);
	void deleteDisplay(SDL_DisplayID id);

	[[nodiscard]] bool createPrimary();
	[[nodiscard]] std::string windowTitle() const;
	[[nodiscard]] bool waitForWindowsCreated();

	void sdl_client_cleanup(int exit_code, const std::string& error_msg);
	[[nodiscard]] int sdl_client_thread_connect(std::string& error_msg);
	[[nodiscard]] int sdl_client_thread_run(std::string& error_msg);

	[[nodiscard]] int error_info_to_error(DWORD* pcode, char** msg, size_t* len) const;

	void updateDisplayOffsets();
	void updateMonitorDataFromOffsets();

	rdpContext* _context = nullptr;
	wLog* _log = nullptr;

	std::atomic<bool> _connected = false;
	bool _cursor_visible = true;
	std::unique_ptr<rdpPointer, void (*)(rdpPointer*)> _cursor;
	CursorType _cursorType = CURSOR_NULL;
	std::vector<SDL_DisplayID> _monitorIds;
	std::mutex _queue_mux;
	std::queue<std::vector<SDL_Rect>> _queue;
	bool _updatePending = false; /* guarded by _queue_mux */
	Uint64 _stopAfterNS = 0;     /* SDL_GetTicksNS() deadline, 0 = none */

	void renderThreadMain();
	std::thread _renderThread;
	void* _renderWake = nullptr;              /* Win32 event: work queued, or stop */
	std::atomic<bool> _renderActive{ false }; /* read by the channel threads */
	std::atomic<bool> _renderStop{ false };
	std::atomic<bool> _renderRedraw{ false };
	/* SDL */
	bool _fullscreen = false;
	bool _resizeable = false;
	bool _grabMouse = false;
	bool _grabKeyboard = false;
	Uint32 _notificationSerial = 0;
	bool _notifying = false;
	int _uploadPath = -1; /* last one notifyUploadPath() showed */
	bool _helpHinted = false; /* the help hotkey followed the first notification */
	std::string _hint;
	/* After setting notifications: redraw if changed, hide them later. */
	void notified(bool changed, Uint32 hideAfterMs);

	/* RemoteApp pointer state */
	struct
	{
		SDL_WindowID window = 0;
		SDL_FPoint local = {};
		SDL_FPoint server = {};
		uint32_t epoch = 0;
	} _lastMotion; /* last motion forwarded to the server */
	struct
	{
		SDL_WindowID window = 0;
		Uint64 time = 0;
	} _lastRelease;
	int _exitCode = -1;
	std::atomic<bool> _rdpThreadRunning = false;
	SDL_PixelFormat _sdlPixelFormat = SDL_PIXELFORMAT_UNKNOWN;

	CriticalSection _critical;

	using SDLSurfacePtr = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;

	SDLSurfacePtr _primary;

	/* Zero-copy views of the gfxredir shared memory buffers, one per bufferId.
	 * The server alternates between buffers so it can prepare a frame while we
	 * are still reading the previous one, so these are cached rather than
	 * rebuilt per present. Guarded by _critical along with the ack queue. */
	struct GfxRedirBuffer
	{
		SDLSurfacePtr surface{ nullptr, SDL_DestroySurface };
		const void* data = nullptr;
		int width = 0;
		int height = 0;
		int stride = 0;
		SDL_PixelFormat format = SDL_PIXELFORMAT_UNKNOWN;
		UINT64 poolSerial = 0;
		UINT64 poolId = 0;
	};

	/* Present published by the channel thread, awaiting upload by the SDL
	 * thread; acked once drawn. More than one can be outstanding. */
	struct GfxRedirPending
	{
		UINT64 windowId = 0;
		UINT64 presentId = 0;
		UINT64 queuedAt = 0;
		Uint64 queuedAtNS = 0; /* SDL_GetTicksNS(), for the stats overlay */
		bool vail = false;     /* acked on Weaselway::Display */
		UINT32 status = 0;     /* the VAIL ack's */
	};

	/* What the server shows in one window (gfxredir windowId = the window's
	 * monitorIndex()). */
	struct GfxRedirTarget
	{
		UINT64 bufferId = 0;         /* buffer of the newest present */
		std::vector<SDL_Rect> dirty; /* presented since the last upload */
		std::vector<GfxRedirPending> pending;
		/* Newest present whose pixels have been uploaded; everything older is
		 * superseded and can be acked. 0 = nothing drawn yet. */
		UINT64 drawnPresentId = 0;
		Uint64 lastQueuedAtNS = 0; /* SDL_GetTicksNS() of the newest present */
		/* While the stats are on: time between presents, 0 for the first,
		 * handed to the window at its next upload. */
		std::vector<Uint64> arrivalsNS;
		/* The newest present came over VAIL, from this buffer. */
		bool vail = false;
		UINT64 vailBufferId = 0;
		UINT32 vailColorspace = 0; /* its colour tag */
		UINT32 vailEotf = 0;
	};

	/* A VAIL texture's NT handle, kept open while the guest may use it. */
	struct VailBuffer
	{
		void* handle = nullptr;
		UINT16 monitor = 0;
		int width = 0;
		int height = 0;
	};

	std::map<UINT64, GfxRedirBuffer> _gfxRedirBuffers;
	std::map<UINT64, GfxRedirTarget> _gfxRedirTargets; /* by windowId */

	GfxRedirClientContext* _gfxRedir = nullptr;

	/* Guarded by _critical, like the gfxredir state. */
	WwDisplayClientContext* _vail = nullptr; /* while VAIL is on */
	std::map<UINT64, VailBuffer> _vailBuffers;  /* by bufferId */
	/* VAIL_TARGETs whose window has not made the textures yet. */
	struct VailRequest
	{
		UINT16 monitor = 0;
		UINT32 generation = 0;
		int width = 0;
		int height = 0;
		UINT32 format = 0; /* DRM fourcc */
		UINT32 luidLow = 0;
		INT32 luidHigh = 0;
	};
	std::vector<VailRequest> _vailRequests;
	/* Retired buffers whose window's presenter may still have them open:
	 * (windowId, bufferId). */
	std::vector<std::pair<UINT64, UINT64>> _vailRetired;
	/* VAIL presents acked without being drawn, by the next
	 * gfxRedirCompletePresent(). */
	std::vector<GfxRedirPending> _vailNacks;
	/* /sdl-vail */
	bool _vailWanted = true;
	/* Under _critical: the window cannot draw its VAIL presents. They are
	 * acked with @status, which is an error unless the buffer was retired
	 * and the server sends the screen again anyway. */
	void vailDropTarget(GfxRedirTarget& target, UINT32 status);
	/* On the render thread, without _critical: makes the textures of the
	 * window's VAIL request, if any, and sends them to the server. */
	void vailMakeBuffers(SdlWindow& window);

	/* Tracing: how a frame moves from the channel thread to the screen. */
	UINT64 _gfxRedirDrawnAt = 0;    /* tick when the SDL thread last uploaded */
	UINT64 _gfxRedirDrawCount = 0;  /* uploads that read the shm surface */
	UINT64 _gfxRedirQueueCount = 0; /* presents published */
	UINT64 _gfxRedirDropCount = 0;  /* presents superseded before being drawn */
	SDL_FPoint _localScale{ 1.0f, 1.0f };

	sdlDispContext _disp;
	sdlInput _input;
	sdlClip _clip;
	SdlRail _rail;

	SdlConnectionDialogWrapper _dialog;

	void updateNotification();
	std::mutex _notificationLock;
	std::string _notification; /* under _notificationLock */
	/* main thread only: the window showing the notification, and its title before that */
	SDL_WindowID _notificationWindow = 0;
	std::string _notificationSavedTitle;

	SdlPen _pen;
	std::map<SDL_DisplayID, rdpMonitor> _displays;
	std::map<SDL_WindowID, SdlWindow> _windows;

	/* the mapped renderers: what they were last given, under _rendererLock */
	struct MappedRenderer
	{
		UINT64 mappingId = 0; /* MS-RDPEGT */
		std::vector<Uint8> pixels;
		int pitch = 0;
		int width = 0;
		int height = 0;
		bool dirty = false;
		IWTSBitmapRendererCallback* callback = nullptr; /* a reference */
		SDL_Rect target{};                              /* last OnTargetSizeChanged */
	};
	void renderersChanged();
	std::mutex _rendererLock;
	std::map<Uint64, MappedRenderer> _renderers;
	Uint64 _nextRenderer = 1;
	std::atomic<bool> _renderersPending = false;
	/* rdpContext::windowInfoService: answered from these snapshots (channel threads), which
	 * the main thread refreshes. _windowInfoLock is a leaf lock. */
	static HRESULT windowInfoGet(void* custom, UINT64 remoteHwnd, WTS_WINDOW_INFO* info);
	static UINT32 windowInfoSessionType(void* custom);
	std::mutex _windowInfoLock;
	WTS_WINDOW_INFO _desktopWindowInfo{};
	std::map<uint64_t, WTS_WINDOW_INFO> _railWindowInfo;
	std::set<uint64_t> _railWindowInfoPending;

	std::map<SDL_DisplayID, std::pair<SDL_Rect, SDL_Rect>> _offsets;
	std::map<SDL_DisplayID, SDL_Rect> _displayBounds;
	SDL_DisplayID _primaryDisplay = 0;

	uint32_t _windowWidth = 0;
	uint32_t _windowHeight = 0;
	WinPREvent _windowsCreatedEvent;
	std::thread _thread;
	std::vector<COMMAND_LINE_ARGUMENT_A> _args;
	std::optional<bool> _connectionDialog;
	std::optional<bool> _allowScreenSaver;
	SdlOverlay _overlay{ this };
	std::vector<rdpPointer*> _valid_pointers;
	bool _credentialsRead = false;
	SdlWheelAxis _wheelX;
	SdlWheelAxis _wheelY;
	bool _touchpadGestures = false;
	std::atomic<size_t> _virtualMonitors{ 0 }; /* the window count, read by the render thread */
	bool _touchpadRaw = false;

	/* See cursorOpen(). The channel thread sets the position, the SDL thread
	 * the rest; the render thread hands it to the windows when serial moves
	 * (applyDrawnCursor()). */
	bool _drawCursorWanted = false;
	std::atomic<bool> _drawCursor{ false };
	struct DrawnCursor
	{
		std::shared_ptr<SDL_Surface> image;
		SDL_Point hotspot{};
		Uint64 imageSerial = 0;
		int monitor = -1; /* the window whose monitorIndex() it is on */
		SDL_Point pos{};
		Uint64 deadlineNs = 0; /* see SdlWindow::setCursorPosition() */
		bool inside = false;   /* the mouse is over a window */
		bool grabbed = false;  /* /mouse:relative holds the mouse */
		Uint64 serial = 0;
	};
	std::mutex _drawnCursorLock;
	DrawnCursor _drawnCursor;
	Uint64 _drawnCursorApplied = 0;      /* render thread */
	Uint64 _drawnCursorImageApplied = 0; /* render thread */
	/* Channel thread: CURSOR_POSITION. */
	void cursorPosition(UINT16 monitor, INT32 x, INT32 y, UINT32 flags);
	/* Render thread: hands a changed cursor to the windows and has the ones
	 * whose change waited long enough present; lowers nextNs to the next
	 * deadline. */
	void applyDrawnCursor(Uint64 nowNs, Uint64& nextNs);
	void wakeRenderThread();
};

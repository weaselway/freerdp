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

#include <algorithm>
#include <array>
#include <cmath>
#include <cfloat>

#include "sdl_context.hpp"
#include "sdl_config.hpp"
#include "sdl_channels.hpp"
#include "sdl_input_mapping.hpp"
#include "sdl_monitor.hpp"
#include "sdl_display_offsets.hpp"
#include "sdl_pointer.hpp"
#include "sdl_touch.hpp"
#include "sdl_prefs.hpp"
#include "sdl_utils.hpp"

#include <sdl_common_utils.hpp>
#include <scoped_guard.hpp>

#include "dialogs/sdl_dialogs.hpp"
#include "sdl_render_service.hpp"

#include <winpr/sysinfo.h>

#include <freerdp/client/aad_helper.h>
#include <freerdp/client/geometry.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/client/monitor.h>

#if defined(_WIN32)
#include "sdl_win32_touchpad.hpp"
#include "sdl_d3d11_presenter.hpp"
#include "sdl_win32_vail.hpp"
#endif

static constexpr auto sdl_allow_screensaver = "sdl-allow-screensaver";
static constexpr auto sdl_connection_dialog = "sdl-connection-dialog";
static constexpr auto sdl_info = "sdl-info";
static constexpr auto sdl_show_damage = "sdl-show-damage";
static constexpr auto sdl_show_stats = "sdl-show-stats";
static constexpr auto sdl_no_vsync = "sdl-no-vsync";
static constexpr auto sdl_render_driver = "sdl-render-driver";
static constexpr auto stop_after_seconds = "stop-after-seconds";
static constexpr auto sdl_presenter = "sdl-presenter";
static constexpr auto sdl_zero_copy = "sdl-zero-copy";
static constexpr auto sdl_vail = "sdl-vail";
static constexpr auto sdl_stats_log = "sdl-stats-log";
static constexpr auto sdl_touchpad_gestures = "sdl-touchpad-gestures";
static constexpr auto sdl_windows = "sdl-windows";
static constexpr auto sdl_touchpad_raw = "sdl-touchpad-raw";
static constexpr auto sdl_draw_cursor = "sdl-draw-cursor";
static constexpr auto hotkey_mod = "hotkey-mod";

SdlContext::SdlContext(rdpContext* context)
    : _context(context), _log(WLog_Get(CLIENT_TAG("SDL"))), _cursor(nullptr, sdl_Pointer_FreeCopy),
      _rdpThreadRunning(false), _primary(nullptr, SDL_DestroySurface), _disp(this), _input(this),
      _clip(this), _rail(this), _dialog(_log)
{
	WINPR_ASSERT(context);
	setMetadata();

	auto instance = _context->instance;
	WINPR_ASSERT(instance);

	instance->PreConnect = preConnect;
	instance->PostConnect = postConnect;
	instance->PostDisconnect = postDisconnect;
	instance->PostFinalDisconnect = postFinalDisconnect;
	instance->AuthenticateEx = sdl_authenticate_ex;
	instance->VerifyCertificateEx = sdl_verify_certificate_ex;
	instance->VerifyChangedCertificateEx = sdl_verify_changed_certificate_ex;
	instance->LogonErrorInfo = sdl_logon_error_info;
	instance->PresentGatewayMessage = sdl_present_gateway_message;
	instance->ChooseSmartcard = sdl_choose_smartcard;
	instance->RetryDialog = sdl_retry_dialog;
	instance->GetAccessToken = client_failsafe_get_access_token;

	/* TODO: Client display set up */

	_args.push_back({ sdl_allow_screensaver, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse,
	                  nullptr, -1, nullptr,
	                  "Allow local screensaver to activate (default: on for RemoteApp)" });
	_args.push_back({ sdl_connection_dialog, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue,
	                  nullptr, -1, nullptr, "the connection dialog with progress and errors" });
	_args.push_back({ sdl_info, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1,
	                  nullptr,
	                  "the stats and info overlay from the start, needs -sdl-presenter (its "
	                  "hotkey SDL_Info has no default key)" });
	_args.push_back({ sdl_show_damage, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr,
	                  -1, nullptr, "Outline the regions updated in each frame" });
	_args.push_back({ sdl_show_stats, COMMAND_LINE_VALUE_OPTIONAL, "<text scale>", nullptr, nullptr,
	                  -1, nullptr, "Draw a frame/bandwidth/stage timing overlay" });
	_args.push_back({ sdl_no_vsync, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1,
	                  nullptr, "Present without waiting for vsync (tears, for latency tests)" });
	_args.push_back({ sdl_stats_log, COMMAND_LINE_VALUE_REQUIRED, "<file>", nullptr, nullptr, -1,
	                  nullptr, "Append the stats overlay's numbers to a file" });
	_args.push_back({ sdl_render_driver, COMMAND_LINE_VALUE_REQUIRED, "<name>", nullptr, nullptr,
	                  -1, nullptr,
	                  "SDL render driver, e.g. direct3d11, direct3d12, vulkan, opengl, gpu" });
	_args.push_back({ stop_after_seconds, COMMAND_LINE_VALUE_REQUIRED, "<seconds>", nullptr,
	                  nullptr, -1, nullptr, "Disconnect and exit after this many seconds" });
	_args.push_back({ sdl_presenter, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1,
	                  nullptr,
	                  "Draw with a Direct3D 11 presenter on its own thread (Windows), "
	                  "-sdl-presenter for the SDL renderer" });
	_args.push_back({ sdl_zero_copy, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1,
	                  nullptr,
	                  "Presenter copies gfxredir frames on the GPU with Direct3D 12 (Windows), "
	                  "-sdl-zero-copy to copy them with the CPU" });
	_args.push_back({ sdl_vail, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1,
	                  nullptr,
	                  "Presenter shares GPU textures with the WSL VM for the compositor to draw "
	                  "into (Windows), -sdl-vail for gfxredir" });
	_args.push_back({ sdl_touchpad_gestures, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse,
	                  nullptr, -1, nullptr,
	                  "Forward 3+ finger touchpad gestures as touch input (Windows)" });
	_args.push_back({ sdl_windows, COMMAND_LINE_VALUE_REQUIRED, "<count>", nullptr, nullptr, -1,
	                  nullptr,
	                  "Show the desktop as <count> monitors side by side, each in a window of "
	                  "its own (with /dynamic-resolution)" });
	_args.push_back({ sdl_touchpad_raw, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr,
	                  -1, nullptr,
	                  "Forward every touchpad contact as touch input, for the server to move "
	                  "its pointer with (Windows)" });
	_args.push_back({ sdl_draw_cursor, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr,
	                  -1, nullptr,
	                  "Draw the remote cursor where the server's cursor plane is, instead of "
	                  "as the Windows cursor (Windows, needs the presenter and weaselwayd)" });
	_args.push_back({ hotkey_mod, COMMAND_LINE_VALUE_REQUIRED, "<keys>", nullptr, nullptr, -1,
	                  nullptr,
	                  "Modifier keys for the viewer hotkeys, joined by '+', from lctrl, rctrl, "
	                  "lshift, rshift, lalt, ralt, lwin, rwin (default: rctrl+rshift)" });

	/* Push a null element used as abort when iterating the array */
	_args.push_back({ nullptr, 0, nullptr, nullptr, nullptr, -1, nullptr, nullptr });

	const WINDOW_INFO_SOURCE source = { this, windowInfoGet, windowInfoSessionType };
	_context->windowInfoService = freerdp_client_window_info_service_new(&source);
	if (!_context->windowInfoService)
		WLog_Print(_log, WLOG_WARN, "no window info service: channels won't know our windows");
	_context->bitmapRenderService = sdl_render_service_new(this);
	if (!_context->bitmapRenderService)
		WLog_Print(_log, WLOG_WARN, "no bitmap render service: no redirected video");
}

SdlContext::~SdlContext()
{
	/* the channels, freed after us, may still hold the services */
	if (_context->windowInfoService)
	{
		freerdp_client_window_info_service_detach(_context->windowInfoService);
		_context->windowInfoService->Release();
		_context->windowInfoService = nullptr;
	}
	if (_context->bitmapRenderService)
	{
		sdl_render_service_detach(_context->bitmapRenderService);
		_context->bitmapRenderService->Release();
		_context->bitmapRenderService = nullptr;
	}
	/* renderers the channels didn't remove */
	std::scoped_lock lock(_rendererLock);
	for (auto& kv : _renderers)
	{
		if (kv.second.callback)
			kv.second.callback->Release();
	}
	_renderers.clear();
}

std::optional<bool> SdlContext::allowScreenSaver() const
{
	return _allowScreenSaver;
}

void SdlContext::setHasCursor(bool val)
{
	this->_cursor_visible = val;
}

bool SdlContext::hasCursor() const
{
	return _cursor_visible;
}

void SdlContext::setMetadata()
{
	auto wmclass = freerdp_settings_get_string(_context->settings, FreeRDP_WmClass);
	if (!wmclass || (strlen(wmclass) == 0))
		wmclass = SDL_CLIENT_UUID;

	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_IDENTIFIER_STRING, wmclass);
#if !defined(__APPLE__)
	/* On macOS SDL names the application menu (About, Hide, Quit) after this. Leave it unset
	 * so SDL takes CFBundleName from the bundle's Info.plist, the name the user sees in the
	 * Dock and Finder. */
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, SDL_CLIENT_NAME);
#endif
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_VERSION_STRING, SDL_CLIENT_VERSION);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_CREATOR_STRING, SDL_CLIENT_VENDOR);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_COPYRIGHT_STRING, SDL_CLIENT_COPYRIGHT);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_URL_STRING, SDL_CLIENT_URL);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_TYPE_STRING, SDL_CLIENT_TYPE);
}

int SdlContext::start()
{
	_thread = std::thread(rdpThreadRun, this);
	return 0;
}

int SdlContext::join()
{
	/* We do not want to use freerdp_abort_connect_context here.
	 * It would change the exit code and we do not want that. */
	HANDLE event = freerdp_abort_event(context());
	if (!SetEvent(event))
		return -1;

	_thread.join();
	return 0;
}

void SdlContext::cleanup()
{
	stopRenderThread();
	_rail.cleanup();
	std::unique_lock lock(_critical);
	_windows.clear();
	_dialog.destroy();
	_primary.reset();
}

bool SdlContext::shallAbort(bool ignoreDialogs)
{
	std::unique_lock lock(_critical);
	if (freerdp_shall_disconnect_context(context()))
	{
		if (ignoreDialogs)
			return true;
		if (_rdpThreadRunning)
			return false;
		return !getDialog().isRunning();
	}
	return false;
}

/* Called before a connection is established.
 * Set all configuration options to support and load channels here. */
BOOL SdlContext::preConnect(freerdp* instance)
{
	WINPR_ASSERT(instance);
	WINPR_ASSERT(instance->context);

	auto sdl = get_context(instance->context);

	auto settings = instance->context->settings;
	WINPR_ASSERT(settings);

	if (!freerdp_settings_set_bool(settings, FreeRDP_CertificateCallbackPreferPEM, TRUE))
		return FALSE;

	/* Optional OS identifier sent to server */
	if (!freerdp_settings_set_uint32(settings, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX))
		return FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_OsMinorType, OSMINORTYPE_NATIVE_SDL))
		return FALSE;
	/* OrderSupport is initialized at this point.
	 * Only override it if you plan to implement custom order
	 * callbacks or deactivate certain features. */
	/* Register the channel listeners.
	 * They are required to set up / tear down channels if they are loaded. */
	if (PubSub_SubscribeChannelConnected(instance->context->pubSub,
	                                     sdl_OnChannelConnectedEventHandler) < 0)
		return FALSE;
	if (PubSub_SubscribeChannelDisconnected(instance->context->pubSub,
	                                        sdl_OnChannelDisconnectedEventHandler) < 0)
		return FALSE;
	if (PubSub_SubscribeUserNotification(instance->context->pubSub,
	                                     sdl_OnUserNotificationEventHandler) < 0)
		return FALSE;

	if ((sdl->virtualMonitors() > 1) &&
	    (freerdp_settings_get_bool(settings, FreeRDP_UseMultimon) ||
	     freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) ||
	     freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode) ||
	     !freerdp_settings_get_bool(settings, FreeRDP_DynamicResolutionUpdate)))
	{
		WLog_Print(sdl->getWLog(), WLOG_ERROR,
		           "/%s needs /dynamic-resolution, and does not go with /multimon, /f or "
		           "/app",
		           sdl_windows);
		return FALSE;
	}

	if (!freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
	{
		UINT32 maxWidth = 0;
		UINT32 maxHeight = 0;

		if (!sdl_detect_monitors(sdl, &maxWidth, &maxHeight))
			return FALSE;

		/* The server takes the scale of a single monitor from the core data only, so put the
		 * display scale there too. Otherwise the session starts at 100% and is redone once the
		 * display channel sends the layout.
		 * Only when the session covers whole displays: a window of a fixed /size is sized in
		 * pixels, so at the display's scale everything in it would be twice as big. */
		const auto overrides = freerdp_settings_get_uint64(settings, FreeRDP_MonitorOverrideFlags);
		const bool coversDisplays = freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) ||
		                            freerdp_settings_get_bool(settings, FreeRDP_UseMultimon);
		if (coversDisplays && ((overrides & FREERDP_MONITOR_OVERRIDE_DESKTOP_SCALE) == 0) &&
		    !freerdp_settings_get_bool(settings, FreeRDP_SmartSizing))
		{
			UINT32 scale = 0;
			for (UINT32 x = 0; x < freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount); x++)
			{
				auto monitor = static_cast<const rdpMonitor*>(
				    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));
				if (monitor && monitor->is_primary)
					scale = monitor->attributes.desktopScaleFactor;
			}
			if ((scale == 0) && !sdl->monitorIds().empty())
			{
				auto monitor = sdl->getDisplay(sdl->monitorIds().front());
				sdl->applyMonitorScaleOverride(monitor);
				scale = monitor.attributes.desktopScaleFactor;
			}
			if ((scale >= 100) && (scale <= 500))
			{
				if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor, scale))
					return FALSE;
			}

			/* With /multimon the server also takes each monitor's own scale from the monitor
			 * attributes ([MS-RDPBCGR] 2.2.1.3.10), unless an override forces one value on all. */
			if ((overrides == 0) &&
			    !freerdp_settings_set_bool(settings, FreeRDP_HasMonitorAttributes, TRUE))
				return FALSE;
		}

		if ((maxWidth != 0) && (maxHeight != 0) &&
		    !freerdp_settings_get_bool(settings, FreeRDP_SmartSizing))
		{
			WLog_Print(sdl->getWLog(), WLOG_INFO, "Update size to %ux%u", maxWidth, maxHeight);
			if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, maxWidth))
				return FALSE;
			if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, maxHeight))
				return FALSE;
		}

		/**
		 * If /f is specified in combination with /smart-sizing:widthxheight then
		 * we run the session in the /smart-sizing dimensions scaled to full screen
		 */

		const uint32_t sw = freerdp_settings_get_uint32(settings, FreeRDP_SmartSizingWidth);
		const uint32_t sh = freerdp_settings_get_uint32(settings, FreeRDP_SmartSizingHeight);
		const BOOL sm = freerdp_settings_get_bool(settings, FreeRDP_SmartSizing);
		if (sm && (sw > 0) && (sh > 0))
		{
			const BOOL mm = freerdp_settings_get_bool(settings, FreeRDP_UseMultimon);
			if (mm)
				WLog_Print(sdl->getWLog(), WLOG_WARN,
				           "/smart-sizing and /multimon are currently not supported, ignoring "
				           "/smart-sizing!");
			else
			{
				sdl->_windowWidth = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
				sdl->_windowHeight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

				if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, sw))
					return FALSE;
				if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, sh))
					return FALSE;
			}
		}
	}
	else
	{
		/* Check +auth-only has a username and password. */
		if (!freerdp_settings_get_string(settings, FreeRDP_Password))
		{
			WLog_Print(sdl->getWLog(), WLOG_INFO,
			           "auth-only, but no password set. Please provide one.");
			return FALSE;
		}

		if (!freerdp_settings_set_bool(settings, FreeRDP_DeactivateClientDecoding, TRUE))
			return FALSE;

		WLog_Print(sdl->getWLog(), WLOG_INFO, "Authentication only. Don't connect SDL.");
	}

	if (!sdl->getInputChannelContext().initialize())
		return FALSE;

	sdl->_credentialsRead = false;

	/* Settings are consistent at this point, the dialog can be created. */
	auto prefs = SdlPref::instance();
	auto dialog = prefs->get_bool("SDL_ConnectionDialog", true);
	if (sdl->_connectionDialog && prefs->is_commandline_override_allowed())
		dialog = *sdl->_connectionDialog;
	if (dialog && !freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
	{
		sdl->getDialog().create(instance->context);
		/* Name the server as the session window will (/t), when one was given. Through a
		 * local proxy the server name is only the proxy's address. */
		const char* title = freerdp_settings_get_string(settings, FreeRDP_WindowTitle);
		if (!title || (strlen(title) == 0))
			title = freerdp_settings_get_server_name(settings);
		sdl->getDialog().setTitle("Connecting to '%s'", title);
		sdl->getDialog().showInfo("The connection is being established\n\nPlease wait...");
	}

	/* TODO: Any code your client requires */
	return TRUE;
}

/* Called after a RDP connection was successfully established.
 * Settings might have changed during negotiation of client / server feature
 * support.
 *
 * Set up local framebuffers and paing callbacks.
 * If required, register pointer callbacks to change the local mouse cursor
 * when hovering over the RDP window
 */
BOOL SdlContext::postConnect(freerdp* instance)
{
	WINPR_ASSERT(instance);

	auto context = instance->context;
	WINPR_ASSERT(context);

	auto sdl = get_context(context);

	// Retry was successful, discard dialog
	sdl->getDialog().show(false);

	if (freerdp_settings_get_bool(context->settings, FreeRDP_AuthenticationOnly))
	{
		/* Check +auth-only has a username and password. */
		if (!freerdp_settings_get_string(context->settings, FreeRDP_Password))
		{
			WLog_Print(sdl->getWLog(), WLOG_INFO,
			           "auth-only, but no password set. Please provide one.");
			return FALSE;
		}

		WLog_Print(sdl->getWLog(), WLOG_INFO, "Authentication only. Don't connect to X.");
		return TRUE;
	}

	if (!sdl->waitForWindowsCreated())
		return FALSE;

	sdl->_sdlPixelFormat = SDL_PIXELFORMAT_BGRA32;
	if (!gdi_init(instance, PIXEL_FORMAT_BGRA32))
		return FALSE;

	if (!sdl->createPrimary())
		return FALSE;

	if (!sdl_register_pointer(instance->context->graphics))
		return FALSE;

	WINPR_ASSERT(context->update);

	context->update->BeginPaint = beginPaint;
	context->update->EndPaint = endPaint;
	context->update->PlaySound = playSound;
	context->update->DesktopResize = desktopResize;
	context->update->SetKeyboardIndicators = sdlInput::keyboard_set_indicators;
	context->update->SetKeyboardImeStatus = sdlInput::keyboard_set_ime_status;

	if (!sdl->setResizeable(false))
		return FALSE;
	if (!sdl->setFullscreen(freerdp_settings_get_bool(context->settings, FreeRDP_Fullscreen) ||
	                            freerdp_settings_get_bool(context->settings, FreeRDP_UseMultimon),
	                        true))
		return FALSE;
	sdl->setConnected(true);
	/* also after a reconnect: the overlay's rates and totals are this connection's */
	if (!sdl->_overlay.connected())
		return FALSE;
	return sdl_push_user_event(SDL_EVENT_USER_CONNECTED);
}

/* This function is called whether a session ends by failure or success.
 * Clean up everything allocated by pre_connect and post_connect.
 */
void SdlContext::postDisconnect(freerdp* instance)
{
	if (!instance)
		return;

	if (!instance->context)
		return;

	auto sdl = get_context(instance->context);
	sdl->setConnected(false);

	gdi_free(instance);
}

void SdlContext::postFinalDisconnect(freerdp* instance)
{
	if (!instance)
		return;

	if (!instance->context)
		return;

	PubSub_UnsubscribeChannelConnected(instance->context->pubSub,
	                                   sdl_OnChannelConnectedEventHandler);
	PubSub_UnsubscribeChannelDisconnected(instance->context->pubSub,
	                                      sdl_OnChannelDisconnectedEventHandler);
	PubSub_UnsubscribeUserNotification(instance->context->pubSub,
	                                   sdl_OnUserNotificationEventHandler);
}

/* Create a SDL surface from the GDI buffer */
bool SdlContext::createPrimary()
{
	auto gdi = context()->gdi;
	WINPR_ASSERT(gdi);

	_primary = SDLSurfacePtr(
	    SDL_CreateSurfaceFrom(static_cast<int>(gdi->width), static_cast<int>(gdi->height),
	                          pixelFormat(), gdi->primary_buffer, static_cast<int>(gdi->stride)),
	    SDL_DestroySurface);
	if (!_primary)
		return false;

	SDL_SetSurfaceBlendMode(_primary.get(), SDL_BLENDMODE_NONE);
	SDL_Rect surfaceRect = { 0, 0, gdi->width, gdi->height };
	SDL_FillSurfaceRect(_primary.get(), &surfaceRect,
	                    SDL_MapSurfaceRGBA(_primary.get(), 0, 0, 0, 0xff));

	return true;
}

bool SdlContext::createWindows()
{
	auto settings = context()->settings;
	const auto& title = windowTitle();

	ScopeGuard guard1([&]() { _windowsCreatedEvent.set(); });
	RenderPause pause(this);

	UINT32 windowCount = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
	/* /sdl-windows: all on the first display, each the size of a single window. */
	const auto virtualCount = static_cast<UINT32>(virtualMonitors());
	const bool virtualWindows = virtualCount > 1;
	if (virtualWindows)
		windowCount = virtualCount;

	/* The monitor definitions are sorted (primary first), so they need not be in the same
	 * order as the monitor IDs. Match them by display, fall back to the index. */
	auto monitorFor = [&](UINT32 index, int64_t id)
	{
		for (UINT32 y = 0; y < freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount); y++)
		{
			auto cur = static_cast<rdpMonitor*>(
			    freerdp_settings_get_pointer_array_writable(settings, FreeRDP_MonitorDefArray, y));
			if (cur && (static_cast<int64_t>(cur->orig_screen) == id))
				return cur;
		}
		return static_cast<rdpMonitor*>(
		    freerdp_settings_get_pointer_array_writable(settings, FreeRDP_MonitorDefArray, index));
	};

	Sint32 originX = 0;
	Sint32 originY = 0;
	for (UINT32 x = 0; x < windowCount; x++)
	{
		auto id = monitorId(virtualWindows ? 0 : x);
		if (id < 0)
			return false;

		auto monitor = monitorFor(virtualWindows ? 0 : x, id);

		originX = std::min<Sint32>(monitor->x, originX);
		originY = std::min<Sint32>(monitor->y, originY);
	}

	for (UINT32 x = 0; x < windowCount; x++)
	{
		auto id = monitorId(virtualWindows ? 0 : x);
		if (id < 0)
			return false;

		auto monitor = monitorFor(virtualWindows ? 0 : x, id);

		Uint32 w = WINPR_ASSERTING_INT_CAST(Uint32, monitor->width);
		Uint32 h = WINPR_ASSERTING_INT_CAST(Uint32, monitor->height);
		if (!(freerdp_settings_get_bool(settings, FreeRDP_UseMultimon) ||
		      freerdp_settings_get_bool(settings, FreeRDP_Fullscreen)))
		{
			if (_windowWidth > 0)
				w = _windowWidth;
			else
				w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);

			if (_windowHeight > 0)
				h = _windowHeight;
			else
				h = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		}

		Uint32 flags = SDL_WINDOW_HIGH_PIXEL_DENSITY;

		if (freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) &&
		    !freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
		{
			flags |= SDL_WINDOW_FULLSCREEN;
		}

		if (freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
		{
			flags |= SDL_WINDOW_BORDERLESS;
		}

		if (!freerdp_settings_get_bool(settings, FreeRDP_Decorations))
			flags |= SDL_WINDOW_BORDERLESS;

		/* RemoteApp: the desktop only shows when needed (drawToWindows). */
		if (freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode))
			flags |= SDL_WINDOW_HIDDEN;

		auto did = WINPR_ASSERTING_INT_CAST(SDL_DisplayID, id);
		auto window = SdlWindow::create(did, title, flags, w, h, desktopPresenter());

		if (freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
		{
			window.setOffsetX(originX - monitor->x);
			window.setOffsetY(originY - monitor->y);
			window.setLayoutPosition({ monitor->x, monitor->y });
		}

		/* Side by side around where the single window would be; the real
		 * layout follows in updateWindowList(). */
		window.setMonitorIndex(static_cast<UINT16>(x));
		if (virtualWindows)
		{
			int wx = 0;
			int wy = 0;
			int ww = 0;
			int wh = 0;
			if (SDL_GetWindowPosition(window.window(), &wx, &wy) &&
			    SDL_GetWindowSize(window.window(), &ww, &wh))
			{
				const auto shift = static_cast<int>(2 * x) - static_cast<int>(windowCount - 1);
				std::ignore = SDL_SetWindowPosition(window.window(), wx + (shift * ww / 2), wy);
			}
		}

		_windows.insert({ window.id(), std::move(window) });
	}

	updateWindowInfo();
	return true;
}

#if defined(__EMSCRIPTEN__)
/* in sdl_monitors_emscripten.js */
extern "C" int freerdp_web_monitors_js(int32_t* edges, int max);

/* A browser has one canvas, so one window. The page may show it across several screens and
 * split it into monitors (sdl_monitors_emscripten.js): the server then places its windows,
 * panels and maximized windows on each, as on separate physical screens. canvas is the
 * window's monitor; returns the monitors it is split into, or none. */
static std::vector<rdpMonitor> sdl_web_monitors(const rdpMonitor& canvas)
{
	constexpr int max = 16;
	std::array<int32_t, 5 * max> edges{};
	const auto n = freerdp_web_monitors_js(edges.data(), max);
	if ((n < 2) || (n > max))
		return {};

	const auto at = [](int32_t edge, int32_t size)
	{ return static_cast<INT32>(static_cast<int64_t>(edge) * size / 10000); };
	std::vector<rdpMonitor> list;
	for (int i = 0; i < n; i++)
	{
		const int32_t* e = &edges.at(5 * static_cast<size_t>(i));
		const auto left = at(e[0], canvas.width);
		const auto top = at(e[1], canvas.height);
		const auto right = at(e[2], canvas.width);
		const auto bottom = at(e[3], canvas.height);
		if ((right <= left) || (bottom <= top))
			return {};

		rdpMonitor m = canvas;
		m.x = left;
		m.y = top;
		m.width = right - left;
		m.height = bottom - top;
		m.is_primary = (e[4] != 0);
		m.attributes.physicalWidth =
		    static_cast<UINT32>(static_cast<uint64_t>(canvas.attributes.physicalWidth) *
		                        static_cast<UINT32>(m.width) / static_cast<UINT32>(canvas.width));
		m.attributes.physicalHeight =
		    static_cast<UINT32>(static_cast<uint64_t>(canvas.attributes.physicalHeight) *
		                        static_cast<UINT32>(m.height) / static_cast<UINT32>(canvas.height));
		list.push_back(m);
	}
	return list;
}
#endif

bool SdlContext::updateWindowList()
{
	/* The windows only know their own size: keep the layout from connect. */
	if (freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon))
		return true;

	/* No window (not created yet, or already gone): nothing to measure. An empty list would
	 * clear the monitor array, and the display channel's timer would then send a layout
	 * without any monitor. Keep the layout there is. */
	if (_windows.empty())
		return true;

	std::vector<rdpMonitor> list;
	list.reserve(_windows.size());
	for (const auto& win : _windows)
	{
		auto monitor = win.second.monitor(_windows.size() == 1);
		applyMonitorScaleOverride(monitor);
		list.push_back(monitor);
	}

	/* /sdl-windows: the windows are monitors side by side, in the order they
	 * were created, the first one primary. */
	if (virtualMonitors() > 1)
	{
		INT32 x = 0;
		auto it = _windows.begin();
		for (auto& m : list)
		{
			m.x = x;
			m.y = 0;
			m.is_primary = (x == 0);
			it->second.setOffsetX(-x);
			it->second.setOffsetY(0);
			it->second.setLayoutPosition({ x, 0 });
			x += m.width;
			++it;
		}
	}

#if defined(__EMSCRIPTEN__)
	if ((list.size() == 1) && (list.at(0).width > 0) && (list.at(0).height > 0))
	{
		auto split = sdl_web_monitors(list.at(0));
		if (!split.empty())
			list = std::move(split);
	}
#endif

	// /monitors: subset may exclude the SDL primary. The library requires
	// the array to mark one monitor as primary, so promote the first when
	// none of the kept windows cover the original primary.
	if (!list.empty() &&
	    std::none_of(list.cbegin(), list.cend(), [](const rdpMonitor& m) { return m.is_primary; }))
		list.at(0).is_primary = true;

	auto settings = context()->settings;
	if (!freerdp_settings_set_monitor_def_array_sorted(settings, list.data(), list.size()))
		return false;

	/* The array is sorted now, primary first; the server knows each window
	 * by its index in it. */
	const auto shiftX = freerdp_settings_get_int32(settings, FreeRDP_MonitorLocalShiftX);
	const auto shiftY = freerdp_settings_get_int32(settings, FreeRDP_MonitorLocalShiftY);
	const auto count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
	if (list.size() != _windows.size()) /* a split browser canvas */
		return true;
	auto it = _windows.begin();
	for (const auto& m : list)
	{
		for (UINT32 i = 0; i < count; i++)
		{
			auto sorted = static_cast<const rdpMonitor*>(
			    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, i));
			if (sorted && (sorted->x == m.x - shiftX) && (sorted->y == m.y - shiftY))
				it->second.setMonitorIndex(static_cast<UINT16>(i));
		}
		++it;
	}
	return true;
}

bool SdlContext::updateWindow(SDL_WindowID id)
{
	/* In fullscreen the monitor kept the size measured with the probe window at startup and was
	 * never updated, so a session the server started at another size stayed that way. Only the
	 * window knows its real size, so ask it in fullscreen as well. */
	if (freerdp_settings_get_bool(_context->settings, FreeRDP_UseMultimon))
		return true;

	auto& w = _windows.at(id);
	auto m = w.monitor(true);
	applyMonitorScaleOverride(m);
	auto r = w.rect();
	m.width = r.w;
	m.height = r.h;
	/* The window may be on another display than the one it was created on. */
	m.attributes.desktopScaleFactor = static_cast<UINT32>(std::roundf(w.scale() * 100.0f));
	w.setMonitor(m);
	return true;
}

std::string SdlContext::windowTitle() const
{
	const char* prefix = "FreeRDP:";

	const auto windowTitle = freerdp_settings_get_string(context()->settings, FreeRDP_WindowTitle);
	if (windowTitle)
		return windowTitle;

	const auto name = freerdp_settings_get_server_name(context()->settings);
	const auto port = freerdp_settings_get_uint32(context()->settings, FreeRDP_ServerPort);
	const auto addPort = (port != 3389);

	std::stringstream ss;
	ss << prefix << " " << name;

	if (addPort)
		ss << ":" << port;

	return ss.str();
}

bool SdlContext::waitForWindowsCreated()
{
	{
		std::unique_lock<CriticalSection> lock(_critical);
		_windowsCreatedEvent.clear();
		if (!sdl_push_user_event(SDL_EVENT_USER_CREATE_WINDOWS, this))
			return false;
	}

	HANDLE handles[] = { _windowsCreatedEvent.handle(), freerdp_abort_event(context()) };

	const DWORD rc = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, INFINITE);
	switch (rc)
	{
		case WAIT_OBJECT_0:
			return true;
		default:
			return false;
	}
}

/* This function is called when the library completed composing a new
 * frame. Read out the changed areas and blit them to your output device.
 * The image buffer will have the format specified by gdi_init
 */
BOOL SdlContext::endPaint(rdpContext* context)
{
	auto sdl = get_context(context);
	WINPR_ASSERT(sdl);

	auto gdi = context->gdi;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(gdi->primary);

	HGDI_DC hdc = gdi->primary->hdc;
	WINPR_ASSERT(hdc);
	if (!hdc->hwnd)
		return TRUE;

	HGDI_WND hwnd = hdc->hwnd;
	WINPR_ASSERT(hwnd->invalid || (hwnd->ninvalid == 0));

	if (hwnd->invalid->null)
		return TRUE;

	WINPR_ASSERT(hwnd->invalid);
	if (gdi->suppressOutput || hwnd->invalid->null)
		return TRUE;

	const INT32 ninvalid = hwnd->ninvalid;
	const GDI_RGN* cinvalid = hwnd->cinvalid;

	if (ninvalid < 1)
		return TRUE;

	std::vector<SDL_Rect> rects;
	for (INT32 x = 0; x < ninvalid; x++)
	{
		auto& rgn = cinvalid[x];
		rects.push_back({ rgn.x, rgn.y, rgn.w, rgn.h });
	}

	return sdl->pushUpdate(std::move(rects));
}

void SdlContext::sdl_client_cleanup(int exit_code, const std::string& error_msg)
{
	rdpSettings* settings = context()->settings;
	WINPR_ASSERT(settings);

	_rdpThreadRunning = false;
	bool showError = false;
	if (freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
		WLog_Print(getWLog(), WLOG_INFO, "Authentication only, exit status %s [%" PRId32 "]",
		           sdl::error::exitCodeToTag(exit_code), exit_code);
	else
	{
		switch (exit_code)
		{
			case sdl::error::SUCCESS:
			case sdl::error::DISCONNECT:
			case sdl::error::LOGOFF:
			case sdl::error::DISCONNECT_BY_USER:
			case sdl::error::CONNECT_CANCELLED:
				break;
			default:
			{
				showError = true;
				getDialog().showError(error_msg);
			}
			break;
		}
	}

	if (!showError)
		getDialog().show(false);

	_exitCode = exit_code;
	std::ignore = sdl_push_user_event(SDL_EVENT_USER_QUIT);
	SDL_CleanupTLS();
}

int SdlContext::sdl_client_thread_connect(std::string& error_msg)
{
	auto instance = context()->instance;
	WINPR_ASSERT(instance);

	_rdpThreadRunning = true;
	BOOL rc = freerdp_connect(instance);

	rdpSettings* settings = context()->settings;
	WINPR_ASSERT(settings);

	int exit_code = sdl::error::SUCCESS;
	if (!rc)
	{
		UINT32 error = freerdp_get_last_error(context());
		exit_code = sdl::error::errorToExitCode(error);
	}

	if (freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
	{
		const UINT32 code = freerdp_get_last_error(context());
		freerdp_abort_connect_context(context());
		WLog_Print(getWLog(), WLOG_ERROR, "Authentication only, %s [0x%08" PRIx32 "] %s",
		           freerdp_get_last_error_name(code), code, freerdp_get_last_error_string(code));
		return exit_code;
	}

	if (!rc)
	{
		DWORD code = freerdp_error_info(instance);
		if (exit_code == sdl::error::SUCCESS)
		{
			char* msg = nullptr;
			size_t len = 0;
			exit_code = error_info_to_error(&code, &msg, &len);
			if (msg)
				error_msg = msg;
			free(msg);
		}

		auto last = freerdp_get_last_error(context());
		if (error_msg.empty())
		{
			char* msg = nullptr;
			size_t len = 0;
			winpr_asprintf(&msg, &len, "%s [0x%08" PRIx32 "]\n%s",
			               freerdp_get_last_error_name(last), last,
			               freerdp_get_last_error_string(last));
			if (msg)
				error_msg = msg;
			free(msg);
		}

		if (exit_code == sdl::error::SUCCESS)
		{
			if (last == FREERDP_ERROR_AUTHENTICATION_FAILED)
				exit_code = sdl::error::AUTH_FAILURE;
			else if (code == ERRINFO_SUCCESS)
				exit_code = sdl::error::CONN_FAILED;
		}

		getDialog().show(false);
	}

	return exit_code;
}

int SdlContext::sdl_client_thread_run(std::string& error_msg)
{
	auto instance = context()->instance;
	WINPR_ASSERT(instance);

	int exit_code = sdl::error::SUCCESS;
	while (!freerdp_shall_disconnect_context(context()))
	{
		HANDLE handles[MAXIMUM_WAIT_OBJECTS] = {};
		/*
		 * win8 and server 2k12 seem to have some timing issue/race condition
		 * when a initial sync request is send to sync the keyboard indicators
		 * sending the sync event twice fixed this problem
		 */
		if (freerdp_focus_required(instance))
		{
			auto ctx = get_context(context());
			WINPR_ASSERT(ctx);

			auto& input = ctx->getInputChannelContext();
			if (!input.keyboard_focus_in())
				break;
			if (!input.keyboard_focus_in())
				break;
		}

		const DWORD nCount = freerdp_get_event_handles(context(), handles, ARRAYSIZE(handles));

		if (nCount == 0)
		{
			WLog_Print(getWLog(), WLOG_ERROR, "freerdp_get_event_handles failed");
			break;
		}

		const DWORD status = WaitForMultipleObjects(nCount, handles, FALSE, INFINITE);

		if (status == WAIT_FAILED)
		{
			WLog_Print(getWLog(), WLOG_ERROR, "WaitForMultipleObjects WAIT_FAILED");
			break;
		}

		if (!freerdp_check_event_handles(context()))
		{
			if (client_auto_reconnect(instance))
			{
				// Retry was successful, discard dialog
				getDialog().show(false);
				continue;
			}
			else
			{
				/*
				 * Indicate an unsuccessful connection attempt if reconnect
				 * did not succeed and no other error was specified.
				 */
				if (freerdp_error_info(instance) == 0)
					exit_code = sdl::error::errorToExitCode(freerdp_get_last_error(context()));
			}

			if (freerdp_get_last_error(context()) == FREERDP_ERROR_SUCCESS)
				WLog_Print(getWLog(), WLOG_ERROR, "WaitForMultipleObjects failed with %" PRIu32 "",
				           static_cast<UINT32>(status));
			if (freerdp_get_last_error(context()) == FREERDP_ERROR_SUCCESS)
				WLog_Print(getWLog(), WLOG_ERROR, "Failed to check FreeRDP event handles");
			break;
		}
	}

	if (exit_code == sdl::error::SUCCESS)
	{
		DWORD code = 0;
		{
			char* emsg = nullptr;
			size_t elen = 0;
			exit_code = error_info_to_error(&code, &emsg, &elen);
			if (emsg)
				error_msg = emsg;
			free(emsg);
		}

		if ((code == ERRINFO_LOGOFF_BY_USER) &&
		    (freerdp_get_disconnect_ultimatum(context()) == Disconnect_Ultimatum_user_requested))
		{
			const char* msg = "Error info says user did not initiate but disconnect ultimatum says "
			                  "they did; treat this as a user logoff";

			char* emsg = nullptr;
			size_t elen = 0;
			winpr_asprintf(&emsg, &elen, "%s", msg);
			if (emsg)
				error_msg = emsg;
			free(emsg);

			/* This situation might be limited to Windows XP. */
			WLog_Print(getWLog(), WLOG_INFO, "%s", msg);
			exit_code = sdl::error::LOGOFF;
		}
	}

	if ((exit_code != sdl::error::SUCCESS) && error_msg.empty())
	{
		const auto last = freerdp_get_last_error(context());
		char* msg = nullptr;
		size_t len = 0;
		winpr_asprintf(&msg, &len, "%s [0x%08" PRIx32 "]\n%s", freerdp_get_last_error_name(last),
		               last, freerdp_get_last_error_string(last));
		if (msg)
			error_msg = msg;
		free(msg);
	}

	freerdp_disconnect(instance);

	return exit_code;
}

/* RDP main loop.
 * Connects RDP, loops while running and handles event and dispatch, cleans up
 * after the connection ends. */
DWORD SdlContext::rdpThreadRun(SdlContext* sdl)
{
	WINPR_ASSERT(sdl);

	std::string error_msg;
	int exit_code = sdl->sdl_client_thread_connect(error_msg);
	if (exit_code == sdl::error::SUCCESS)
		exit_code = sdl->sdl_client_thread_run(error_msg);
	sdl->sdl_client_cleanup(exit_code, error_msg);

	return static_cast<DWORD>(exit_code);
}

int SdlContext::error_info_to_error(DWORD* pcode, char** msg, size_t* len) const
{
	const DWORD code = freerdp_error_info(context()->instance);
	const char* name = freerdp_get_error_info_name(code);
	const char* str = freerdp_get_error_info_string(code);
	const int exit_code = sdl::error::errorToExitCode(code);

	winpr_asprintf(msg, len, "Terminate with %s due to ERROR_INFO %s [0x%08" PRIx32 "]: %s",
	               sdl::error::errorToExitCodeTag(code), name, code, str);
	SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "%s", *msg);
	if (pcode)
		*pcode = code;
	return exit_code;
}

void SdlContext::updateMonitorDataFromOffsets()
{
	for (auto& entry : _windows)
	{
		const auto& monitor = _displays.at(entry.first);
		entry.second.setMonitor(monitor);
	}
}

bool SdlContext::drawToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects)
{
	if (!isConnected())
		return true;

	if (!uploadToWindow(window, rects))
		return false;

	/* Outside _critical: with vsync, presenting blocks until the next
	 * refresh, and the channel threads need the lock to queue frames. */
	window.updateSurface((&window == overlayWindow()) ? &_overlay : nullptr);
	return true;
}

bool SdlContext::uploadToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects)
{
	if (!isConnected())
		return true;

	auto gdi = context()->gdi;
	WINPR_ASSERT(gdi);

	auto size = window.rect();
	vailMakeBuffers(window);

	const auto lockStart = SDL_GetTicksNS();
	std::unique_lock lock(_critical);
	const auto lockDone = SDL_GetTicksNS();
	window.addStat(SdlWindow::STAT_LOCK, lockDone - lockStart);

	/* While gfxredir drives the output the pixels live in the server's shared
	 * memory, so upload from there instead of the gdi primary buffer. Each
	 * window has a buffer of its own, drawn at its origin. */
	GfxRedirTarget* target = nullptr;
	SDL_Surface* surface = _primary.get();
	/* Or a VAIL buffer. */
	const VailBuffer* vail = nullptr;
	UINT64 vailId = 0;
	for (auto it = _vailRetired.begin(); it != _vailRetired.end();)
	{
		if (it->first != window.monitorIndex())
		{
			++it;
			continue;
		}
		window.dropShared(it->second);
		it = _vailRetired.erase(it);
	}
	if (auto t = _gfxRedirTargets.find(window.monitorIndex()); t != _gfxRedirTargets.end())
	{
		if (t->second.vail)
		{
			auto v = _vailBuffers.find(t->second.vailBufferId);
			if ((v != _vailBuffers.end()) && v->second.handle)
			{
				target = &t->second;
				vail = &v->second;
				vailId = t->second.vailBufferId;
			}
			else
			{
				/* Nothing to draw until the next present. */
				vailDropTarget(t->second, (v == _vailBuffers.end()) ? 0 : 1);
				t->second.arrivalsNS.clear();
				return true;
			}
		}
		else if (auto b = _gfxRedirBuffers.find(t->second.bufferId); b != _gfxRedirBuffers.end())
		{
			target = &t->second;
			surface = b->second.surface.get();
		}
		window.countFramesIn(t->second.arrivalsNS);
		t->second.arrivalsNS.clear();
	}
	const bool fromSharedMemory = (target != nullptr);

	std::vector<SDL_Rect> sharedRects;
	if (fromSharedMemory)
	{
		/* Rects are the desktop's; this window only needs what its own
		 * presents changed, and nothing if there is none. Empty is a full
		 * redraw. */
		if (!rects.empty())
		{
			if (target->dirty.empty())
				return true;
			sharedRects = target->dirty;
		}
		target->dirty.clear();

		_gfxRedirDrawnAt = GetTickCount64();
		_gfxRedirDrawCount++;

		const UINT64 presentId = target->pending.empty() ? 0 : target->pending.back().presentId;
		if (presentId != 0)
		{
			/* Only the first time a present is drawn: expose redraws upload
			 * from it again and would count its age as latency. */
			if (presentId != target->drawnPresentId)
			{
				const auto queuedAt = target->pending.back().queuedAtNS;
				const auto skipped = std::count_if(
				    target->pending.begin(), target->pending.end(),
				    [target, presentId](const GfxRedirPending& p)
				    { return (p.presentId > target->drawnPresentId) && (p.presentId < presentId); });
				window.setFrameQueuedAt(queuedAt, static_cast<Uint64>(skipped));
				window.addStat(SdlWindow::STAT_WAIT, lockStart - queuedAt);
			}
			target->drawnPresentId = presentId;
		}

		if (sharedRects.empty())
		{
			WLog_Print(getWLog(), WLOG_DEBUG,
			           "gfxredir: draw window %" PRIu32 " full %dx%d (present %" PRIu64 ")",
			           window.id(), vail ? vail->width : surface->w,
			           vail ? vail->height : surface->h, presentId);
		}
		else
		{
			for (const auto& r : sharedRects)
			{
				WLog_Print(getWLog(), WLOG_DEBUG,
				           "gfxredir: draw window %" PRIu32 " rect=%dx%d+%d+%d (present %" PRIu64
				           ")",
				           window.id(), r.w, r.h, r.x, r.y, presentId);
			}
		}
	}

	if (useLocalScale())
	{
		window.setOffsetX(0);
		window.setOffsetY(0);
		if (gdi->width < size.w)
		{
			window.setOffsetX((size.w - gdi->width) / 2);
		}
		if (gdi->height < size.h)
		{
			window.setOffsetY((size.h - gdi->height) / 2);
		}

		_localScale = { static_cast<float>(size.w) / static_cast<float>(gdi->width),
			            static_cast<float>(size.h) / static_cast<float>(gdi->height) };
		if (vail)
		{
			if (!window.drawShared(vailId, vail->width, vail->height, { 0, 0 }, _localScale,
			                       sharedRects, target->vailColorspace, target->vailEotf))
				vailDropTarget(*target, 1);
		}
		else if (!window.drawScaledRects(surface, _localScale,
		                                 fromSharedMemory ? sharedRects : rects))
			return false;
	}
	else if (vail)
	{
		if (!window.drawShared(vailId, vail->width, vail->height, { 0, 0 }, { 1.0f, 1.0f },
		                       sharedRects, target->vailColorspace, target->vailEotf))
			vailDropTarget(*target, 1);
	}
	else
	{
		SDL_Point offset{ 0, 0 };
		if ((freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon) ||
		     (virtualMonitors() > 1)) &&
		    !fromSharedMemory)
			offset = { window.offsetX(), window.offsetY() };
		if (!window.drawRects(surface, offset, fromSharedMemory ? sharedRects : rects))
			return false;
	}

	return true;
}

SdlWindow* SdlContext::overlayWindow()
{
	/* RemoteApp windows are the server's, so v1 has no overlay there */
	if (_rail.enabled() || _windows.empty())
		return nullptr;
	/* The presenter does not draw the overlay, and presents on the render thread. */
	auto& window = _windows.begin()->second;
	return window.hasPresenter() ? nullptr : &window;
}

bool SdlContext::toggleOverlay()
{
	return showOverlay(!_overlay.visible());
}

bool SdlContext::showOverlay(bool on)
{
	if (!_overlay.show(on))
		return false;
	if (on || !isConnected())
		return true;

	/* hidden: present the picture once without it, with a notification if there is one */
	auto window = overlayWindow();
	if (window)
		window->updateSurface(&_overlay);
	return true;
}

bool SdlContext::updateOverlay()
{
	auto window = overlayWindow();
	if (!window || !isConnected())
		return true;

	int w = 0;
	int h = 0;
	if (!SDL_GetWindowSizeInPixels(window->window(), &w, &h))
		return true;
	if (_overlay.update(w, h, window->rendererName()))
		window->updateSurface(&_overlay);
	return true;
}

bool SdlContext::minimizeAllWindows()
{
	for (auto& w : _windows)
		w.second.minimize();
	return true;
}

int SdlContext::exitCode() const
{
	return _exitCode;
}

SDL_PixelFormat SdlContext::pixelFormat() const
{
	return _sdlPixelFormat;
}

bool SdlContext::addDisplayWindow(SDL_DisplayID id)
{
	const auto flags =
	    SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS;
	auto title = sdl::utils::windowTitle(context()->settings);
	auto w = SdlWindow::create(id, title, flags, 0, 0, desktopPresenter());
	RenderPause pause(this);
	_windows.emplace(w.id(), std::move(w));
	return true;
}

/* What /sdl-windows needs, see preConnect; fullscreen as toggled now. */
static bool sdl_can_change_windows(SdlContext* sdl)
{
	auto settings = sdl->context()->settings;
	if (!freerdp_settings_get_bool(settings, FreeRDP_UseMultimon) && !sdl->fullscreen() &&
	    !freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode) &&
	    freerdp_settings_get_bool(settings, FreeRDP_DynamicResolutionUpdate))
		return true;
	WLog_Print(sdl->getWLog(), WLOG_WARN,
	           "adding or removing windows needs /dynamic-resolution, and does not go with "
	           "/multimon, fullscreen or /app");
	return false;
}

bool SdlContext::addVirtualMonitor()
{
	if (!sdl_can_change_windows(this) || _windows.empty())
		return true;
	/* The server's limit, and the one of wwdisplay's per monitor messages. */
	auto limit = getDisplayChannelContext().maxMonitors();
	if ((limit == 0) || (limit > WWDISPLAY_MAX_MONITORS))
		limit = WWDISPLAY_MAX_MONITORS;
	if (_windows.size() >= limit)
	{
		WLog_Print(getWLog(), WLOG_WARN, "the server takes at most %" PRIu32 " monitors", limit);
		return true;
	}

	/* The size of the newest window, right of it. */
	auto last = _windows.rbegin()->second.window();
	int x = 0;
	int y = 0;
	int w = 0;
	int h = 0;
	if (!SDL_GetWindowPosition(last, &x, &y) || !SDL_GetWindowSize(last, &w, &h))
		return false;

	Uint32 flags = SDL_WINDOW_HIGH_PIXEL_DENSITY;
	if (!freerdp_settings_get_bool(context()->settings, FreeRDP_Decorations))
		flags |= SDL_WINDOW_BORDERLESS;
	const auto display = SDL_GetDisplayForWindow(last);
	auto window = SdlWindow::create(display, windowTitle(), flags, static_cast<Uint32>(w),
	                                static_cast<Uint32>(h), desktopPresenter());
	if (!window.window())
		return false;
	/* Right of it, but not past the edge of its display. */
	SDL_Rect bounds{};
	auto nx = x + w;
	if (SDL_GetDisplayUsableBounds(display, &bounds))
		nx = std::max(bounds.x, std::min(nx, bounds.x + bounds.w - w));
	std::ignore = SDL_SetWindowPosition(window.window(), nx, y);

	{
		RenderPause pause(this);
		_windows.insert({ window.id(), std::move(window) });
		_virtualMonitors = _windows.size();
		if (!updateWindowList())
			return false;
	}
	identifyMonitors();
	return setResizeable(resizeable()) && getDisplayChannelContext().addTimer();
}

bool SdlContext::removeVirtualMonitor(SDL_WindowID id)
{
	if (!sdl_can_change_windows(this))
		return true;
	if (_windows.size() < 2)
	{
		WLog_Print(getWLog(), WLOG_WARN, "not removing the last window");
		return true;
	}

	{
		RenderPause pause(this);
		if (_windows.erase(id) == 0)
			return true;
		_virtualMonitors = _windows.size();
		/* The single window layout does not set them. */
		_windows.begin()->second.setOffsetX(0);
		_windows.begin()->second.setOffsetY(0);
		if (!updateWindowList())
			return false;
	}
	/* The numbers of the windows right of it went down by one. */
	identifyMonitors();
	return getDisplayChannelContext().addTimer();
}

bool SdlContext::removeDisplayWindow(SDL_DisplayID id)
{
	RenderPause pause(this);
	for (auto it = _windows.begin(); it != _windows.end();)
	{
		if (it->second.displayIndex() == id)
			it = _windows.erase(it);
		else
			++it;
	}
	return true;
}

bool SdlContext::detectDisplays()
{
	int count = 0;
	auto display = SDL_GetDisplays(&count);
	if (!display)
	{
		WLog_Print(getWLog(), WLOG_ERROR, "SDL_GetDisplays failed: %s", SDL_GetError());
		return false;
	}
	for (int x = 0; x < count; x++)
	{
		const auto id = display[x];
		addOrUpdateDisplay(id);
	}
	SDL_free(display);

	/* The monitor setup needs at least one display. */
	if (_displays.empty())
	{
		WLog_Print(getWLog(), WLOG_ERROR, "none of the %d displays has a usable size", count);
		return false;
	}
	return true;
}

rdpMonitor SdlContext::getDisplay(SDL_DisplayID id) const
{
	return _displays.at(id);
}

std::vector<SDL_DisplayID> SdlContext::getDisplayIds() const
{
	std::vector<SDL_DisplayID> keys;
	keys.reserve(_displays.size());
	for (const auto& entry : _displays)
	{
		keys.push_back(entry.first);
	}
	return keys;
}

const SdlWindow* SdlContext::getWindowForId(SDL_WindowID id) const
{
	auto it = _windows.find(id);
	if (it == _windows.end())
		return nullptr;
	return &it->second;
}

SdlWindow* SdlContext::getWindowForId(SDL_WindowID id)
{
	auto it = _windows.find(id);
	if (it == _windows.end())
		return nullptr;
	return &it->second;
}

bool SdlContext::allWindowsHidden() const
{
	return std::all_of(_windows.begin(), _windows.end(),
	                   [](const auto& entry)
	                   {
		                   const auto flags = SDL_GetWindowFlags(entry.second.window());
		                   return (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) != 0;
	                   });
}

SdlWindow* SdlContext::getFirstWindow()
{
	if (_windows.empty())
		return nullptr;
	return &_windows.begin()->second;
}

bool SdlContext::setNotification(const std::string& message)
{
	{
		std::scoped_lock lock(_notificationLock);
		_notification = message;
	}

	return SDL_RunOnMainThread(
	    [](void* user) { static_cast<SdlContext*>(user)->updateNotification(); }, this, false);
}

void SdlContext::updateNotification()
{
	std::string message;
	{
		std::scoped_lock lock(_notificationLock);
		message = _notification;
	}

	/* Also over the session picture, where the user looks; RemoteApp windows are the
	 * server's, so there only the title shows it. */
	_overlay.setNotification(message);
	auto overlay = overlayWindow();
	if (overlay && isConnected())
		overlay->updateSurface(&_overlay);

	if (message.empty())
	{
		/* Restore the title the window had before the first notification. */
		if (_notificationWindow != 0)
		{
			auto window = SDL_GetWindowFromID(_notificationWindow);
			if (window)
				std::ignore = SDL_SetWindowTitle(window, _notificationSavedTitle.c_str());
		}
		_notificationWindow = 0;
		_notificationSavedTitle.clear();
		return;
	}

	/* Save the title only for the first notification: a following one replaces the
	 * message, the saved title stays the one to restore. */
	if (_notificationWindow == 0)
	{
		auto window = getFirstWindow();
		if (!window)
			return;

		auto sdlWindow = window->window();
		_notificationWindow = SDL_GetWindowID(sdlWindow);
		_notificationSavedTitle = SDL_GetWindowTitle(sdlWindow);
	}

	auto window = SDL_GetWindowFromID(_notificationWindow);
	if (!window)
	{
		_notificationWindow = 0;
		_notificationSavedTitle.clear();
		return;
	}

	const auto title = _notificationSavedTitle + " - " + message;
	std::ignore = SDL_SetWindowTitle(window, title.c_str());
}

std::map<SDL_WindowID, SdlWindow>& SdlContext::windows()
{
	return _windows;
}

sdlDispContext& SdlContext::getDisplayChannelContext()
{
	return _disp;
}

sdlInput& SdlContext::getInputChannelContext()
{
	return _input;
}

sdlClip& SdlContext::getClipboardChannelContext()
{
	return _clip;
}

SdlRail& SdlContext::getRailChannelContext()
{
	return _rail;
}

SdlConnectionDialogWrapper& SdlContext::getDialog()
{
	return _dialog;
}

wLog* SdlContext::getWLog()
{
	return _log;
}

bool SdlContext::moveMouseTo(const SDL_FPoint& pos)
{
	auto window = SDL_GetMouseFocus();
	if (!window)
		return true;

	const auto id = SDL_GetWindowID(window);
	const auto spos = pixelToScreen(id, pos);
#if defined(_WIN32)
	if (sdl::win32::touchpad::moveCursor(window, spos.x, spos.y))
		return true;
#endif
	/* In relative mode the warp only sets where SDL puts the cursor on release. */
	SDL_WarpMouseInWindow(window, spos.x, spos.y);
	/* In relative mode the cursor is only for show: held where the server's pointer is. */
	if (grabMouse())
	{
		const SDL_Rect r{ static_cast<int>(spos.x), static_cast<int>(spos.y), 1, 1 };
		std::ignore = SDL_SetWindowMouseRect(window, &r);
	}
	return true;
}

static bool onWindowEdge(SDL_WindowID id, float x, float y)
{
	int w = 0;
	int h = 0;
	auto* window = SDL_GetWindowFromID(id);
	if (!window || !SDL_GetWindowSize(window, &w, &h))
		return false;
	return (x <= 0.0f) || (y <= 0.0f) || (x >= static_cast<float>(w - 1)) ||
	       (y >= static_cast<float>(h - 1));
}

bool SdlContext::handleEvent(const SDL_MouseMotionEvent& ev)
{
	SDL_Event copy{};
	copy.motion = ev;
	/* SDL follows a release outside the window with a motion clamped to its edge: drop it. */
	if (_rail.enabled() && (ev.state == 0) && (ev.windowID == _lastRelease.window) &&
	    (ev.timestamp - _lastRelease.time < SDL_MS_TO_NS(2)) &&
	    onWindowEdge(ev.windowID, ev.x, ev.y))
		return true;
	/* WM owns the drag (#12447); backstop: button released but button-up swallowed by grab. */
	if (_rail.enabled() && _rail.suppressServerMotion(ev.windowID))
	{
		if (!(SDL_GetGlobalMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK))
			_rail.completeLocalMoveIfPending();
		return true;
	}
	SDL_FPoint pos{};
	SDL_FPoint delta{ ev.xrel, ev.yrel };
	if (!screenToRdp(ev.windowID, { ev.x, ev.y }, pos, &delta))
		return true; /* Event for an untracked window (e.g. closed dialog) */
	copy.motion.x = pos.x;
	copy.motion.y = pos.y;
	copy.motion.xrel = delta.x;
	copy.motion.yrel = delta.y;

	if (_rail.enabled() && _rail.ownsWindow(ev.windowID))
	{
		_lastMotion = { ev.windowID, { ev.x, ev.y }, pos, _rail.pointerEpoch() };
		_rail.noteServerPointer(pos.x, pos.y);
	}
	return SdlTouch::handleEvent(this, copy.motion);
}

bool SdlContext::handleEvent(const SDL_MouseWheelEvent& ev)
{
	SDL_Event copy{};
	copy.wheel = ev;
	SDL_FPoint pos{};
	if (!screenToRdp(ev.windowID, { ev.mouse_x, ev.mouse_y }, pos))
		return true;
	copy.wheel.mouse_x = pos.x;
	copy.wheel.mouse_y = pos.y;
	return SdlTouch::handleEvent(this, copy.wheel);
}

bool SdlContext::handleEvent(const SDL_WindowEvent& ev)
{
	if (!getDisplayChannelContext().handleEvent(ev))
		return false;

	auto window = getWindowForId(ev.windowID);
	if (!window)
	{
		/* RAIL windows aren't in _windows; handle their events here. */
		if (_rail.enabled() && _rail.ownsWindow(ev.windowID))
		{
			switch (ev.type)
			{
				case SDL_EVENT_WINDOW_MOUSE_ENTER:
					/* Re-enter fires on move-grab end. */
					if (!(SDL_GetGlobalMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK))
						_rail.completeLocalMoveIfPending(); /* X11 */
					_rail.completeWaylandResize();          /* Wayland: compositor grab ended */
					/* Restore the cursor or the pointer stays hidden over RemoteApp windows. */
					return restoreCursor();
				case SDL_EVENT_WINDOW_MOUSE_LEAVE:
					/* Compositor took the pointer for the pending Wayland resize grab. */
					_rail.noteResizeGrab(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_EXPOSED:
					/* Force repaint for exposed windows; skip during local drag to avoid redundant
					 * frames. */
					if (!_rail.dragActive(ev.windowID))
						_rail.invalidateWindow(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_MAXIMIZED:
					/* Maximize must complete move first. */
					_rail.completeLocalMoveIfPending();
					_rail.handleMaximized(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_MINIMIZED:
					_rail.handleMinimized(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_RESTORED:
					_rail.handleRestored(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
					/* Send SC_CLOSE, don't abort the session. */
					_rail.handleClose(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_FOCUS_GAINED:
					_rail.handleFocus(ev.windowID, true);
					return true;
				case SDL_EVENT_WINDOW_FOCUS_LOST:
					_rail.handleFocus(ev.windowID, false);
					return true;
				case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
					_rail.handleDisplayChanged(ev.windowID, static_cast<SDL_DisplayID>(ev.data1));
					return true;
				case SDL_EVENT_WINDOW_MOVED:
					_rail.notePopupMoved(ev.windowID);
					if (!_rail.dragActive(ev.windowID))
						_rail.syncGeometry(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
					/* No server frame during the drag: repaint synchronously each configure step;
					 * also report the new size to catch a compositor snap/tile. */
					_rail.noteDragResize(ev.windowID, ev.data1, ev.data2);
					_rail.syncGeometry(ev.windowID);
					_rail.noteResizeGrab(ev.windowID);
					std::ignore = drawToWindows({});
					return true;
				default:
					break;
			}
		}
		return true;
	}

	{
		const auto& r = window->rect();
		const auto& b = window->bounds();
		const auto& scale = window->scale();
		const auto& orientation = window->orientation();
		SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION,
		             "%s: [%u] %dx%d-%dx%d {%dx%d-%dx%d}{scale=%f,orientation=%s}",
		             sdl::utils::toString(ev.type).c_str(), ev.windowID, r.x, r.y, r.w, r.h, b.x,
		             b.y, b.w, b.h, static_cast<double>(scale),
		             sdl::utils::toString(orientation).c_str());
	}

	switch (ev.type)
	{
		case SDL_EVENT_WINDOW_MOUSE_ENTER:
			setCursorInside(true);
			return restoreCursor();
		case SDL_EVENT_WINDOW_MOUSE_LEAVE:
			setCursorInside(false);
			break;
		case SDL_EVENT_WINDOW_FOCUS_LOST:
#if defined(_WIN32)
			sdl::win32::touchpad::cancelGesture();
#endif
			break;
		case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
			if (!resizeToScale(window))
				return false;
			updateWindowInfo();
			if (isConnected() && usesRenderThread())
				requestRedraw();
			else if (isConnected())
			{
				if (!window->fill())
					return false;
				if (!drawToWindow(*window))
					return false;
				if (!restoreCursor())
					return false;
			}
			break;
		case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
			if (!resizeToScale(window))
				return false;
			if (usesRenderThread())
				requestRedraw();
			else
			{
				if (!window->fill())
					return false;
				if (!drawToWindow(*window))
					return false;
			}
			if (!restoreCursor())
				return false;
			updateWindowInfo();
			break;
		case SDL_EVENT_WINDOW_MOVED:
		{
			auto r = window->rect();
			auto id = window->id();
			SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "%u: %dx%d-%dx%d", id, r.x, r.y, r.w, r.h);
		}
		break;
		case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
		{
			SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "Window closed, terminating RDP session...");
			std::ignore = abortConnect();
		}
		break;
		default:
			break;
	}
	return true;
}

bool SdlContext::handleEvent(const SDL_DisplayEvent& ev)
{
	if (!getDisplayChannelContext().handleEvent(ev))
		return false;
#if SDL_VERSION_ATLEAST(3, 3, 2)
	if (ev.type == SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED)
		_rail.noteUsableBoundsChanged(ev.displayID);
#endif

	if ((ev.type == SDL_EVENT_DISPLAY_ADDED) || (ev.type == SDL_EVENT_DISPLAY_REMOVED))
		_rail.noteDisplaysChanged();

	switch (ev.type)
	{
		case SDL_EVENT_DISPLAY_REMOVED: // Can't show details for this one...
			break;
		default:
		{
			SDL_Rect r = {};
			if (!SDL_GetDisplayBounds(ev.displayID, &r))
				return false;
			const auto name = SDL_GetDisplayName(ev.displayID);
			if (!name)
				return false;
			const auto orientation = SDL_GetCurrentDisplayOrientation(ev.displayID);
			const auto scale = SDL_GetDisplayContentScale(ev.displayID);
			const auto mode = SDL_GetCurrentDisplayMode(ev.displayID);
			if (!mode)
				return false;

			SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION,
			             "%s: [%u, %s] %dx%d-%dx%d {orientation=%s, scale=%f}%s",
			             sdl::utils::toString(ev.type).c_str(), ev.displayID, name, r.x, r.y, r.w,
			             r.h, sdl::utils::toString(orientation).c_str(), static_cast<double>(scale),
			             sdl::utils::toString(mode).c_str());
		}
		break;
	}
	return true;
}

bool SdlContext::handleEvent(const SDL_MouseButtonEvent& ev)
{
	SDL_Event copy = {};
	copy.button = ev;
	if (_rail.enabled())
	{
		/* Suppress X11 raw button during WM op. */
		const bool suppress = _rail.dragActive(ev.windowID);
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP)
			_rail.completeLocalMoveIfPending();
		/* Backstop for a Wayland resize whose MOUSE_ENTER completion never arrived; a fresh press
		 * proves the old grab is over, so a no-op click grab is cancelled here too. */
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
			_rail.completeWaylandResize(true);
		/* activate the clicked window before forwarding, so the click routes to it. */
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
			_rail.ensureActive(ev.windowID);
		if (suppress)
			return true;
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP)
		{
			_lastRelease = { ev.windowID, ev.timestamp };
		}
	}

	SDL_FPoint pos{};
	if (!screenToRdp(ev.windowID, { ev.x, ev.y }, pos))
		return true;
	copy.button.x = pos.x;
	copy.button.y = pos.y;

	if (_rail.enabled() && _rail.ownsWindow(ev.windowID))
	{
		/* The window may have moved since the last motion: keep the server's position. */
		if ((ev.windowID == _lastMotion.window) && (_lastMotion.epoch == _rail.pointerEpoch()) &&
		    (fabsf(ev.x - _lastMotion.local.x) < FLT_EPSILON) &&
		    (fabsf(ev.y - _lastMotion.local.y) < FLT_EPSILON))
		{
			copy.button.x = _lastMotion.server.x;
			copy.button.y = _lastMotion.server.y;
		}
		/* Record the forwarded left press: it is the anchor of any server modal move/size
		 * loop this press starts (the loop moves the window by release - anchor). */
		if ((ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) && (ev.button == SDL_BUTTON_LEFT))
			_rail.noteLeftPress(copy.button.x, copy.button.y);
	}
	return SdlTouch::handleEvent(this, copy.button);
}

bool SdlContext::handlePenEvent(const SDL_Event& ev)
{
	if (!SdlPen::available(this))
		return true;
	/* Same mapping as the mouse, so it covers desktop and RemoteApp windows. */
	SDL_FPoint pos{};
	if (!screenToRdp(ev.pmotion.windowID, { ev.pmotion.x, ev.pmotion.y }, pos))
		return true;
	return _pen.handleEvent(this, ev, pos);
}

bool SdlContext::handleEvent(const SDL_TouchFingerEvent& ev)
{
	/* SDL also reports the pen as a finger. Drop that when it is sent as a pen. */
	if ((ev.touchID == SDL_PEN_TOUCHID) && SdlPen::available(this))
		return true;
	if (!getWindowForId(ev.windowID))
		return true;
	/* Finger positions are normalized to the window size in points. */
	int w = 0;
	int h = 0;
	if (!SDL_GetWindowSize(SDL_GetWindowFromID(ev.windowID), &w, &h))
		return true;
	const auto fw = static_cast<float>(w);
	const auto fh = static_cast<float>(h);
	SDL_FPoint pos{};
	SDL_FPoint delta{ ev.dx * fw, ev.dy * fh };
	if (!screenToRdp(ev.windowID, { ev.x * fw, ev.y * fh }, pos, &delta))
		return true;
	SDL_Event copy{};
	copy.tfinger = ev;
	copy.tfinger.x = pos.x;
	copy.tfinger.y = pos.y;
	copy.tfinger.dx = delta.x;
	copy.tfinger.dy = delta.y;
	return SdlTouch::handleEvent(this, copy.tfinger);
}

void SdlContext::addOrUpdateDisplay(SDL_DisplayID id)
{
	auto monitor = SdlWindow::query(id, false);
	if ((monitor.width <= 0) || (monitor.height <= 0))
	{
		WLog_Print(getWLog(), WLOG_WARN, "display %" PRIu32 " has no usable size, skipped", id);
		return;
	}
	_displays.emplace(id, monitor);

	/* The logical bounds and the primary are read here, on the thread SDL display functions
	 * must be called from; updateDisplayOffsets() also runs when the selection is set during
	 * connect, on another thread. */
	_displayBounds.clear();
	for (const auto& entry : _displays)
	{
		SDL_Rect bounds{};
		std::ignore = SDL_GetDisplayBounds(entry.first, &bounds);
		_displayBounds.emplace(entry.first, bounds);
	}
	_primaryDisplay = SDL_GetPrimaryDisplay();
	updateDisplayOffsets();
	updateMonitorDataFromOffsets();
}

void SdlContext::updateDisplayOffsets()
{
	/* Update actual display rectangles from the logical display bounds and the known pixel
	 * width and height of each display. */
	_offsets.clear();
	for (const auto& entry : _displays)
	{
		SDL_Rect bounds{};
		const auto found = _displayBounds.find(entry.first);
		if (found != _displayBounds.end())
			bounds = found->second;

		SDL_Rect pixel{};
		pixel.w = entry.second.width;
		pixel.h = entry.second.height;
		_offsets.emplace(entry.first, std::pair{ bounds, pixel });
	}

	if (_offsets.empty())
		return;
	sdl_display_offsets::update(_offsets, _primaryDisplay, _monitorIds);
	for (auto& entry : _displays)
	{
		const auto& pixel = _offsets.at(entry.first).second;
		entry.second.x = pixel.x;
		entry.second.y = pixel.y;
	}
}

void SdlContext::deleteDisplay(SDL_DisplayID id)
{
	_displays.erase(id);
}

SDL_FPoint SdlContext::applyLocalScaling(const SDL_FPoint& val) const
{
	if (!useLocalScale())
		return val;

	auto rval = val;
	rval.x *= _localScale.x;
	rval.y *= _localScale.y;
	return rval;
}

bool SdlContext::screenToRdp(SDL_WindowID id, const SDL_FPoint& pos, SDL_FPoint& rpos,
                             SDL_FPoint* delta)
{
	const auto origin = inputOrigin();
	std::optional<size_t> source;
	const auto windows = inputWindows(id, origin, source);
	if (!source)
		return false;
	const SDL_FPoint local = _rail.enabled() ? _rail.hitPosition(id, pos) : pos;
	const auto mapped = sdl_window_to_input(windows, *source, local, origin);
	if (!mapped)
		return false;
	rpos = *mapped;
	if (delta)
		*delta = sdl_window_delta_to_input(windows.at(*source), *delta);
	return true;
}

SDL_Point SdlContext::inputOrigin() const
{
	auto settings = context()->settings;
	const auto count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
	std::vector<SDL_Rect> layout;
	layout.reserve(count);
	for (UINT32 x = 0; x < count; x++)
	{
		const auto* monitor = static_cast<const rdpMonitor*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));
		if (monitor)
			layout.push_back({ monitor->x, monitor->y, monitor->width, monitor->height });
	}
	return sdl_layout_input_origin(layout);
}

SdlInputWindow SdlContext::inputWindowGeometry(SDL_Window* window, SDL_Renderer* renderer)
{
	SdlInputWindow input{};
	if (!window)
		return input;

	/* Wayland cannot report window positions; such windows keep their own mapping. */
	if (!sdl::utils::isWaylandDriver())
	{
		SDL_Rect bounds{};
		if (SDL_GetWindowPosition(window, &bounds.x, &bounds.y) &&
		    SDL_GetWindowSize(window, &bounds.w, &bounds.h))
			input.local = bounds;
	}

	/* Without a renderer, positions are used as they are. */
	if (renderer)
		input.density = SDL_GetWindowPixelDensity(window);
	return input;
}

std::vector<SdlInputWindow> SdlContext::inputWindows(SDL_WindowID id, const SDL_Point& origin,
                                                     std::optional<size_t>& source)
{
	source.reset();
	std::vector<SdlInputWindow> windows;
	windows.reserve(_windows.size());

	const auto multimon = freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon) ||
	                      (virtualMonitors() > 1);
	for (auto& entry : _windows)
	{
		auto& window = entry.second;
		const auto isSource = (entry.first == id);
		/* The RemoteApp desktop window is hidden unless needed. */
		if (!isSource && ((SDL_GetWindowFlags(window.window()) & SDL_WINDOW_HIDDEN) != 0))
			continue;

		auto input = inputWindowGeometry(window.window(), window.renderer());
		/* The presenter draws in window pixels, and window coordinates are pixels
		 * on Windows, so only the local scale is left to undo. */
		if ((window.renderer() || window.hasPresenter()) && useLocalScale())
			input.scale = _localScale;
		/* Without /multimon or /sdl-windows the single window is the only 'monitor': it shows the
		 * whole desktop, from the layout origin. */
		input.layout = multimon ? window.layoutPosition() : origin;
		if (isSource)
			source = windows.size();
		windows.push_back(input);
	}

	_rail.inputWindows(id, windows, source);
	return windows;
}

SDL_FPoint SdlContext::pixelToScreen(SDL_WindowID id, const SDL_FPoint& pos)
{
	auto w = getWindowForId(id);
	if (!w)
	{
		if (_rail.enabled() && _rail.ownsWindow(id))
			return pos;
		return {};
	}

	if (w->hasPresenter())
		return applyLocalScaling(pos);

	/* Ignore errors here, sometimes SDL has no renderer */
	auto renderer = w->renderer();
	if (!renderer)
		return pos;

	SDL_FPoint rpos{};
	if (!SDL_RenderCoordinatesToWindow(renderer, pos.x, pos.y, &rpos.x, &rpos.y))
		return {};
	return applyLocalScaling(rpos);
}

SDL_FRect SdlContext::pixelToScreen(SDL_WindowID id, const SDL_FRect& pos, bool round)
{
	const auto fpos = pixelToScreen(id, SDL_FPoint{ pos.x, pos.y });
	const auto size = pixelToScreen(id, SDL_FPoint{ pos.w, pos.h });
	SDL_FRect r{ fpos.x, fpos.y, size.x, size.y };
	if (round)
	{
		r.w = std::ceil(r.w);
		r.h = std::ceil(r.h);
		r.x = std::floor(r.x);
		r.y = std::floor(r.y);
	}
	return r;
}

bool SdlContext::handleEvent(const SDL_Event& ev)
{
	if ((ev.type >= SDL_EVENT_DISPLAY_FIRST) && (ev.type <= SDL_EVENT_DISPLAY_LAST))
	{
		const auto& dev = ev.display;
		return handleEvent(dev);
	}
	if ((ev.type >= SDL_EVENT_WINDOW_FIRST) && (ev.type <= SDL_EVENT_WINDOW_LAST))
	{
		const auto& wev = ev.window;
		return handleEvent(wev);
	}
	switch (ev.type)
	{
		case SDL_EVENT_RENDER_TARGETS_RESET:
		case SDL_EVENT_RENDER_DEVICE_RESET:
		case SDL_EVENT_WILL_ENTER_FOREGROUND:
			return redraw();
		default:
			break;
	}

	if (!isConnected())
		return true;

#if defined(_WIN32)
	if (sdl::win32::touchpad::dropsMouseEvent(ev))
		return true;
#endif

	switch (ev.type)
	{
		case SDL_EVENT_FINGER_DOWN:
		case SDL_EVENT_FINGER_UP:
		case SDL_EVENT_FINGER_MOTION:
		{
			const auto& cev = ev.tfinger;
			if (!handleEvent(cev))
				return false;

			/* SDL queues all fingers of one WM_TOUCH message, and the touchpad
			 * code all fingers of one report, in one go: when no finger event
			 * is left, the frame is complete. Send it now instead of by RDPEI's
			 * 20 ms timer. */
			auto rdpei = common()->rdpei;
			if (rdpei && rdpei->FlushTouch &&
			    !SDL_HasEvents(SDL_EVENT_FINGER_DOWN, SDL_EVENT_FINGER_CANCELED) &&
			    (rdpei->FlushTouch(rdpei) != CHANNEL_RC_OK))
				WLog_Print(getWLog(), WLOG_WARN, "sending a touch frame failed");
			return true;
		}
		case SDL_EVENT_PEN_DOWN:
		case SDL_EVENT_PEN_UP:
		case SDL_EVENT_PEN_MOTION:
		case SDL_EVENT_PEN_BUTTON_DOWN:
		case SDL_EVENT_PEN_BUTTON_UP:
		case SDL_EVENT_PEN_AXIS:
			return handlePenEvent(ev);
		case SDL_EVENT_PEN_PROXIMITY_OUT:
			/* Without this the server keeps the pen hovering and it fights with the mouse. */
			if (!SdlPen::available(this))
				return true;
			return sdl::utils::inputSent(context(), getWLog(),
			                             freerdp_client_pen_cancel_all(common()), "pen");
		case SDL_EVENT_MOUSE_MOTION:

		{
			const auto& cev = ev.motion;
			return handleEvent(cev);
		}
		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP:
		{
			const auto& cev = ev.button;
			return handleEvent(cev);
		}
		case SDL_EVENT_MOUSE_WHEEL:
		{
			const auto& cev = ev.wheel;
			return handleEvent(cev);
		}
		case SDL_EVENT_CLIPBOARD_UPDATE:
		{
			const auto& cev = ev.clipboard;
			return getClipboardChannelContext().handleEvent(cev);
		}
		case SDL_EVENT_KEY_DOWN:
		case SDL_EVENT_KEY_UP:
		{
			const auto& cev = ev.key;
			return getInputChannelContext().handleEvent(cev);
		}
		default:
			return true;
	}
}

bool SdlContext::touchpadGestures() const
{
	return _touchpadGestures || _touchpadRaw;
}

bool SdlContext::touchpadRaw() const
{
	return _touchpadRaw;
}

size_t SdlContext::virtualMonitors() const
{
	return _virtualMonitors;
}

COMMAND_LINE_ARGUMENT_A* SdlContext::args()
{
	return _args.data();
}

size_t SdlContext::argsCount() const
{
	if (_args.size() <= 1)
		return 0;
	return _args.size() - 1;
}

int SdlContext::argumentHandler(const COMMAND_LINE_ARGUMENT_A* arg, void* custom)
{
	auto sdl = static_cast<SdlContext*>(custom);
	if (!sdl)
		return -1;

	if (arg->Name)
	{
		if (strcmp(arg->Name, sdl_allow_screensaver) == 0)
		{
			sdl->_allowScreenSaver = (arg->Value != nullptr);
			if (arg->Value != nullptr)
			{
				if (!SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1"))
				{
					SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
					             "SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER) failed with %s",
					             SDL_GetError());
					return -2;
				}
			}
		}
		else if (strcmp(arg->Name, sdl_connection_dialog) == 0)
			sdl->_connectionDialog = (arg->Value != nullptr);
		else if (strcmp(arg->Name, sdl_info) == 0)
		{
			if (!sdl->_overlay.show(arg->Value != nullptr))
				return -2;
		}
		else if (strcmp(arg->Name, sdl_show_damage) == 0)
		{
			SdlWindow::setShowDamage(arg->Value != nullptr);
		}
		else if (strcmp(arg->Name, sdl_stats_log) == 0)
		{
			if (!arg->Value || !SdlWindow::setStatsLog(arg->Value))
			{
				WLog_ERR(CLIENT_TAG("SDL"), "/%s: can't open '%s'", sdl_stats_log,
				         arg->Value ? arg->Value : "");
				return -2;
			}
		}
		else if (strcmp(arg->Name, sdl_render_driver) == 0)
		{
			if (!arg->Value || !SDL_SetHint(SDL_HINT_RENDER_DRIVER, arg->Value))
				return -2;
		}
		else if (strcmp(arg->Name, stop_after_seconds) == 0)
		{
			const auto secs = arg->Value ? strtof(arg->Value, nullptr) : 0.0f;
			if (secs <= 0.0f)
				return -2;
			sdl->_stopAfterNS = static_cast<Uint64>(secs * 1e9f);
		}
		else if (strcmp(arg->Name, sdl_presenter) == 0)
		{
			SdlWindow::setPresenter(arg->Value != nullptr);
		}
		else if (strcmp(arg->Name, sdl_zero_copy) == 0)
		{
			SdlWindow::setZeroCopy(arg->Value != nullptr);
		}
		else if (strcmp(arg->Name, sdl_vail) == 0)
		{
			sdl->_vailWanted = (arg->Value != nullptr);
		}
		else if (strcmp(arg->Name, sdl_no_vsync) == 0)
		{
			SdlWindow::setVSync(arg->Value == nullptr);
		}
		else if (strcmp(arg->Name, sdl_touchpad_gestures) == 0)
		{
			sdl->_touchpadGestures = arg->Value != nullptr;
		}
		else if (strcmp(arg->Name, sdl_windows) == 0)
		{
			const auto count = arg->Value ? strtoul(arg->Value, nullptr, 10) : 0;
			if ((count < 1) || (count > WWDISPLAY_MAX_MONITORS))
			{
				WLog_ERR(CLIENT_TAG("SDL"), "Invalid /%s value '%s', expected 1 to %d", sdl_windows,
				         arg->Value ? arg->Value : "", WWDISPLAY_MAX_MONITORS);
				return -2;
			}
			sdl->_virtualMonitors = count;
		}
		else if (strcmp(arg->Name, sdl_touchpad_raw) == 0)
		{
			sdl->_touchpadRaw = arg->Value != nullptr;
		}
		else if (strcmp(arg->Name, sdl_draw_cursor) == 0)
		{
			sdl->_drawCursorWanted = arg->Value != nullptr;
		}
		else if (strcmp(arg->Name, hotkey_mod) == 0)
		{
			if (!arg->Value || !sdl->_input.setHotkeyModifiers(arg->Value))
			{
				WLog_ERR(CLIENT_TAG("SDL"),
				         "Invalid /%s value '%s', expected keys like lctrl+lalt from lctrl, "
				         "rctrl, lshift, rshift, lalt, ralt, lwin, rwin",
				         hotkey_mod, arg->Value ? arg->Value : "");
				return -2;
			}
		}
		else if (strcmp(arg->Name, sdl_show_stats) == 0)
		{
			/* The value is optional and doubles as the text scale, so a plain
			 * /sdl-show-stats keeps the default. */
			float scale = 0.0f;
			if (arg->Value != nullptr)
			{
				const auto val = strtof(arg->Value, nullptr);
				if (val <= 0.0f)
				{
					WLog_ERR(CLIENT_TAG("SDL"), "Invalid /%s value '%s', expected a scale > 0",
					         sdl_show_stats, arg->Value);
					return -2;
				}
				scale = val;
			}
			SdlWindow::setShowStats(true, scale);
		}
	}
	return 0;
}

void SdlContext::applyMonitorScaleOverride(rdpMonitor& monitor) const
{
	freerdp_client_apply_monitor_scale(context()->settings, &monitor);
}

/* RAIL draws the desktop surface into its own windows on the SDL thread and
 * hides the desktop windows, so there the SDL renderer stays. */
bool SdlContext::desktopPresenter() const
{
	return SdlWindow::presenterEnabled() &&
	       !freerdp_settings_get_bool(context()->settings, FreeRDP_RemoteApplicationMode);
}

bool SdlContext::usesRenderThread() const
{
	return _renderActive;
}

void SdlContext::requestRedraw()
{
#if defined(_WIN32)
	_renderRedraw = true;
	if (_renderWake)
		(void)SetEvent(_renderWake);
#endif
}

void SdlContext::startRenderThread()
{
#if defined(_WIN32)
	if (_renderThread.joinable() || _windows.empty())
		return;
	for (const auto& window : _windows)
	{
		if (!window.second.hasPresenter())
			return;
	}

	if (!_renderWake)
		_renderWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	if (!_renderWake)
		return;

	_renderStop = false;
	/* Anything queued before the thread existed went to the SDL thread, which
	 * won't draw to these windows. */
	_renderRedraw = true;
	/* The windows may be new: they get the drawn cursor again. */
	_drawnCursorApplied = _drawnCursorImageApplied = ~0ull;
	_renderThread = std::thread(&SdlContext::renderThreadMain, this);
	_renderActive = true;
	(void)SetEvent(_renderWake);
#endif
}

void SdlContext::stopRenderThread()
{
#if defined(_WIN32)
	if (!_renderThread.joinable())
		return;
	/* Updates queued from here on go to the SDL thread again, which may draw
	 * to the windows once this thread is gone. */
	_renderActive = false;
	_renderStop = true;
	(void)SetEvent(_renderWake);
	_renderThread.join();
#endif
}

void SdlContext::renderThreadMain()
{
#if defined(_WIN32)
	std::vector<HANDLE> handles;
	std::vector<SdlWindow*> waiting;
	/* Uploads happened whose superseded gfxredir buffers are not acked yet,
	 * because a zero copy may still be reading them. */
	bool ackOwed = false;
	/* When a drawn cursor's change presents without a frame, ~0 for never. */
	Uint64 cursorNextNs = ~0ull;
	const auto copiesPending = [this]
	{
		for (auto& window : _windows)
		{
			if (window.second.copyPending())
				return true;
		}
		return false;
	};
	const auto ackIfCopied = [&]
	{
		if (!ackOwed || copiesPending())
			return;
		ackOwed = false;
		const auto ackStart = SDL_GetTicksNS();
		gfxRedirCompletePresent();
		const auto ackNs = SDL_GetTicksNS() - ackStart;
		for (auto& window : _windows)
			window.second.addAckStat(ackNs);
	};

	while (!_renderStop)
	{
		/* Sleep until there is something to upload or, for windows with a
		 * frame uploaded, until their swap chain takes it. Waiting on both is
		 * what lets a newer frame replace one that is still waiting. */
		handles.clear();
		waiting.clear();
		handles.push_back(_renderWake);
		for (auto& window : _windows)
		{
			auto& w = window.second;
			/* No handle while the presenter has lost its device. */
			if (w.presentPending() && !w.hasPresentSlot() && w.presentHandle() &&
			    (handles.size() < MAXIMUM_WAIT_OBJECTS))
			{
				handles.push_back(w.presentHandle());
				waiting.push_back(&w);
			}
		}
		/* After the present handles, so their indices stay as they are. Not
		 * only while the copy is pending: if it finished since ackIfCopied()
		 * looked, its event is set and is what gets the ack out now. */
		for (auto& window : _windows)
		{
			auto& w = window.second;
			if (ackOwed && w.copyHandle() && (handles.size() < MAXIMUM_WAIT_OBJECTS))
				handles.push_back(w.copyHandle());
		}

		/* A cursor change waiting for its frame presents alone at its deadline. */
		DWORD timeoutMs = 1000;
		if (cursorNextNs != ~0ull)
		{
			const auto now = SDL_GetTicksNS();
			const auto leftNs = (cursorNextNs > now) ? cursorNextNs - now : 0;
			timeoutMs = static_cast<DWORD>(std::min<Uint64>(1000, (leftNs + 999999) / 1000000));
		}
		const auto rc = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(),
		                                       FALSE, timeoutMs);
		if (_renderStop)
			break;
		if ((rc > WAIT_OBJECT_0) && (rc < WAIT_OBJECT_0 + 1 + waiting.size()))
			waiting[rc - WAIT_OBJECT_0 - 1]->presentSlot();
		else if (rc == WAIT_FAILED)
		{
			WLog_Print(getWLog(), WLOG_ERROR, "render thread: wait failed, error %" PRIu32,
			           static_cast<UINT32>(GetLastError()));
			Sleep(100);
		}

		/* Not only when the wake event fired: it is cheap to look, and a frame
		 * queued while a swap chain was signalled should not wait a round. */
		const auto redraw = _renderRedraw.exchange(false);
		const auto rects = popAll();
		if ((redraw || !rects.empty()) && isConnected())
		{
			/* A redraw is a full upload, which covers the queued rects. */
			static const std::vector<SDL_Rect> everything;
			bool ok = true;
			for (auto& window : _windows)
			{
				if (!uploadToWindow(window.second, redraw ? everything : rects))
					ok = false;
			}
			if (!ok)
				WLog_Print(getWLog(), WLOG_ERROR, "render thread: upload failed");

			/* The uploads were the last read of the superseded gfxredir
			 * buffers, so hand them back before waiting for the display:
			 * now, or once the zero copies are done. */
			ackOwed = true;
		}
		ackIfCopied();

		cursorNextNs = ~0ull;
		applyDrawnCursor(SDL_GetTicksNS(), cursorNextNs);

		for (auto& window : _windows)
		{
			auto& w = window.second;
			if (!w.presentPending())
				continue;
			auto handle = static_cast<HANDLE>(w.presentHandle());
			if (!w.hasPresentSlot() &&
			    (!handle || (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0)))
				w.presentSlot();
			if (w.hasPresentSlot())
				w.updateSurface();
			if (w.takeRedrawRequest())
			{
				_renderRedraw = true;
				(void)SetEvent(_renderWake);
			}
		}
	}
#endif
}

bool SdlContext::stopTimeReached() const
{
	return (_stopAfterNS != 0) && (SDL_GetTicksNS() >= _stopAfterNS);
}

CriticalSection& SdlContext::lock()
{
	return _critical;
}

std::vector<rdpPointer*>& SdlContext::pointers()
{
	return _valid_pointers;
}

bool SdlContext::contains(const rdpPointer* ptr) const
{
	for (const auto& cur : _valid_pointers)
	{
		if (cur == ptr)
			return true;
	}
	return false;
}

bool SdlContext::credentialsRead() const
{
	return _credentialsRead;
}

void SdlContext::setCredentialsRead()
{
	_credentialsRead = true;
}

SdlWheelAxis& SdlContext::wheelAxis(bool horizontal)
{
	return horizontal ? _wheelX : _wheelY;
}

bool SdlContext::resizeToScale(SdlWindow* window)
{
	if (freerdp_settings_get_bool(context()->settings, FreeRDP_SmartSizing))
		return true;
	if (!useLocalScale())
		return true;
	if (!window)
		return false;
	return window->resizeToScale();
}

bool SdlContext::useLocalScale() const
{
	const auto ssize = freerdp_settings_get_bool(context()->settings, FreeRDP_SmartSizing);
	if (ssize)
		return true;
	const auto dynResize =
	    freerdp_settings_get_bool(context()->settings, FreeRDP_DynamicResolutionUpdate);
	const auto fs = freerdp_settings_get_bool(context()->settings, FreeRDP_Fullscreen);
	const auto multimon = freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon);
	return !dynResize && !fs && !multimon;
}

/* GFXREDIR_BUFFER_PIXEL_FORMAT_* -> SDL. "ARGB_8888" names the DWORD, so the
 * bytes are B,G,R,A on little endian, which SDL calls BGRA32. */
static SDL_PixelFormat gfxRedirPixelFormat(UINT32 format)
{
	switch (format)
	{
		case GFXREDIR_BUFFER_PIXEL_FORMAT_ARGB_8888:
			return SDL_PIXELFORMAT_BGRA32;
		case GFXREDIR_BUFFER_PIXEL_FORMAT_XRGB_8888:
			return SDL_PIXELFORMAT_BGRX32;
		case WW_GFXREDIR_FORMAT_2101010_PQ_2020:
		case WW_GFXREDIR_FORMAT_2101010_G22_2020:
			return SDL_PIXELFORMAT_ABGR2101010;
		default:
			return SDL_PIXELFORMAT_UNKNOWN;
	}
}

bool SdlContext::gfxRedirQueuePresent(GfxRedirClientContext* redir,
                                      const GFXREDIR_PRESENT_BUFFER_PDU* present)
{
	WINPR_ASSERT(redir);
	WINPR_ASSERT(present);

	GFXREDIR_BUFFER_MAPPING mapping = {};
	if (!redir->GetBufferMapping(redir, present->bufferId, &mapping))
		return false; /* already logged by the channel */

	const auto format = gfxRedirPixelFormat(mapping.format);
	if (format == SDL_PIXELFORMAT_UNKNOWN)
	{
		WLog_Print(getWLog(), WLOG_ERROR, "gfxredir: unsupported pixel format %" PRIu32,
		           mapping.format);
		return false;
	}

	const auto width = static_cast<int>(mapping.width);
	const auto height = static_cast<int>(mapping.height);
	const auto stride = static_cast<int>(mapping.stride);

	std::unique_lock lock(_critical);

	/* One cached surface per bufferId. SDL_CreateSurfaceFrom does not copy, it
	 * just wraps the pointer, so this only has to be redone when the server
	 * hands us different memory for the same id. */
	auto& buffer = _gfxRedirBuffers[present->bufferId];
	if (!buffer.surface || (buffer.data != mapping.data) || (buffer.width != width) ||
	    (buffer.height != height) || (buffer.stride != stride) || (buffer.format != format) ||
	    (buffer.poolSerial != mapping.poolSerial) || (buffer.poolId != mapping.poolId))
	{
		buffer.surface = SDLSurfacePtr(
		    SDL_CreateSurfaceFrom(width, height, format, const_cast<void*>(mapping.data), stride),
		    SDL_DestroySurface);
		if (!buffer.surface)
		{
			WLog_Print(getWLog(), WLOG_ERROR, "gfxredir: SDL_CreateSurfaceFrom failed: %s",
			           SDL_GetError());
			_gfxRedirBuffers.erase(present->bufferId);
			return false;
		}

		SDL_SetSurfaceBlendMode(buffer.surface.get(), SDL_BLENDMODE_NONE);
#if defined(_WIN32)
		/* Lets the presenter copy from the section on the GPU. */
		if (mapping.section)
		{
			const auto props = SDL_GetSurfaceProperties(buffer.surface.get());
			(void)SDL_SetPointerProperty(props, SdlD3D11Presenter::poolSectionProperty,
			                             mapping.section);
			(void)SDL_SetNumberProperty(props, SdlD3D11Presenter::poolOffsetProperty,
			                            static_cast<Sint64>(mapping.offset));
			(void)SDL_SetNumberProperty(props, SdlD3D11Presenter::poolSerialProperty,
			                            static_cast<Sint64>(mapping.poolSerial));
		}
#endif
		buffer.data = mapping.data;
		buffer.poolSerial = mapping.poolSerial;
		buffer.poolId = mapping.poolId;
		buffer.width = width;
		buffer.height = height;
		buffer.stride = stride;
		buffer.format = format;
	}
#if defined(_WIN32)
	{
		/* Both 10-bit formats make the same SDL format, so a buffer id can
		 * change its tag without a new surface. */
		const auto props = SDL_GetSurfaceProperties(buffer.surface.get());
		const auto pq = (mapping.format == WW_GFXREDIR_FORMAT_2101010_PQ_2020);
		const auto bt2020 = pq || (mapping.format == WW_GFXREDIR_FORMAT_2101010_G22_2020);
		(void)SDL_SetNumberProperty(props, SdlD3D11Presenter::colorspaceProperty, bt2020 ? 9 : 0);
		(void)SDL_SetNumberProperty(props, SdlD3D11Presenter::eotfProperty, pq ? 2 : 0);
	}
#endif

	/* Clip to the buffer; the server's target size can lead the buffer by a
	 * frame around a resize. */
	/* The fields are UINT32 off the wire: compare in 64 bits, a cast to int
	 * turns large values negative and lets them through. */
	const auto& dirty = present->dirtyRect;
	if ((width <= 0) || (height <= 0) || (static_cast<UINT64>(dirty.left) >= mapping.width) ||
	    (static_cast<UINT64>(dirty.top) >= mapping.height))
		return false;

	const auto clippedW =
	    std::min<UINT64>(dirty.width, static_cast<UINT64>(mapping.width) - dirty.left);
	const auto clippedH =
	    std::min<UINT64>(dirty.height, static_cast<UINT64>(mapping.height) - dirty.top);
	SDL_Rect rect{ static_cast<int>(dirty.left), static_cast<int>(dirty.top),
		           static_cast<int>(clippedW), static_cast<int>(clippedH) };
	if ((rect.w <= 0) || (rect.h <= 0))
		return false;

	/* Draw from the newest present; the older ones in the queue are still owed
	 * an ack, but their pixels are superseded by this frame. */
	auto& target = _gfxRedirTargets[present->windowId];
	target.bufferId = present->bufferId;
	target.vail = false;
	target.dirty.push_back(rect);

	_gfxRedir = redir;
	const auto queuedAtNS = SDL_GetTicksNS();
	target.pending.push_back(
	    { present->windowId, present->presentId, GetTickCount64(), queuedAtNS });
	/* shortcut: capped, as a target no window draws never hands them over;
	 * frames past the cap between two uploads go uncounted. */
	if (SdlWindow::showStats() && (target.arrivalsNS.size() < 1024))
		target.arrivalsNS.push_back(
		    (target.lastQueuedAtNS != 0) ? queuedAtNS - target.lastQueuedAtNS : 0);
	target.lastQueuedAtNS = queuedAtNS;
	_gfxRedirQueueCount++;

	const auto queueCount = _gfxRedirQueueCount;
	const auto drawCount = _gfxRedirDrawCount;
	const auto dropCount = _gfxRedirDropCount;
	const auto inflight = target.pending.size();

	lock.unlock();

	/* inflight > 1 means the server sent a frame before we finished the
	 * previous one, i.e. we are the bottleneck rather than the overlap
	 * working. Not expected, but not an error either. */
	WLog_Print(getWLog(), WLOG_DEBUG,
	           "gfxredir: queue present %" PRIu64 " window %" PRIu64 " buffer %" PRIu64
	           " rect=%dx%d+%d+%d (inflight=%" PRIuz " queued=%" PRIu64 " drawn=%" PRIu64
	           " dropped=%" PRIu64 ")",
	           present->presentId, present->windowId, present->bufferId, rect.w, rect.h, rect.x,
	           rect.y, inflight, queueCount, drawCount, dropCount);

	return pushUpdate({ rect });
}

/* Called on the SDL thread once the texture upload has read the shared memory.
 * Only now may the server reuse the buffer. */
void SdlContext::gfxRedirCompletePresent()
{
	GfxRedirClientContext* redir = nullptr;
	WwDisplayClientContext* ww = nullptr;
	std::vector<GfxRedirPending> pending;
	UINT64 drawnAt = 0;

	{
		std::unique_lock lock(_critical);
		redir = _gfxRedir;
		ww = _vail;
		drawnAt = _gfxRedirDrawnAt;
		pending.swap(_vailNacks);

		/* Only presents older than the one last drawn: those are superseded.
		 * The drawn one stays (see the header), and anything queued after the
		 * upload hasn't been looked at yet. Present ids only grow. VAIL's
		 * drawn one goes too: the presenter has it. */
		for (auto& [windowId, target] : _gfxRedirTargets)
		{
			const auto drawn = target.drawnPresentId;
			auto keep = std::stable_partition(
			    target.pending.begin(), target.pending.end(), [drawn](const GfxRedirPending& p)
			    { return (p.presentId < drawn) || (p.vail && (p.presentId == drawn)); });
			pending.insert(pending.end(), target.pending.begin(), keep);
			target.pending.erase(target.pending.begin(), keep);
		}
		if (pending.empty())
			return;
	}

	/* Every superseded present still owes the server an ack before it will
	 * reuse that buffer. Ack them in order. */
	const auto now = GetTickCount64();
	for (const auto& entry : pending)
	{
		if (entry.vail)
		{
			if (ww && (ww->SendVailAck(ww, static_cast<UINT16>(entry.windowId), entry.presentId,
			                           entry.status) != CHANNEL_RC_OK))
				WLog_Print(getWLog(), WLOG_ERROR, "vail: failed to ack present %" PRIu64,
				           entry.presentId);
			continue;
		}
		if (!redir)
			continue;

		GFXREDIR_PRESENT_BUFFER_ACK_PDU ack = {};
		ack.windowId = entry.windowId;
		ack.presentId = entry.presentId;

		WLog_Print(getWLog(), WLOG_DEBUG,
		           "gfxredir: ack present %" PRIu64 " queue->draw=%" PRIu64 "ms draw->ack=%" PRIu64
		           "ms total=%" PRIu64 "ms",
		           entry.presentId, (drawnAt > entry.queuedAt) ? (drawnAt - entry.queuedAt) : 0,
		           (now > drawnAt) ? (now - drawnAt) : 0, now - entry.queuedAt);

		if (redir->PresentBufferAck(redir, &ack) != CHANNEL_RC_OK)
			WLog_Print(getWLog(), WLOG_ERROR, "gfxredir: failed to ack present %" PRIu64,
			           entry.presentId);
	}
}

/* The pool is about to go away, so the surface wrapping it must not outlive it. */
void SdlContext::gfxRedirReset()
{
	std::unique_lock lock(_critical);

	_gfxRedirBuffers.clear();
	_gfxRedirTargets.clear();
	_gfxRedir = nullptr;
}

/* A window whose buffer is gone shows nothing until its next present. The
 * server forgets the presents of a destroyed buffer, so they are not acked. */
void SdlContext::gfxRedirDropBuffer(UINT64 bufferId)
{
	std::unique_lock lock(_critical);

	_gfxRedirBuffers.erase(bufferId);
	for (auto it = _gfxRedirTargets.begin(); it != _gfxRedirTargets.end();)
		it = (!it->second.vail && (it->second.bufferId == bufferId)) ? _gfxRedirTargets.erase(it)
		                                                             : std::next(it);
}

void SdlContext::gfxRedirDropPool(UINT64 poolId)
{
	std::unique_lock lock(_critical);

	for (auto it = _gfxRedirBuffers.begin(); it != _gfxRedirBuffers.end();)
		it = (it->second.poolId == poolId) ? _gfxRedirBuffers.erase(it) : std::next(it);
	for (auto it = _gfxRedirTargets.begin(); it != _gfxRedirTargets.end();)
	{
		const bool shown = it->second.vail ||
		                   (_gfxRedirBuffers.find(it->second.bufferId) != _gfxRedirBuffers.end());
		it = shown ? std::next(it) : _gfxRedirTargets.erase(it);
	}
}

void SdlContext::vailOpen(WwDisplayClientContext* ww)
{
	WINPR_ASSERT(ww);
#if defined(_WIN32)
	if (!_vailWanted || !desktopPresenter() || !SdlWindow::zeroCopyEnabled() ||
	    !sdl_win32_vail_available())
		return;

	ww->custom = this;
	ww->VailTarget = [](WwDisplayClientContext* context, UINT16 monitor, UINT32 generation,
	                    UINT32 width, UINT32 height, UINT32 format, UINT32 luidLow, INT32 luidHigh)
	{
		static_cast<SdlContext*>(context->custom)
		    ->vailTarget(monitor, generation, width, height, format, luidLow, luidHigh);
	};
	ww->VailPresent = [](WwDisplayClientContext* context, UINT16 monitor, UINT64 presentId,
	                     UINT64 bufferId, INT32 x, INT32 y, INT32 width, INT32 height,
	                     UINT32 colorspace, UINT32 eotf)
	{
		static_cast<SdlContext*>(context->custom)
		    ->vailPresent(monitor, presentId, bufferId, { x, y, width, height }, colorspace, eotf);
	};
	{
		std::unique_lock lock(_critical);
		_vail = ww;
	}
	if (ww->SetVail(ww, WWDISPLAY_VAIL_ACTIVE) != CHANNEL_RC_OK)
		WLog_Print(getWLog(), WLOG_WARN, "vail: cannot tell the server");
#endif
}

void SdlContext::cursorOpen(WwDisplayClientContext* ww)
{
	WINPR_ASSERT(ww);
	if (!_drawCursorWanted)
		return;
	if (!desktopPresenter())
	{
		WLog_Print(getWLog(), WLOG_WARN,
		           "/sdl-draw-cursor needs the Direct3D 11 presenter, not RemoteApp; "
		           "Windows shows the cursor");
		return;
	}

	ww->custom = this;
	ww->CursorCaps = [](WwDisplayClientContext*, UINT32 flags)
	{
		if (!sdl_push_user_event(SDL_EVENT_USER_CURSOR_MODE,
		                         static_cast<int>(flags & WWDISPLAY_CURSOR_DRAWN)))
			SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "cannot switch the cursor mode");
	};
	ww->CursorPosition = [](WwDisplayClientContext* context, UINT16 monitor, INT32 x, INT32 y,
	                        UINT32 flags)
	{ static_cast<SdlContext*>(context->custom)->cursorPosition(monitor, x, y, flags); };
	if (ww->SetCursorCaps(ww, WWDISPLAY_CURSOR_DRAWN) != CHANNEL_RC_OK)
		WLog_Print(getWLog(), WLOG_WARN, "cannot ask the server to let us draw the cursor");
}

bool SdlContext::drawsCursor() const
{
	return _drawCursor;
}

bool SdlContext::setDrawCursor(bool on)
{
	if (on == _drawCursor)
		return true;
	WLog_Print(getWLog(), WLOG_INFO, on ? "drawing the cursor" : "Windows shows the cursor");
	if (!on)
		setDrawnCursorImage(nullptr, {});
	_drawCursor = on;
	/* No enter event comes for a mouse that is over a window already. */
	setCursorInside(SDL_GetMouseFocus() != nullptr);
	return restoreCursor();
}

void SdlContext::setDrawnCursorImage(const std::shared_ptr<SDL_Surface>& image,
                                     SDL_Point hotspot)
{
	{
		std::unique_lock lock(_drawnCursorLock);
		_drawnCursor.image = image;
		_drawnCursor.hotspot = hotspot;
		_drawnCursor.imageSerial++;
		_drawnCursor.deadlineNs = 0;
		_drawnCursor.serial++;
	}
	wakeRenderThread();
}

void SdlContext::setCursorInside(bool inside)
{
	{
		std::unique_lock lock(_drawnCursorLock);
		if (_drawnCursor.inside == inside)
			return;
		_drawnCursor.inside = inside;
		_drawnCursor.deadlineNs = 0;
		_drawnCursor.serial++;
	}
	wakeRenderThread();
}

void SdlContext::cursorPosition(UINT16 monitor, INT32 x, INT32 y, UINT32 flags)
{
	/* A frame of the same commit is due by then; it shows the cursor too, so
	 * the cursor does not take the swap chain's slot from it. */
	static constexpr Uint64 frameWaitNs = 20000000ull;
	{
		std::unique_lock lock(_drawnCursorLock);
		_drawnCursor.monitor = monitor;
		_drawnCursor.pos = { x, y };
		_drawnCursor.deadlineNs =
		    (flags & WWDISPLAY_CURSOR_FRAME_FOLLOWS) ? SDL_GetTicksNS() + frameWaitNs : 0;
		_drawnCursor.serial++;
	}
	wakeRenderThread();
}

void SdlContext::wakeRenderThread()
{
#if defined(_WIN32)
	if (_renderWake)
		(void)SetEvent(_renderWake);
#endif
}

void SdlContext::applyDrawnCursor(Uint64 nowNs, Uint64& nextNs)
{
	{
		std::unique_lock lock(_drawnCursorLock);
		const auto& c = _drawnCursor;
		if (c.serial != _drawnCursorApplied)
		{
			const bool image = c.imageSerial != _drawnCursorImageApplied;
			const bool shown = _drawCursor && c.image && (c.inside || c.grabbed);
			for (auto& window : _windows)
			{
				auto& w = window.second;
				if (image)
					w.setCursorImage(c.image, c.hotspot);
				w.setCursorPosition(c.pos, shown && (w.monitorIndex() == c.monitor),
				                    c.deadlineNs);
			}
			_drawnCursorApplied = c.serial;
			_drawnCursorImageApplied = c.imageSerial;
		}
	}
	for (auto& window : _windows)
		window.second.cursorPresent(nowNs, nextNs);
}

void SdlContext::vailClose()
{
	std::unique_lock lock(_critical);
	_vail = nullptr;
	for (auto& [id, buffer] : _vailBuffers)
	{
#if defined(_WIN32)
		if (buffer.handle)
			CloseHandle(buffer.handle);
#endif
		_vailRetired.emplace_back(buffer.monitor, id);
	}
	_vailBuffers.clear();
	_vailRequests.clear();
	_vailNacks.clear();
	for (auto& [windowId, target] : _gfxRedirTargets)
	{
		target.vail = false;
		target.pending.erase(std::remove_if(target.pending.begin(), target.pending.end(),
		                                    [](const GfxRedirPending& p) { return p.vail; }),
		                     target.pending.end());
	}
}

void SdlContext::vailTarget(UINT16 monitor, UINT32 generation, UINT32 width, UINT32 height,
                            UINT32 format, UINT32 luidLow, INT32 luidHigh)
{
#if defined(_WIN32)
	{
		std::unique_lock lock(_critical);
		if (!_vail)
			return;
		for (auto it = _vailBuffers.begin(); it != _vailBuffers.end();)
		{
			if (it->second.monitor != monitor)
			{
				++it;
				continue;
			}
			CloseHandle(it->second.handle);
			_vailRetired.emplace_back(monitor, it->first);
			it = _vailBuffers.erase(it);
		}
		_vailRequests.erase(std::remove_if(_vailRequests.begin(), _vailRequests.end(),
		                                   [monitor](const VailRequest& r)
		                                   { return r.monitor == monitor; }),
		                    _vailRequests.end());
		_vailRequests.push_back({ monitor, generation, static_cast<int>(width),
		                          static_cast<int>(height), format, luidLow, luidHigh });
	}
	/* The window makes them on the render thread, where its presenter lives. */
	(void)pushUpdate({ { 0, 0, 1, 1 } });
#endif
}

void SdlContext::vailMakeBuffers(SdlWindow& window)
{
#if defined(_WIN32)
	VailRequest request;
	WwDisplayClientContext* ww = nullptr;
	{
		std::unique_lock lock(_critical);
		const auto it =
		    std::find_if(_vailRequests.begin(), _vailRequests.end(), [&window](const VailRequest& r)
		                 { return r.monitor == window.monitorIndex(); });
		if (it == _vailRequests.end())
			return;
		request = *it;
		_vailRequests.erase(it);
		ww = _vail;
	}
	if (!ww)
		return;

	for (UINT32 index = 0; index < 2; index++)
	{
		const UINT64 id = (UINT64{ request.generation } << 8) | index;
		auto handle = window.createShared(id, request.width, request.height, request.format,
		                                  request.luidLow, request.luidHigh);
		if (!handle)
			WLog_Print(getWLog(), WLOG_WARN,
			           "vail: monitor %" PRIu16 ": cannot make a %dx%d texture", request.monitor,
			           request.width, request.height);
		const auto token = handle ? sdl_win32_vail_share(handle) : 0;
		bool stale = false;
		if (token != 0)
		{
			std::unique_lock lock(_critical);
			/* A newer target or a closed channel retired it already. */
			stale = (_vail != ww) || std::any_of(_vailRequests.begin(), _vailRequests.end(),
			                                     [&request](const VailRequest& r)
			                                     { return r.monitor == request.monitor; });
			if (!stale)
				_vailBuffers[id] = { handle, request.monitor, request.width, request.height };
		}
		if ((token == 0) || stale)
		{
			if (handle)
				CloseHandle(handle);
			window.dropShared(id);
		}
		if (stale)
			return;
		if (ww->SendVailBuffer(ww, request.monitor, request.generation, index, token) !=
		    CHANNEL_RC_OK)
			WLog_Print(getWLog(), WLOG_WARN, "vail: cannot send buffer %" PRIu64, id);
	}
#else
	WINPR_UNUSED(window);
#endif
}

void SdlContext::vailPresent(UINT16 monitor, UINT64 presentId, UINT64 bufferId,
                             const SDL_Rect& rect, UINT32 colorspace, UINT32 eotf)
{
	std::unique_lock lock(_critical);
	auto ww = _vail;
	if (!ww)
		return;

	/* The server shares a buffer before presenting it, so one that is not
	 * here could not be claimed. */
	SDL_Rect clipped{};
	const auto buffer = _vailBuffers.find(bufferId);
	if (buffer != _vailBuffers.end())
	{
		const SDL_Rect full{ 0, 0, buffer->second.width, buffer->second.height };
		(void)SDL_GetRectIntersection(&rect, &full, &clipped);
	}
	if ((buffer == _vailBuffers.end()) || (clipped.w <= 0) || (clipped.h <= 0))
	{
		lock.unlock();
		(void)ww->SendVailAck(ww, monitor, presentId,
		                      (buffer == _vailBuffers.end()) ? 1 : 0);
		return;
	}

	auto& target = _gfxRedirTargets[monitor];
	target.vail = true;
	target.vailBufferId = bufferId;
	target.vailColorspace = colorspace;
	target.vailEotf = eotf;
	target.dirty.push_back(clipped);
	const auto queuedAtNS = SDL_GetTicksNS();
	target.pending.push_back({ monitor, presentId, GetTickCount64(), queuedAtNS, true });
	/* shortcut: capped like gfxredir's. */
	if (SdlWindow::showStats() && (target.arrivalsNS.size() < 1024))
		target.arrivalsNS.push_back(
		    (target.lastQueuedAtNS != 0) ? queuedAtNS - target.lastQueuedAtNS : 0);
	target.lastQueuedAtNS = queuedAtNS;
	lock.unlock();

	(void)pushUpdate({ clipped });
}

void SdlContext::vailDropTarget(GfxRedirTarget& target, UINT32 status)
{
	if (status != 0)
		WLog_Print(getWLog(), WLOG_WARN, "vail: cannot show buffer %" PRIu64 ", back to gfxredir",
		           target.vailBufferId);
	auto vailPresents = std::stable_partition(target.pending.begin(), target.pending.end(),
	                                          [](const GfxRedirPending& p) { return p.vail; });
	for (auto it = target.pending.begin(); it != vailPresents; ++it)
	{
		it->status = status;
		_vailNacks.push_back(*it);
	}
	target.pending.erase(target.pending.begin(), vailPresents);
	target.vail = false;
	target.dirty.clear();
}

bool SdlContext::drawToWindows(const std::vector<SDL_Rect>& rects)
{
	if (!isConnected())
		return true;

	/* RAIL damage is per-window (_gfxDamage), not in the rects queue: repaint every tick. */
	if (_rail.enabled())
	{
		for (auto& window : _windows)
		{
			if ((SDL_GetWindowFlags(window.second.window()) & SDL_WINDOW_HIDDEN) == 0)
				SDL_HideWindow(window.second.window());
		}

		std::unique_lock lock(_critical);
		_rail.paint(_primary.get(), pixelFormat(), rects);
		return true;
	}

	/* Non-RAIL mode (e.g. Non-Monitored Desktop during UAC / Consent UI): show the desktop window.
	 * Before the RemoteApp starts, only when the logon needs the user. */
	if (freerdp_settings_get_bool(context()->settings, FreeRDP_RemoteApplicationMode) &&
	    !_rail.desktopMayShow())
		return true;
	bool firstShow = false;
	for (auto& window : _windows)
	{
		if (SDL_GetWindowFlags(window.second.window()) & SDL_WINDOW_HIDDEN)
		{
			SDL_ShowWindow(window.second.window());
			SDL_RaiseWindow(window.second.window());
			firstShow = true;
		}
	}

	if (rects.empty() && !firstShow)
		return true;

	std::vector<SDL_Rect> drawRects = rects;
	{
		std::unique_lock lock(_critical);
		if ((drawRects.empty() || firstShow) && _primary)
			drawRects = { { 0, 0, _primary->w, _primary->h } };
	}

	for (auto& window : _windows)
	{
		if (!uploadToWindow(window.second, drawRects))
			return false;
	}

	/* The uploads were the last read of the superseded gfxredir buffers, so
	 * hand them back before waiting for vsync. */
	const auto ackStart = SDL_GetTicksNS();
	gfxRedirCompletePresent();
	const auto ackNs = SDL_GetTicksNS() - ackStart;
	for (auto& window : _windows)
		window.second.addAckStat(ackNs);

	for (auto& window : _windows)
		window.second.updateSurface((&window.second == overlayWindow()) ? &_overlay : nullptr);

	return true;
}

BOOL SdlContext::desktopResize(rdpContext* context)
{
	rdpGdi* gdi = nullptr;
	rdpSettings* settings = nullptr;
	auto sdl = get_context(context);

	WINPR_ASSERT(sdl);
	WINPR_ASSERT(context);

	settings = context->settings;
	WINPR_ASSERT(settings);

	std::unique_lock lock(sdl->_critical);

	/* gfxredir is left alone: each window draws its own buffer, and the
	 * server replaces the buffers of a window whose size changed. */
	gdi = context->gdi;
	if (!gdi_resize(gdi, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	                freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight)))
		return FALSE;
	return sdl->createPrimary();
}

/* This function is called to output a System BEEP */
BOOL SdlContext::playSound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound)
{
	/* TODO: Implement */
	WINPR_UNUSED(context);
	WINPR_UNUSED(play_sound);
	return TRUE;
}

/* This function is called whenever a new frame starts.
 * It can be used to reset invalidated areas. */
BOOL SdlContext::beginPaint(rdpContext* context)
{
	auto gdi = context->gdi;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(gdi->primary);

	HGDI_DC hdc = gdi->primary->hdc;
	WINPR_ASSERT(hdc);
	if (!hdc->hwnd)
		return TRUE;

	HGDI_WND hwnd = hdc->hwnd;
	WINPR_ASSERT(hwnd->invalid);
	hwnd->invalid->null = TRUE;
	hwnd->ninvalid = 0;

	return TRUE;
}

bool SdlContext::redraw(bool suppress) const
{
	if (!_connected)
		return true;

	/* RemoteApp desktop windows are placeholders, hiding one must not stop server output. */
	if (suppress && freerdp_settings_get_bool(context()->settings, FreeRDP_RemoteApplicationMode))
		return true;

	auto gdi = context()->gdi;
	WINPR_ASSERT(gdi);
	return gdi_send_suppress_output(gdi, suppress);
}

void SdlContext::setConnected(bool val)
{
	_connected = val;
}

bool SdlContext::isConnected() const
{
	return _connected;
}

/* Stop requested by the user. Overwrite any earlier error with CONNECT_CANCELLED,
 * otherwise an auto reconnect ignores the stop. */
bool SdlContext::abortConnect() const
{
	freerdp_set_last_error(context(), FREERDP_ERROR_CONNECT_CANCELLED);
	return freerdp_abort_connect_context(context());
}

rdpContext* SdlContext::context() const
{
	WINPR_ASSERT(_context);
	return _context;
}

rdpClientContext* SdlContext::common() const
{
	return reinterpret_cast<rdpClientContext*>(context());
}

bool SdlContext::setCursor(CursorType type)
{
	_cursorType = type;
	return restoreCursor();
}

bool SdlContext::setCursor(const rdpPointer* cursor)
{
	std::unique_lock lock(_critical);
	if (!contains(cursor))
		return true;

	/* Keep the outgoing sprite alive until its replacement is on screen.
	 * SDL_DestroyCursor() on the active cursor falls back to the default
	 * system cursor, so releasing it first makes that arrow flicker through
	 * between the frames of an animated cursor -- and its (0,0) hotspot
	 * makes the pointer appear to jump while it shows. */
	auto previous = std::move(_cursor);
	_cursor = { sdl_Pointer_Copy(cursor), sdl_PointerFreeCopyAll };
	return setCursor(CURSOR_IMAGE);
}

rdpPointer* SdlContext::cursor() const
{
	return _cursor.get();
}

SDL_Window* SdlContext::cursorWindow() const
{
	/* A pen does not give a window the mouse focus. */
	if (auto window = SDL_GetMouseFocus())
		return window;
	return SDL_GetWindowFromID(_pen.window());
}

bool SdlContext::restoreCursor()
{
	WLog_Print(getWLog(), WLOG_TRACE, "restore cursor: %d", _cursorType);
	switch (_cursorType)
	{
		case CURSOR_NULL:
			if (drawsCursor())
				setDrawnCursorImage(nullptr, {});
			if (!SDL_HideCursor())
			{
				WLog_Print(getWLog(), WLOG_ERROR, "SDL_HideCursor failed");
				return false;
			}

			setHasCursor(false);
			return true;

		case CURSOR_DEFAULT:
		{
			/* The server gave up on its own image: Windows shows its arrow. */
			if (drawsCursor())
				setDrawnCursorImage(nullptr, {});
			auto def = SDL_GetDefaultCursor();
			if (!SDL_SetCursor(def))
			{
				WLog_Print(getWLog(), WLOG_ERROR, "SDL_SetCursor(default=%p) failed",
				           static_cast<void*>(def));
				return false;
			}
			if (!SDL_ShowCursor())
			{
				WLog_Print(getWLog(), WLOG_ERROR, "SDL_ShowCursor failed");
				return false;
			}
			setHasCursor(true);
			return true;
		}
		case CURSOR_IMAGE:
			setHasCursor(true);
			return sdl_Pointer_Set_Process(this);
		default:
			WLog_Print(getWLog(), WLOG_ERROR, "Unknown cursorType %s",
			           sdl::utils::toString(_cursorType).c_str());
			return false;
	}
}

void SdlContext::setMonitorIds(const std::vector<SDL_DisplayID>& ids)
{
	_monitorIds.clear();
	for (auto id : ids)
	{
		_monitorIds.push_back(id);
	}
	/* Only the selected displays are sent, so only they need to fit together. This runs during
	 * connect, outside the thread that owns the windows; they are not touched here and are
	 * created from the updated displays. */
	updateDisplayOffsets();
}

const std::vector<SDL_DisplayID>& SdlContext::monitorIds() const
{
	return _monitorIds;
}

int64_t SdlContext::monitorId(uint32_t index) const
{
	if (index >= _monitorIds.size())
	{
		return -1;
	}
	return _monitorIds.at(index);
}

bool SdlContext::pushUpdate(std::vector<SDL_Rect>&& rects)
{
#if defined(_WIN32)
	/* The render thread takes it from here; no event for the SDL thread. */
	if (_renderActive)
	{
		{
			std::unique_lock lock(_queue_mux);
			_queue.emplace(std::move(rects));
		}
		return SetEvent(_renderWake) != FALSE;
	}
#endif

	bool notify = false;
	{
		std::unique_lock lock(_queue_mux);
		_queue.emplace(std::move(rects));
		notify = !_updatePending;
		_updatePending = true;
	}

	/* One event per frame used to pile up behind a vsync-bound SDL thread, and
	 * SDL only pumps OS input once it has worked through its queue, so input,
	 * resize and close stalled while frames kept being drawn. */
	if (!notify)
		return true;

	if (sdl_push_user_event(SDL_EVENT_USER_UPDATE))
		return true;

	/* Let the next frame try again rather than leaving the rects stranded. */
	std::unique_lock lock(_queue_mux);
	_updatePending = false;
	return false;
}

std::vector<SDL_Rect> SdlContext::popAll()
{
	std::unique_lock lock(_queue_mux);
	/* Cleared together with taking the queue: a push after this sees false and
	 * sends a new event, so no update is lost. */
	_updatePending = false;

	/* Merge overlapping rects into their bounding box so no pixel is uploaded
	 * twice: batches that piled up often damage the same area (for gfxredir
	 * frequently the whole screen), and every rect is read from the same
	 * newest buffer anyway. The result stays pairwise disjoint: a rect keeps
	 * absorbing whatever it overlaps, including what it grew into. */
	std::vector<SDL_Rect> rects;
	while (!_queue.empty())
	{
		for (auto rect : _queue.front())
		{
			for (auto it = rects.begin(); it != rects.end();)
			{
				if (SDL_HasRectIntersection(&*it, &rect))
				{
					SDL_GetRectUnion(&*it, &rect, &rect);
					rects.erase(it);
					it = rects.begin();
				}
				else
					++it;
			}
			rects.push_back(rect);
		}
		_queue.pop();
	}
	return rects;
}

bool SdlContext::setFullscreen(bool enter, bool forceOriginalDisplay)
{
	for (const auto& window : _windows)
	{
		if (!sdl_push_user_event(SDL_EVENT_USER_WINDOW_FULLSCREEN, &window.second, enter,
		                         forceOriginalDisplay))
			return false;
	}
	_fullscreen = enter;
	return true;
}

bool SdlContext::setMinimized()
{
	return sdl_push_user_event(SDL_EVENT_USER_WINDOW_MINIMIZE);
}

bool SdlContext::grabMouse() const
{
	return _grabMouse;
}

bool SdlContext::toggleGrabMouse()
{
	return setGrabMouse(!grabMouse());
}

bool SdlContext::setGrabMouse(bool enter)
{
	_grabMouse = enter;
	{
		std::unique_lock lock(_drawnCursorLock);
		if (_drawnCursor.grabbed != enter)
		{
			_drawnCursor.grabbed = enter;
			_drawnCursor.serial++;
		}
	}
	wakeRenderThread();
	return true;
}

bool SdlContext::grabKeyboard() const
{
	return _grabKeyboard;
}

bool SdlContext::toggleGrabKeyboard()
{
	return setGrabKeyboard(!grabKeyboard());
}

bool SdlContext::setGrabKeyboard(bool enter)
{
	_grabKeyboard = enter;
	return true;
}

void SdlContext::notify(const std::string& text, Uint32 hideAfterMs, Uint32 color)
{
	_notifying = !text.empty();
	const bool hint = !_notifying && !_hint.empty();
	bool changed = false;
	for (auto& window : _windows)
		changed |= hint ? window.second.setNotification(_hint, 12.0f, true)
		                : window.second.setNotification(text, 15.0f, false, color);
	notified(changed, hideAfterMs);
}

void SdlContext::setHint(const std::string& text)
{
	_hint = text;
	if (!_notifying)
		notify({}, 0);
}

void SdlContext::identifyMonitors()
{
	_notifying = true;
	bool changed = false;
	for (auto& window : _windows)
	{
		auto& w = window.second;
		changed |=
		    w.setNotification("Monitor " + std::to_string(w.monitorIndex() + 1), 40.0f);
	}
	notified(changed, 3000);
}

void SdlContext::notified(bool changed, Uint32 hideAfterMs)
{
	const auto serial = ++_notificationSerial;
	if (changed)
		requestRedraw();
	if (hideAfterMs == 0)
		return;

	/* The serial, not this, goes to the timer thread. */
	const auto hide = [](void* userdata, SDL_TimerID, Uint32) -> Uint32
	{
		SDL_Event ev = {};
		ev.type = SDL_EVENT_USER_HIDE_NOTIFICATION;
		ev.user.code = static_cast<Sint32>(reinterpret_cast<uintptr_t>(userdata));
		(void)SDL_PushEvent(&ev);
		return 0;
	};
	if (SDL_AddTimer(hideAfterMs, hide, reinterpret_cast<void*>(static_cast<uintptr_t>(serial))) ==
	    0)
		WLog_Print(getWLog(), WLOG_WARN, "SDL_AddTimer failed: %s", SDL_GetError());
}

void SdlContext::hideNotification(Uint32 serial)
{
	if (serial != _notificationSerial)
		return;
	if (!_helpHinted)
	{
		_helpHinted = true;
		const auto help = getInputChannelContext().helpHint();
		if (!help.empty())
			return notify(help, 4000);
	}
	notify({}, 0);
}

void SdlContext::notifyUploadPath(int path)
{
#if defined(_WIN32)
	/* Every window reports its own change; tell the user once. */
	if (path == _uploadPath)
		return;
	_uploadPath = path;

	using Path = SdlD3D11Presenter::UploadPath;
	const char* text = nullptr;
	/* Dark green for frames that stay on one GPU, dark yellow for copies. */
	Uint32 color = 0x6b5500;
	switch (static_cast<Path>(path))
	{
		case Path::vail:
			text = "GPU sharing: zero copy over VAIL";
			color = 0x1e5c2b;
			break;
		case Path::vailCrossAdapter:
			text = "GPU sharing over VAIL,\ncopied from the other GPU through system memory";
			break;
		case Path::section:
			text = "Shared memory: frames go through system memory";
			break;
		case Path::sectionCpu:
			text = "Shared memory: frames go through system memory,\ncopied by the CPU";
			break;
		case Path::cpu:
			break;
	}
	if (!text)
		return;
	WLog_Print(getWLog(), WLOG_INFO, "frames: %s", text);
	notify(text, 4000, color);
#else
	WINPR_UNUSED(path);
#endif
}

bool SdlContext::setResizeable(bool enable)
{
	const auto settings = context()->settings;
	const bool dyn = freerdp_settings_get_bool(settings, FreeRDP_DynamicResolutionUpdate);
	const bool smart = freerdp_settings_get_bool(settings, FreeRDP_SmartSizing);
	bool use = (dyn && enable) || smart;

	for (const auto& window : _windows)
	{
		if (!sdl_push_user_event(SDL_EVENT_USER_WINDOW_RESIZEABLE, &window.second, use))
			return false;
	}
	_resizeable = use;

	return true;
}

bool SdlContext::resizeable() const
{
	return _resizeable;
}

bool SdlContext::toggleResizeable()
{
	return setResizeable(!resizeable());
}

bool SdlContext::fullscreen() const
{
	return _fullscreen;
}

bool SdlContext::toggleFullscreen()
{
	return setFullscreen(!fullscreen());
}

/* ---- rdpContext::windowInfoService ---- */

static bool window_info_equal(const WTS_WINDOW_INFO& a, const WTS_WINDOW_INFO& b)
{
	const bool scale = fabsf(a.scale - b.scale) <= FLT_EPSILON;
	return (a.hwnd == b.hwnd) && (a.remoteWidth == b.remoteWidth) &&
	       (a.remoteHeight == b.remoteHeight) && (a.viewWidth == b.viewWidth) &&
	       (a.viewHeight == b.viewHeight) && (a.scrollX == b.scrollX) && (a.scrollY == b.scrollY) &&
	       scale;
}

/** @brief the handle for WTS_WINDOW_INFO::hwnd: the HWND, the X11 Window, nullptr on Wayland */
static HWND native_window(SDL_Window* window)
{
	if (!window)
		return nullptr;
	auto props = SDL_GetWindowProperties(window);
#if defined(_WIN32)
	return static_cast<HWND>(
	    SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
#else
	return reinterpret_cast<HWND>(
	    static_cast<uintptr_t>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
#endif
}

void SdlContext::updateWindowInfo()
{
	WTS_WINDOW_INFO info{};
	auto window = getFirstWindow();
	if (window && window->window())
	{
		auto settings = _context->settings;
		info.hwnd = native_window(window->window());
		info.remoteWidth =
		    static_cast<INT32>(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth));
		info.remoteHeight =
		    static_cast<INT32>(freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
		int w = 0;
		int h = 0;
		if (SDL_GetWindowSizeInPixels(window->window(), &w, &h))
		{
			info.viewWidth = w;
			info.viewHeight = h;
		}
		/* session pixels to native pixels */
		const float density = SDL_GetWindowPixelDensity(window->window());
		const auto p0 = pixelToScreen(window->id(), SDL_FPoint{ 0, 0 });
		const auto p1 = pixelToScreen(window->id(), SDL_FPoint{ 1000, 1000 });
		const float scale = (p1.x - p0.x) * density / 1000.0f;
		info.scale = (scale > 0.0f) ? scale : 1.0f;
	}

	{
		std::scoped_lock lock(_windowInfoLock);
		if (window_info_equal(info, _desktopWindowInfo))
			return;
		_desktopWindowInfo = info;
	}
	if (!_rail.enabled())
		freerdp_client_window_info_service_changed(_context->windowInfoService, 0);
}

void SdlContext::railWindowInfoChanged(uint64_t remoteId)
{
	bool first = false;
	{
		std::scoped_lock lock(_windowInfoLock);
		first = _railWindowInfoPending.empty();
		_railWindowInfoPending.insert(remoteId);
	}
	if (first)
		std::ignore = sdl_push_user_event(SDL_EVENT_USER_WINDOW_INFO);
}

void SdlContext::flushWindowInfo()
{
	std::set<uint64_t> pending;
	{
		std::scoped_lock lock(_windowInfoLock);
		pending.swap(_railWindowInfoPending);
	}

	for (const auto id : pending)
	{
		WTS_WINDOW_INFO info{};
		SDL_Window* window = nullptr;
		/* RemoteApp windows are drawn 1:1: the same remote and view size, scale left at 0 */
		if (_rail.windowGeometry(id, window, info.viewWidth, info.viewHeight))
		{
			info.hwnd = native_window(window);
			info.remoteWidth = info.viewWidth;
			info.remoteHeight = info.viewHeight;
		}
		{
			std::scoped_lock lock(_windowInfoLock);
			if (info.viewWidth > 0)
				_railWindowInfo[id] = info;
			else
				_railWindowInfo.erase(id);
		}
		if (info.viewWidth > 0)
			freerdp_client_window_info_service_changed(_context->windowInfoService, id);
	}
}

HRESULT SdlContext::windowInfoGet(void* custom, UINT64 remoteHwnd, WTS_WINDOW_INFO* info)
{
	auto sdl = static_cast<SdlContext*>(custom);
	WINPR_ASSERT(sdl);
	WINPR_ASSERT(info);

	std::scoped_lock lock(sdl->_windowInfoLock);
	if (!sdl->_rail.enabled())
	{
		/* remoteHwnd only means something in RemoteApp */
		if (!sdl->_desktopWindowInfo.hwnd && (sdl->_desktopWindowInfo.viewWidth == 0))
			return E_UNEXPECTED; /* no window yet */
		*info = sdl->_desktopWindowInfo;
		return S_OK;
	}
	auto it = sdl->_railWindowInfo.find(remoteHwnd);
	if (it == sdl->_railWindowInfo.end())
		return E_INVALIDARG;
	*info = it->second;
	return S_OK;
}

UINT32 SdlContext::windowInfoSessionType(void* custom)
{
	auto sdl = static_cast<SdlContext*>(custom);
	WINPR_ASSERT(sdl);
	return sdl->_rail.enabled() ? WTS_RDP_SESSION_TYPE_REMOTEAPP : WTS_RDP_SESSION_TYPE_DESKTOP;
}

/* ---- mapped renderers (rdpContext::bitmapRenderService): the channels' calls come from their
 * threads, the textures are the main thread's ---- */

Uint64 SdlContext::rendererAdd(UINT64 mappingId, IWTSBitmapRendererCallback* callback)
{
	std::scoped_lock lock(_rendererLock);
	const auto id = _nextRenderer++;
	auto& r = _renderers[id];
	r.mappingId = mappingId;
	r.callback = callback;
	if (callback)
		callback->AddRef();
	return id;
}

bool SdlContext::rendererFrame(Uint64 id, const BYTE* data, UINT32 width, UINT32 height,
                               LONG stride)
{
	if ((width == 0) || (height == 0) || (stride <= 0))
		return false;

	{
		std::scoped_lock lock(_rendererLock);
		auto it = _renderers.find(id);
		if (it == _renderers.end())
			return false;
		auto& r = it->second;
		/* Render's buffer is the caller's for the call only */
		const size_t row = static_cast<size_t>(width) * 4;
		r.pixels.resize(row * height);
		for (UINT32 y = 0; y < height; y++)
		{
			const auto offset = row * y;
			const auto end = offset + row;
			const auto dataoffset = 1ull * y * static_cast<size_t>(stride);

			try
			{
				auto& ptr = r.pixels.at(offset);
				std::ignore = r.pixels.at(end - 1);
				memcpy(&ptr, &data[dataoffset], row);
			}
			catch (std::out_of_range& ex)
			{
				SDL_Log("failed to render: %s", ex.what());
				return false;
			}
		}
		r.pitch = static_cast<int>(row);
		r.width = static_cast<int>(width);
		r.height = static_cast<int>(height);
		r.dirty = true;
	}
	renderersChanged();
	return true;
}

void SdlContext::rendererRemove(Uint64 id)
{
	IWTSBitmapRendererCallback* callback = nullptr;
	{
		std::scoped_lock lock(_rendererLock);
		auto it = _renderers.find(id);
		if (it == _renderers.end())
			return;
		callback = it->second.callback;
		_renderers.erase(it);
	}
	if (callback)
		callback->Release();
	renderersChanged();
}

bool SdlContext::hasRenderers()
{
	std::scoped_lock lock(_rendererLock);
	return !_renderers.empty();
}

void SdlContext::renderersChanged()
{
	/* one pending event at a time: frames coming faster than we draw are coalesced */
	if (!_renderersPending.exchange(true))
		std::ignore = sdl_push_user_event(SDL_EVENT_USER_RENDERER);
}

bool SdlContext::presentRenderers()
{
	_renderersPending = false;
	if (!isConnected())
		return true;

	/* OnTargetSizeChanged() calls, made once _rendererLock is released */
	std::vector<std::pair<IWTSBitmapRendererCallback*, WTS_RECT>> targets;
	{
		std::scoped_lock lock(_rendererLock);

		/* a renderer is placed by its mapping's geometry (MS-RDPEGT), hidden without one */
		struct Placement
		{
			bool visible = false;
			SDL_Rect rect{};
			std::vector<SDL_Rect> region; /* the visible parts, empty: all of it */
		};
		std::map<Uint64, Placement> placements;
		rdpGdi* gdi = _context->gdi;
		GeometryClientContext* geometry = gdi ? gdi->geometry : nullptr;
		if (geometry && geometry->geometries)
		{
			HashTable_Lock(geometry->geometries);
			for (auto& kv : _renderers)
			{
				auto g = static_cast<const MAPPED_GEOMETRY*>(
				    HashTable_GetItemValue(geometry->geometries, &kv.second.mappingId));
				if (!g)
					continue;
				Placement p;
				p.rect = { static_cast<int>(g->topLevelLeft + g->left),
					       static_cast<int>(g->topLevelTop + g->top),
					       static_cast<int>(std::max<INT64>(0, g->right - g->left)),
					       static_cast<int>(std::max<INT64>(0, g->bottom - g->top)) };
				p.visible = (p.rect.w > 0) && (p.rect.h > 0);
				/* the region's rectangles are relative to the tracked rectangle */
				INT64 area = 0;
				for (UINT32 i = 0; g->geometry.rects && (i < g->geometry.nRectCount); i++)
				{
					const RDP_RECT& r = g->geometry.rects[i];
					const int left = std::max(0, static_cast<int>(r.x));
					const int top = std::max(0, static_cast<int>(r.y));
					const int right = std::min(p.rect.w, r.x + r.width);
					const int bottom = std::min(p.rect.h, r.y + r.height);
					if ((right <= left) || (bottom <= top))
						continue;
					area += static_cast<INT64>(right - left) * (bottom - top);
					p.region.push_back(
					    { p.rect.x + left, p.rect.y + top, right - left, bottom - top });
				}
				if (area >= static_cast<INT64>(p.rect.w) * p.rect.h)
					p.region.clear();
				placements[kv.first] = std::move(p);
			}
			HashTable_Unlock(geometry->geometries);
		}

		for (auto& kv : _renderers)
		{
			auto& r = kv.second;
			const auto& p = placements[kv.first];
			if (p.visible && r.callback && !SDL_RectsEqual(&p.rect, &r.target))
			{
				r.target = p.rect;
				r.callback->AddRef();
				targets.emplace_back(r.callback, WTS_RECT{ p.rect.x, p.rect.y, p.rect.x + p.rect.w,
				                                           p.rect.y + p.rect.h });
			}
		}

		for (auto& w : _windows)
		{
			auto& window = w.second;
			window.pruneVideoOverlays([this](Uint64 id) { return _renderers.count(id) != 0; });
			for (auto& kv : _renderers)
			{
				auto& r = kv.second;
				const auto& p = placements[kv.first];
				/* where the session is drawn in the window: as drawToWindow() does */
				SDL_Point offset{ 0, 0 };
				if (!useLocalScale() &&
				    freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon))
					offset = { window.offsetX(), window.offsetY() };
				auto toWindow = [&](const SDL_Rect& rc)
				{
					if (useLocalScale())
						return SDL_FRect{ static_cast<float>(rc.x) * _localScale.x,
							              static_cast<float>(rc.y) * _localScale.y,
							              static_cast<float>(rc.w) * _localScale.x,
							              static_cast<float>(rc.h) * _localScale.y };
					return SDL_FRect{ static_cast<float>(rc.x + offset.x),
						              static_cast<float>(rc.y + offset.y), static_cast<float>(rc.w),
						              static_cast<float>(rc.h) };
				};
				const SDL_FRect dst = toWindow(p.rect);
				std::vector<SDL_FRect> clip;
				clip.reserve(p.region.size());
				for (const auto& rc : p.region)
					clip.push_back(toWindow(rc));
				const bool visible = p.visible && !r.pixels.empty();
				if (!window.setVideoOverlay(kv.first, r.dirty ? r.pixels.data() : nullptr, r.pitch,
				                            r.width, r.height, dst, clip, visible))
					continue;
			}
			window.updateSurface();
		}
		for (auto& kv : _renderers)
			kv.second.dirty = false;
	}

	for (auto& t : targets)
	{
		std::ignore = t.first->OnTargetSizeChanged(t.second);
		t.first->Release();
	}
	return true;
}

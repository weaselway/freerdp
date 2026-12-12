/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client, Direct3D 11 presenter
 *
 * Copyright 2026 The FreeRDP Contributors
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

#include <memory>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

/* Surface properties for SdlD3D11Presenter::setOverlay(): a rounded box,
 * floats in surface pixels, its alpha and colour (number, 0xRRGGBB), and its
 * shadow's alpha, blur and offset down. */
#define SDL_D3D11_OVERLAY_BOX_X "freerdp.overlay.box.x"
#define SDL_D3D11_OVERLAY_BOX_Y "freerdp.overlay.box.y"
#define SDL_D3D11_OVERLAY_BOX_W "freerdp.overlay.box.w"
#define SDL_D3D11_OVERLAY_BOX_H "freerdp.overlay.box.h"
#define SDL_D3D11_OVERLAY_BOX_RADIUS "freerdp.overlay.box.radius"
#define SDL_D3D11_OVERLAY_BOX_ALPHA "freerdp.overlay.box.alpha"
#define SDL_D3D11_OVERLAY_BOX_COLOR "freerdp.overlay.box.color"
#define SDL_D3D11_OVERLAY_SHADOW_ALPHA "freerdp.overlay.shadow.alpha"
#define SDL_D3D11_OVERLAY_SHADOW_BLUR "freerdp.overlay.shadow.blur"
#define SDL_D3D11_OVERLAY_SHADOW_DROP "freerdp.overlay.shadow.drop"

/* Draws the remote desktop into a window with its own Direct3D 11 device
 * instead of an SDL_Renderer (/sdl-presenter). Two things SDL's renderer
 * cannot do are the point:
 *
 *  - The swap chain is waitable, so nothing blocks inside Present(). The
 *    caller waits on waitHandle() instead, and can keep uploading newer frames
 *    while it does: the upload of frame N+1 overlaps the vsync wait of frame N.
 *  - Uploads go through a small ring of persistent staging textures. SDL's
 *    D3D11 renderer allocates and frees one per SDL_UpdateTexture call.
 *
 * With zero copy on, a surface that lives in a shared memory section (see
 * poolSectionProperty) is not copied by the CPU at all: a Direct3D 12 device
 * on the same adapter opens the section as a heap and copies the rects
 * straight into the desktop texture, which the two devices share.
 *
 * It holds the whole desktop in one texture, so a present needs nothing from
 * the source surface. A lost device (driver update, GPU reset) is set up again
 * on the next upload. None of this is thread safe: apart from create() and the
 * destructor it is meant to be driven by one render thread.
 */
class SdlD3D11Presenter
{
  public:
	/* SDL_Surface properties marking a surface as a view of a shared memory
	 * section: the section HANDLE (opened with FILE_MAP_ALL_ACCESS), the
	 * surface's first pixel's offset in it, and a number that changes when the
	 * section does. Without them upload() copies with the CPU. */
	static constexpr auto poolSectionProperty = "freerdp.pool.section";
	static constexpr auto poolOffsetProperty = "freerdp.pool.offset";
	static constexpr auto poolSerialProperty = "freerdp.pool.serial";
	/* SDL_Surface properties with the colour tag of its pixels, see
	 * setColorTag(); 0 if not set. */
	static constexpr auto colorspaceProperty = "freerdp.color.colorspace";
	static constexpr auto eotfProperty = "freerdp.color.eotf";

	/* Where an upload's pixels came from and who copied them. */
	enum class UploadPath
	{
		cpu,              /* by the CPU, from a surface without a section */
		sectionCpu,       /* by the CPU, from a shared memory section */
		section,          /* by the GPU, straight from the section */
		vail,             /* not at all: drawn from the texture the guest drew into */
		vailCrossAdapter, /* by the GPU, through system memory from another adapter */
	};

	/* What an upload did, for the stats overlay. */
	struct UploadInfo
	{
		Uint64 bytes = 0; /* copied, or changed in a VAIL texture */
		UploadPath path = UploadPath::cpu;
	};

	/* hwnd is the window's HWND. nullptr if Direct3D 11 can't be set up.
	 * zeroCopy: use the Direct3D 12 copy where it works. */
	[[nodiscard]] static std::unique_ptr<SdlD3D11Presenter> create(void* hwnd, bool vsync,
	                                                                bool zeroCopy);

	SdlD3D11Presenter(const SdlD3D11Presenter& other) = delete;
	SdlD3D11Presenter(SdlD3D11Presenter&& other) = delete;
	SdlD3D11Presenter& operator=(const SdlD3D11Presenter& other) = delete;
	SdlD3D11Presenter& operator=(SdlD3D11Presenter&& other) = delete;
	~SdlD3D11Presenter();

	/* Where the desktop goes in the window: top left corner and scale, in
	 * window pixels. */
	void setMapping(SDL_Point offset, SDL_FPoint scale);

	/* Copy rects (surface coordinates; empty = everything) out of the surface.
	 * A zero copy may still be reading it when this returns, see
	 * copyPending(). */
	[[nodiscard]] bool upload(SDL_Surface* surface, const std::vector<SDL_Rect>& rects,
	                          UploadInfo* info = nullptr);

	/* VAIL: a w x h texture in DRM format fourcc (ARGB8888 or ABGR2101010)
	 * for the WSL guest to draw into, on the adapter with that LUID, kept as
	 * id until dropShared(). Returns an NT handle to it, which the caller
	 * closes; nullptr if zero copy is off, the format is another, or it
	 * cannot be made. */
	[[nodiscard]] void* createShared(Uint64 id, int w, int h, Uint32 fourcc, Uint32 luidLow,
	                                 Sint32 luidHigh);
	/* Show texture id, whose rects (empty = everything) changed. One on our
	 * adapter is drawn from as it is, one on another is copied. Either way
	 * copyPending() is true until the texture shown before is no longer
	 * read. */
	[[nodiscard]] bool uploadShared(Uint64 id, const std::vector<SDL_Rect>& rects,
	                                UploadInfo* info = nullptr);
	void dropShared(Uint64 id);

	/* The colour tag of what the next draw() shows, as weaselway sends it in
	 * WWDISPLAY_PDU_VAIL_PRESENT: EOTF 2 is PQ, colorspace 9 BT.2020, all
	 * else sRGB. The swap chain's colour space follows it. upload() sets it
	 * from the surface's properties. */
	void setColorTag(Uint32 colorspace, Uint32 eotf);
	/* The SDR white level of the monitor in nits: where the sRGB overlays'
	 * white goes in a PQ swap chain. */
	void setSdrWhite(float nits);

	/* For the stats overlay: the swap chain's colour space, and how Windows
	 * showed the frames since the last call (composed by DWM, or scanned
	 * out), counted from the first call on. */
	[[nodiscard]] const char* colorSpaceName() const;
	[[nodiscard]] std::string compositionMode();

	/* A Win32 HANDLE, signalled when the swap chain takes another frame. Every
	 * present() has to be preceded by one successful wait on it. */
	[[nodiscard]] void* waitHandle() const;

	/* True while a zero copy is still reading its surface. copyHandle() is a
	 * Win32 event, set when the newest copy is done; nullptr without zero
	 * copy. */
	[[nodiscard]] bool copyPending() const;
	[[nodiscard]] void* copyHandle() const;

	/* Draw the desktop to the back buffer; then hand it to the compositor.
	 * Neither waits for vsync. */
	[[nodiscard]] bool draw();
	[[nodiscard]] bool present();

	/* A BGRA32 surface with premultiplied alpha drawn over the top left
	 * corner from the next draw() on; nullptr removes it. With the
	 * SDL_D3D11_OVERLAY_* properties set, it is drawn over a rounded box with
	 * a drop shadow. */
	[[nodiscard]] bool setOverlay(SDL_Surface* surface);
	/* The same, centered at the top edge, or at the bottom edge. It fades in,
	 * and out when surface is nullptr. */
	[[nodiscard]] bool setNotification(SDL_Surface* surface, bool bottom);
	/* The guest's cursor (/sdl-draw-cursor): a BGRA32 surface with
	 * premultiplied alpha and its hotspot, drawn over everything from the next
	 * draw() on, scaled like the desktop; nullptr removes it. */
	[[nodiscard]] bool setCursor(SDL_Surface* surface, SDL_Point hotspot);
	/* Where the cursor's hotspot is, in desktop pixels, and whether it shows. */
	void setCursorPosition(SDL_Point pos, bool visible);
	/* The last draw() was in the middle of a fade: present again soon. */
	[[nodiscard]] bool animating() const;
	/* Rects (window pixels) outlined by the next draw(). */
	void setDamage(const std::vector<SDL_Rect>& rects);

	/* True once after the device was lost and set up again: the desktop
	 * texture is empty and needs a full upload. */
	[[nodiscard]] bool takeRedrawRequest();

  private:
	struct Impl;
	explicit SdlD3D11Presenter(std::unique_ptr<Impl> impl);

	std::unique_ptr<Impl> _impl;
};

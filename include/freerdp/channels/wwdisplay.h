/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Weaselway display information channel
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

#ifndef FREERDP_CHANNEL_WWDISPLAY_H
#define FREERDP_CHANNEL_WWDISPLAY_H

#include <freerdp/api.h>
#include <freerdp/dvc.h>
#include <freerdp/types.h>

/*
 * What weaselwayd needs to know about each monitor of the client's that RDP
 * has no field for, and what the session asks of Windows. The server opens
 * the channel.
 *
 * Every PDU, little endian: UINT16 type, UINT16 monitor, then the body. The
 * monitor is the index into the client's monitor layout, which is also the
 * gfxredir windowId the server draws that monitor into.
 *
 * WWDISPLAY_PDU_REFRESH_RATE: UINT32 refresh rate in millihertz. The
 * physical rate of the monitor, the highest it runs at with variable or
 * dynamic refresh rate. Sent when the channel opens and when it changes.
 *
 * WWDISPLAY_PDU_PRESENT_TIMING: UINT32 frames, INT32 slack in microseconds.
 * How long before the monitor's next vblank the frames were ready to be
 * shown, the 10th percentile over the last @frames frames; negative if they
 * were ready after it. Sent about twice a second while frames arrive and the
 * client waits for vblank, so the server can move its frames in time.
 *
 * WWDISPLAY_PDU_VBLANK_PERIOD: UINT32 nanoseconds from one vblank of the
 * monitor to the next, fitted over some seconds of vblanks; 0 when the
 * client has no measurement it trusts. The rate Windows reports can be off
 * from the real one by a few hundred ppm; with this one the server's vblank
 * keeps its phase to the monitor's. Sent with each new measurement.
 *
 * WWDISPLAY_PDU_INHIBIT, from the server, monitor 0: UINT32 flags. What the
 * session asks Windows not to do: WWDISPLAY_INHIBIT_SYSTEM to sleep,
 * WWDISPLAY_INHIBIT_DISPLAY to turn the display off. Sent when the channel
 * opens if not 0, and on every change. The client holds them for as long as
 * the channel is open.
 *
 * Zero copy over VAIL (WEASELWAY.md): the client makes two GPU textures per
 * monitor, shares them with the VM, and the server draws the frames into
 * them instead of into gfxredir's shared memory.
 *
 * WWDISPLAY_PDU_VAIL_CAPS, monitor 0: UINT32 flags, WWDISPLAY_VAIL_ACTIVE
 * when the client can make textures and share them with the VM
 * (D3DKMTDuplicateHandle). Sent when the channel opens if not 0.
 *
 * WWDISPLAY_PDU_VAIL_TARGET, from the server: UINT32 generation, UINT32
 * width, UINT32 height, UINT32 DRM fourcc, UINT32 LUID low part, INT32 LUID
 * high part. Make two textures of that size and format on that adapter for
 * the monitor and send them back with WWDISPLAY_PDU_VAIL_BUFFER. They
 * replace those of every earlier generation.
 *
 * WWDISPLAY_PDU_VAIL_BUFFER: UINT32 generation, UINT32 index, UINT64 token.
 * Texture @index (0 or 1) of that VAIL_TARGET, shared with the VM as @token.
 * Token 0: it could not be made or shared.
 *
 * WWDISPLAY_PDU_VAIL_PRESENT, from the server: UINT64 presentId, UINT64
 * bufferId (generation << 8 | index), INT32 x, y, width, height, UINT32
 * colorspace, UINT32 eotf. Show that texture, whose part x, y, width, height
 * changed. Colorspace and EOTF say how to read its pixels, as dxgdrm's
 * GET_FRAME has them: 0 and 0 sRGB, 9 and 2 HDR10 (PQ, BT.2020), 9 and 0
 * BT.2020 with gamma 2.2. The ids are gfxredir's: whichever of the two came
 * last is newer. One is in flight at a time per monitor.
 *
 * WWDISPLAY_PDU_VAIL_ACK: UINT64 presentId, UINT32 status. The client shows
 * that present's texture now and reads the monitor's other one no more, so
 * the server may draw into it. A status other than 0: it could not, and the
 * server goes back to gfxredir.
 *
 * The client can draw the guest's cursor itself (/sdl-draw-cursor), where the
 * compositor's cursor plane is, instead of handing the image to Windows.
 *
 * WWDISPLAY_PDU_CURSOR_CAPS, monitor 0: UINT32 flags, WWDISPLAY_CURSOR_DRAWN
 * when the client wants to draw the cursor. Sent when the channel opens if
 * not 0. The server sends the flags it takes back; only then does the client
 * draw.
 *
 * WWDISPLAY_PDU_CURSOR_POSITION, from the server: INT32 x, y, UINT32 flags.
 * The pointer in the monitor's pixels, hotspot included, on every move while
 * the client draws the cursor; the pointer image's hotspot goes there.
 * WWDISPLAY_CURSOR_FRAME_FOLLOWS: the same commit changed the picture, and a
 * frame for the monitor is on its way, which the cursor can wait for.
 *
 * WWDISPLAY_PDU_HDR_INFO: UINT32 flags, UINT32 SDR white level, peak and
 * full-frame peak in nits, UINT32 minimum in 0.0001 nits, 8 x UINT16 red,
 * green, blue and white x, y in 0.00002. What Windows reports for the monitor
 * the client's window is on; WWDISPLAY_HDR_ON, Windows HDR is on there. Sent
 * when the channel opens and on every change.
 */
#define WWDISPLAY_CHANNEL_NAME "wwdisplay"
#define WWDISPLAY_DVC_CHANNEL_NAME "Weaselway::Display"

#define WWDISPLAY_PDU_REFRESH_RATE 1
#define WWDISPLAY_PDU_PRESENT_TIMING 2
#define WWDISPLAY_PDU_INHIBIT 3
#define WWDISPLAY_PDU_VAIL_CAPS 4
#define WWDISPLAY_PDU_VAIL_TARGET 5
#define WWDISPLAY_PDU_VAIL_PRESENT 6
#define WWDISPLAY_PDU_VAIL_ACK 7
#define WWDISPLAY_PDU_VAIL_BUFFER 8
#define WWDISPLAY_PDU_VBLANK_PERIOD 9
#define WWDISPLAY_PDU_CURSOR_CAPS 10
#define WWDISPLAY_PDU_CURSOR_POSITION 11
#define WWDISPLAY_PDU_HDR_INFO 12

#define WWDISPLAY_INHIBIT_SYSTEM 0x1
#define WWDISPLAY_INHIBIT_DISPLAY 0x2

#define WWDISPLAY_VAIL_ACTIVE 0x1

#define WWDISPLAY_CURSOR_DRAWN 0x1         /* CURSOR_CAPS */
#define WWDISPLAY_CURSOR_FRAME_FOLLOWS 0x1 /* CURSOR_POSITION */

#define WWDISPLAY_HDR_ON 0x1 /* HDR_INFO */

#define WWDISPLAY_MAX_MONITORS 16

/* The body of WWDISPLAY_PDU_HDR_INFO. */
typedef struct
{
	UINT32 flags; /* WWDISPLAY_HDR_* */
	UINT32 sdrWhite;
	UINT32 maxLuminance;
	UINT32 maxFullFrame;
	UINT32 minLuminance;
	UINT16 primaries[8];
} WWDISPLAY_HDR_INFO;

#endif /* FREERDP_CHANNEL_WWDISPLAY_H */

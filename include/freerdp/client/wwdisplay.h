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

#ifndef FREERDP_CHANNEL_WWDISPLAY_CLIENT_WWDISPLAY_H
#define FREERDP_CHANNEL_WWDISPLAY_CLIENT_WWDISPLAY_H

#include <freerdp/channels/wwdisplay.h>

#ifdef __cplusplus
extern "C"
{
#endif

	typedef struct s_wwdisplay_client_context WwDisplayClientContext;

	/* Remembers the rate of a monitor (< WWDISPLAY_MAX_MONITORS) and sends it
	 * if the server has opened the channel; otherwise it goes out when the
	 * server does. 0 is not sent. */
	typedef UINT (*pcWwDisplaySetRefreshRate)(WwDisplayClientContext* context, UINT16 monitor,
	                                          UINT32 refresh_mhz);

	/* Remembers the HDR info of a monitor (< WWDISPLAY_MAX_MONITORS) and sends
	 * it like the refresh rate, when it changes. */
	typedef UINT (*pcWwDisplaySetHdrInfo)(WwDisplayClientContext* context, UINT16 monitor,
	                                      const WWDISPLAY_HDR_INFO* info);

	/* Sends WWDISPLAY_PDU_PRESENT_TIMING if the server has the channel open;
	 * otherwise it is dropped. */
	typedef UINT (*pcWwDisplaySendPresentTiming)(WwDisplayClientContext* context, UINT16 monitor,
	                                             UINT32 frames, INT32 slack_us);

	/* Sends WWDISPLAY_PDU_VBLANK_PERIOD if the server has the channel open;
	 * otherwise it is dropped. */
	typedef UINT (*pcWwDisplaySendVBlankPeriod)(WwDisplayClientContext* context, UINT16 monitor,
	                                            UINT32 period_ns);

	/* Set by the client: the server's WWDISPLAY_INHIBIT_* flags, on the channel's
	 * thread. 0 again when the channel closes. */
	typedef void (*pcWwDisplayInhibit)(WwDisplayClientContext* context, UINT32 flags);

	/* Remembers WWDISPLAY_VAIL_* flags and sends them like the refresh rate. */
	typedef UINT (*pcWwDisplaySetVail)(WwDisplayClientContext* context, UINT32 flags);

	/* Remembers WWDISPLAY_CURSOR_* flags and sends them like the VAIL flags. */
	typedef UINT (*pcWwDisplaySetCursorCaps)(WwDisplayClientContext* context, UINT32 flags);

	/* Set by the client: the WWDISPLAY_CURSOR_* flags the server took, 0 when
	 * the channel closes; and WWDISPLAY_PDU_CURSOR_POSITION. On the channel's
	 * thread. */
	typedef void (*pcWwDisplayCursorCaps)(WwDisplayClientContext* context, UINT32 flags);
	typedef void (*pcWwDisplayCursorPosition)(WwDisplayClientContext* context, UINT16 monitor,
	                                          INT32 x, INT32 y, UINT32 flags);

	/* Sends WWDISPLAY_PDU_VAIL_ACK if the server has the channel open. */
	typedef UINT (*pcWwDisplaySendVailAck)(WwDisplayClientContext* context, UINT16 monitor,
	                                       UINT64 presentId, UINT32 status);

	/* Sends WWDISPLAY_PDU_VAIL_BUFFER if the server has the channel open. */
	typedef UINT (*pcWwDisplaySendVailBuffer)(WwDisplayClientContext* context, UINT16 monitor,
	                                          UINT32 generation, UINT32 index, UINT64 token);

	/* Set by the client: WWDISPLAY_PDU_VAIL_TARGET and _PRESENT, on the
	 * channel's thread. */
	typedef void (*pcWwDisplayVailTarget)(WwDisplayClientContext* context, UINT16 monitor,
	                                      UINT32 generation, UINT32 width, UINT32 height,
	                                      UINT32 format, UINT32 luidLow, INT32 luidHigh);
	typedef void (*pcWwDisplayVailPresent)(WwDisplayClientContext* context, UINT16 monitor,
	                                       UINT64 presentId, UINT64 bufferId, INT32 x, INT32 y,
	                                       INT32 width, INT32 height, UINT32 colorspace,
	                                       UINT32 eotf);

	struct s_wwdisplay_client_context
	{
		void* handle;
		void* custom;

		pcWwDisplaySetRefreshRate SetRefreshRate;
		pcWwDisplaySendPresentTiming SendPresentTiming;
		pcWwDisplayInhibit Inhibit;
		pcWwDisplaySetVail SetVail;
		pcWwDisplaySendVailAck SendVailAck;
		pcWwDisplaySendVailBuffer SendVailBuffer;
		pcWwDisplayVailTarget VailTarget;
		pcWwDisplayVailPresent VailPresent;
		pcWwDisplaySendVBlankPeriod SendVBlankPeriod;
		pcWwDisplaySetCursorCaps SetCursorCaps;
		pcWwDisplayCursorCaps CursorCaps;
		pcWwDisplayCursorPosition CursorPosition;
		pcWwDisplaySetHdrInfo SetHdrInfo;
	};

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_CHANNEL_WWDISPLAY_CLIENT_WWDISPLAY_H */

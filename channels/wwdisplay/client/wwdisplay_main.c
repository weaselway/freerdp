/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Weaselway display information channel, see freerdp/channels/wwdisplay.h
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

#include <freerdp/config.h>

#include <winpr/assert.h>
#include <winpr/synch.h>
#include <winpr/stream.h>

#include <freerdp/client/channels.h>
#include <freerdp/channels/log.h>
#include <freerdp/client/wwdisplay.h>

#define TAG CHANNELS_TAG("wwdisplay.client")

typedef struct
{
	GENERIC_DYNVC_PLUGIN base;
	WwDisplayClientContext* context;

	/* The client sets the rate on its own thread, the channel opens and
	 * closes on the channel thread. */
	CRITICAL_SECTION lock;
	IWTSVirtualChannel* channel; /* while the server has it open */
	UINT32 refresh_mhz[WWDISPLAY_MAX_MONITORS]; /* 0 until the client knows it */
	UINT32 vail_flags;
	UINT32 cursor_flags;
	BOOL hdr_known[WWDISPLAY_MAX_MONITORS];
	WWDISPLAY_HDR_INFO hdr[WWDISPLAY_MAX_MONITORS];
} WWDISPLAY_PLUGIN;

/* Under the lock. */
static UINT wwdisplay_send_hdr_info(WWDISPLAY_PLUGIN* ww, UINT16 monitor)
{
	BYTE pdu[40];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	const WWDISPLAY_HDR_INFO* info = &ww->hdr[monitor];

	if (!ww->channel || !ww->hdr_known[monitor])
		return CHANNEL_RC_OK;

	Stream_Write_UINT16(s, WWDISPLAY_PDU_HDR_INFO);
	Stream_Write_UINT16(s, monitor);
	Stream_Write_UINT32(s, info->flags);
	Stream_Write_UINT32(s, info->sdrWhite);
	Stream_Write_UINT32(s, info->maxLuminance);
	Stream_Write_UINT32(s, info->maxFullFrame);
	Stream_Write_UINT32(s, info->minLuminance);
	for (size_t i = 0; i < ARRAYSIZE(info->primaries); i++)
		Stream_Write_UINT16(s, info->primaries[i]);

	WLog_Print(ww->base.log, WLOG_DEBUG,
	           "monitor %" PRIu16 ": HDR 0x%" PRIx32 ", SDR white %" PRIu32 " nits, peak %" PRIu32
	           " nits",
	           monitor, info->flags, info->sdrWhite, info->maxLuminance);
	return ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
}

/* Under the lock. */
static UINT wwdisplay_send_cursor_caps(WWDISPLAY_PLUGIN* ww)
{
	BYTE pdu[8];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));

	if (!ww->channel || ww->cursor_flags == 0)
		return CHANNEL_RC_OK;

	Stream_Write_UINT16(s, WWDISPLAY_PDU_CURSOR_CAPS);
	Stream_Write_UINT16(s, 0);
	Stream_Write_UINT32(s, ww->cursor_flags);
	return ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
}

/* Under the lock. */
static UINT wwdisplay_send_vail_caps(WWDISPLAY_PLUGIN* ww)
{
	BYTE pdu[8];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));

	if (!ww->channel || ww->vail_flags == 0)
		return CHANNEL_RC_OK;

	Stream_Write_UINT16(s, WWDISPLAY_PDU_VAIL_CAPS);
	Stream_Write_UINT16(s, 0);
	Stream_Write_UINT32(s, ww->vail_flags);
	return ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
}

/* Under the lock. */
static UINT wwdisplay_send_refresh_rate(WWDISPLAY_PLUGIN* ww, UINT16 monitor)
{
	BYTE pdu[8];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));

	if (!ww->channel || ww->refresh_mhz[monitor] == 0)
		return CHANNEL_RC_OK;

	Stream_Write_UINT16(s, WWDISPLAY_PDU_REFRESH_RATE);
	Stream_Write_UINT16(s, monitor);
	Stream_Write_UINT32(s, ww->refresh_mhz[monitor]);

	WLog_Print(ww->base.log, WLOG_DEBUG, "monitor %" PRIu16 ": refresh rate %" PRIu32 " mHz",
	           monitor, ww->refresh_mhz[monitor]);
	return ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
}

static void wwdisplay_inhibit(WWDISPLAY_PLUGIN* ww, UINT32 flags)
{
	WLog_Print(ww->base.log, WLOG_DEBUG, "inhibit 0x%08" PRIx32, flags);
	if (ww->context->Inhibit)
		ww->context->Inhibit(ww->context, flags);
}

static UINT wwdisplay_on_data_received(IWTSVirtualChannelCallback* pChannelCallback, wStream* data)
{
	GENERIC_CHANNEL_CALLBACK* callback = (GENERIC_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)callback->plugin;
	WINPR_ASSERT(ww);

	if (!Stream_CheckAndLogRequiredLengthWLog(ww->base.log, data, 4))
		return ERROR_INVALID_DATA;
	const UINT16 type = Stream_Get_UINT16(data);
	const UINT16 monitor = Stream_Get_UINT16(data);

	if (type == WWDISPLAY_PDU_VAIL_TARGET)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(ww->base.log, data, 24))
			return ERROR_INVALID_DATA;
		const UINT32 generation = Stream_Get_UINT32(data);
		const UINT32 width = Stream_Get_UINT32(data);
		const UINT32 height = Stream_Get_UINT32(data);
		const UINT32 format = Stream_Get_UINT32(data);
		const UINT32 luidLow = Stream_Get_UINT32(data);
		const INT32 luidHigh = Stream_Get_INT32(data);
		WLog_Print(ww->base.log, WLOG_DEBUG,
		           "monitor %" PRIu16 ": VAIL target %" PRIu32 ", %" PRIu32 "x%" PRIu32
		           " on %08" PRIx32 ":%08" PRIx32,
		           monitor, generation, width, height, (UINT32)luidHigh, luidLow);
		if (ww->context->VailTarget)
			ww->context->VailTarget(ww->context, monitor, generation, width, height, format,
			                        luidLow, luidHigh);
		return CHANNEL_RC_OK;
	}
	if (type == WWDISPLAY_PDU_VAIL_PRESENT)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(ww->base.log, data, 32))
			return ERROR_INVALID_DATA;
		const UINT64 presentId = Stream_Get_UINT64(data);
		const UINT64 bufferId = Stream_Get_UINT64(data);
		const INT32 x = Stream_Get_INT32(data);
		const INT32 y = Stream_Get_INT32(data);
		const INT32 width = Stream_Get_INT32(data);
		const INT32 height = Stream_Get_INT32(data);
		UINT32 colorspace = 0;
		UINT32 eotf = 0;
		if (Stream_GetRemainingLength(data) >= 8)
		{
			colorspace = Stream_Get_UINT32(data);
			eotf = Stream_Get_UINT32(data);
		}
		if (ww->context->VailPresent)
			ww->context->VailPresent(ww->context, monitor, presentId, bufferId, x, y, width, height,
			                         colorspace, eotf);
		return CHANNEL_RC_OK;
	}

	if (type == WWDISPLAY_PDU_CURSOR_POSITION)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(ww->base.log, data, 12))
			return ERROR_INVALID_DATA;
		const INT32 x = Stream_Get_INT32(data);
		const INT32 y = Stream_Get_INT32(data);
		const UINT32 flags = Stream_Get_UINT32(data);
		if (ww->context->CursorPosition)
			ww->context->CursorPosition(ww->context, monitor, x, y, flags);
		return CHANNEL_RC_OK;
	}
	if (type == WWDISPLAY_PDU_CURSOR_CAPS)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(ww->base.log, data, 4))
			return ERROR_INVALID_DATA;
		const UINT32 flags = Stream_Get_UINT32(data);
		WLog_Print(ww->base.log, WLOG_DEBUG, "cursor caps 0x%08" PRIx32 " taken", flags);
		if (ww->context->CursorCaps)
			ww->context->CursorCaps(ww->context, flags);
		return CHANNEL_RC_OK;
	}

	/* Other types are for a newer client. */
	if (type != WWDISPLAY_PDU_INHIBIT)
		return CHANNEL_RC_OK;
	if (!Stream_CheckAndLogRequiredLengthWLog(ww->base.log, data, 4))
		return ERROR_INVALID_DATA;
	wwdisplay_inhibit(ww, Stream_Get_UINT32(data));
	return CHANNEL_RC_OK;
}

static UINT wwdisplay_on_open(IWTSVirtualChannelCallback* pChannelCallback)
{
	GENERIC_CHANNEL_CALLBACK* callback = (GENERIC_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)callback->plugin;
	WINPR_ASSERT(ww);

	EnterCriticalSection(&ww->lock);
	ww->channel = callback->channel;
	UINT rc = CHANNEL_RC_OK;
	for (UINT16 i = 0; (i < WWDISPLAY_MAX_MONITORS) && (rc == CHANNEL_RC_OK); i++)
		rc = wwdisplay_send_refresh_rate(ww, i);
	for (UINT16 i = 0; (i < WWDISPLAY_MAX_MONITORS) && (rc == CHANNEL_RC_OK); i++)
		rc = wwdisplay_send_hdr_info(ww, i);
	if (rc == CHANNEL_RC_OK)
		rc = wwdisplay_send_vail_caps(ww);
	if (rc == CHANNEL_RC_OK)
		rc = wwdisplay_send_cursor_caps(ww);
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	GENERIC_CHANNEL_CALLBACK* callback = (GENERIC_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)callback->plugin;
	WINPR_ASSERT(ww);

	EnterCriticalSection(&ww->lock);
	if (ww->channel == callback->channel)
		ww->channel = nullptr;
	LeaveCriticalSection(&ww->lock);
	wwdisplay_inhibit(ww, 0);
	/* Nobody tells the client where the cursor is any more. */
	if (ww->context->CursorCaps)
		ww->context->CursorCaps(ww->context, 0);

	if (ww->base.listener_callback && ww->base.listener_callback->channel_callback == callback)
		ww->base.listener_callback->channel_callback = nullptr;
	free(callback);
	return CHANNEL_RC_OK;
}

static UINT wwdisplay_set_refresh_rate(WwDisplayClientContext* context, UINT16 monitor,
                                       UINT32 refresh_mhz)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	if (monitor >= WWDISPLAY_MAX_MONITORS)
		return ERROR_INVALID_PARAMETER;

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (refresh_mhz != ww->refresh_mhz[monitor])
	{
		ww->refresh_mhz[monitor] = refresh_mhz;
		rc = wwdisplay_send_refresh_rate(ww, monitor);
	}
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_set_hdr_info(WwDisplayClientContext* context, UINT16 monitor,
                                   const WWDISPLAY_HDR_INFO* info)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(info);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	if (monitor >= WWDISPLAY_MAX_MONITORS)
		return ERROR_INVALID_PARAMETER;

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (!ww->hdr_known[monitor] || (memcmp(info, &ww->hdr[monitor], sizeof(*info)) != 0))
	{
		ww->hdr[monitor] = *info;
		ww->hdr_known[monitor] = TRUE;
		rc = wwdisplay_send_hdr_info(ww, monitor);
	}
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_send_present_timing(WwDisplayClientContext* context, UINT16 monitor,
                                          UINT32 frames, INT32 slack_us)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	BYTE pdu[12];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT16(s, WWDISPLAY_PDU_PRESENT_TIMING);
	Stream_Write_UINT16(s, monitor);
	Stream_Write_UINT32(s, frames);
	Stream_Write_INT32(s, slack_us);

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (ww->channel)
		rc = ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_send_vblank_period(WwDisplayClientContext* context, UINT16 monitor,
                                         UINT32 period_ns)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	BYTE pdu[8];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT16(s, WWDISPLAY_PDU_VBLANK_PERIOD);
	Stream_Write_UINT16(s, monitor);
	Stream_Write_UINT32(s, period_ns);

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (ww->channel)
		rc = ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_set_vail(WwDisplayClientContext* context, UINT32 flags)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (flags != ww->vail_flags)
	{
		ww->vail_flags = flags;
		rc = wwdisplay_send_vail_caps(ww);
	}
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_set_cursor_caps(WwDisplayClientContext* context, UINT32 flags)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (flags != ww->cursor_flags)
	{
		ww->cursor_flags = flags;
		rc = wwdisplay_send_cursor_caps(ww);
	}
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_send_vail_ack(WwDisplayClientContext* context, UINT16 monitor,
                                    UINT64 presentId, UINT32 status)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	BYTE pdu[16];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT16(s, WWDISPLAY_PDU_VAIL_ACK);
	Stream_Write_UINT16(s, monitor);
	Stream_Write_UINT64(s, presentId);
	Stream_Write_UINT32(s, status);

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (ww->channel)
		rc = ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_send_vail_buffer(WwDisplayClientContext* context, UINT16 monitor,
                                       UINT32 generation, UINT32 index, UINT64 token)
{
	WINPR_ASSERT(context);
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)context->handle;
	WINPR_ASSERT(ww);

	BYTE pdu[20];
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT16(s, WWDISPLAY_PDU_VAIL_BUFFER);
	Stream_Write_UINT16(s, monitor);
	Stream_Write_UINT32(s, generation);
	Stream_Write_UINT32(s, index);
	Stream_Write_UINT64(s, token);

	UINT rc = CHANNEL_RC_OK;
	EnterCriticalSection(&ww->lock);
	if (ww->channel)
		rc = ww->channel->Write(ww->channel, sizeof(pdu), pdu, nullptr);
	LeaveCriticalSection(&ww->lock);
	return rc;
}

static UINT wwdisplay_plugin_initialize(GENERIC_DYNVC_PLUGIN* base,
                                        WINPR_ATTR_UNUSED rdpContext* rcontext,
                                        WINPR_ATTR_UNUSED rdpSettings* settings)
{
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)base;
	WINPR_ASSERT(ww);

	WwDisplayClientContext* context =
	    (WwDisplayClientContext*)calloc(1, sizeof(WwDisplayClientContext));
	if (!context)
		return CHANNEL_RC_NO_MEMORY;

	if (!InitializeCriticalSectionAndSpinCount(&ww->lock, 0))
	{
		free(context);
		return ERROR_INTERNAL_ERROR;
	}

	context->handle = ww;
	context->SetRefreshRate = wwdisplay_set_refresh_rate;
	context->SetHdrInfo = wwdisplay_set_hdr_info;
	context->SendPresentTiming = wwdisplay_send_present_timing;
	context->SendVBlankPeriod = wwdisplay_send_vblank_period;
	context->SetVail = wwdisplay_set_vail;
	context->SetCursorCaps = wwdisplay_set_cursor_caps;
	context->SendVailAck = wwdisplay_send_vail_ack;
	context->SendVailBuffer = wwdisplay_send_vail_buffer;
	ww->base.iface.pInterface = ww->context = context;
	return CHANNEL_RC_OK;
}

static void wwdisplay_plugin_terminated(GENERIC_DYNVC_PLUGIN* base)
{
	WWDISPLAY_PLUGIN* ww = (WWDISPLAY_PLUGIN*)base;
	WINPR_ASSERT(ww);

	if (!ww->context)
		return;
	DeleteCriticalSection(&ww->lock);
	free(ww->context);
}

static const IWTSVirtualChannelCallback wwdisplay_callbacks = { wwdisplay_on_data_received,
	                                                            wwdisplay_on_open,
	                                                            wwdisplay_on_close, nullptr };

FREERDP_ENTRY_POINT(UINT VCAPITYPE wwdisplay_DVCPluginEntry(IDRDYNVC_ENTRY_POINTS* pEntryPoints))
{
	return freerdp_generic_DVCPluginEntry(pEntryPoints, TAG, WWDISPLAY_DVC_CHANNEL_NAME,
	                                      sizeof(WWDISPLAY_PLUGIN),
	                                      sizeof(GENERIC_CHANNEL_CALLBACK), &wwdisplay_callbacks,
	                                      wwdisplay_plugin_initialize, wwdisplay_plugin_terminated);
}

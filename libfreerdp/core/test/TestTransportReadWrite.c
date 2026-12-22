#include <stdio.h>
#include <errno.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/transport_io.h>

#include "../transport.h"

/* A healthy connection on which no data arrives: every read would block, every write succeeds.
 * One thread writes while the other reads, and the reader must not take the connection for
 * broken. */
#define READS 1000000

static HANDLE s_layerEvent = nullptr;
static HANDLE s_stopEvent = nullptr;

WINPR_ATTR_NODISCARD
static int layer_read(WINPR_ATTR_UNUSED void* userContext, WINPR_ATTR_UNUSED void* data,
                      WINPR_ATTR_UNUSED int bytes)
{
	errno = EAGAIN;
	return -1;
}

WINPR_ATTR_NODISCARD
static int layer_write(WINPR_ATTR_UNUSED void* userContext, WINPR_ATTR_UNUSED const void* data,
                       int bytes)
{
	return bytes;
}

WINPR_ATTR_NODISCARD
static BOOL layer_wait(WINPR_ATTR_UNUSED void* userContext, WINPR_ATTR_UNUSED BOOL waitWrite,
                       WINPR_ATTR_UNUSED DWORD timeout)
{
	return TRUE;
}

WINPR_ATTR_NODISCARD
static HANDLE layer_get_event(WINPR_ATTR_UNUSED void* userContext)
{
	return s_layerEvent;
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI writer(LPVOID arg)
{
	rdpTransport* transport = arg;
	DWORD rc = 0;

	wStream* s = transport_send_stream_init(transport, 16);
	if (!s)
		return 1;

	while (WaitForSingleObject(s_stopEvent, 0) != WAIT_OBJECT_0)
	{
		for (size_t x = 0; x < 1000; x++)
		{
			Stream_ResetPosition(s);
			Stream_Write_UINT32(s, 0x12345678);
			if (transport_write(transport, s) < 0)
			{
				(void)fprintf(stderr, "a write failed\n");
				rc = 1;
				goto out;
			}
		}
	}

out:
	Stream_Free(s, TRUE);
	return rc;
}

int TestTransportReadWrite(int argc, char* argv[])
{
	int rc = -1;
	HANDLE thread = nullptr;
	rdpTransportLayer* layer = nullptr;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&clientEntryPoints);
	if (!context)
		return -1;

	s_layerEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	s_stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!s_layerEvent || !s_stopEvent)
		goto fail;

	rdpTransport* transport = freerdp_get_transport(context);
	if (!transport)
		goto fail;

	layer = transport_layer_new(transport, 0);
	if (!layer)
		goto fail;
	layer->Read = layer_read;
	layer->Write = layer_write;
	layer->Wait = layer_wait;
	layer->GetEvent = layer_get_event;

	if (!transport_attach_layer(transport, layer))
		goto fail;
	layer = nullptr; /* the transport owns it now */

	if (!transport_set_blocking_mode(transport, FALSE))
		goto fail;

	thread = CreateThread(nullptr, 0, writer, transport, 0, nullptr);
	if (!thread)
		goto fail;

	rc = 0;
	for (size_t x = 0; x < READS; x++)
	{
		if (transport_check_fds(transport) < 0)
		{
			(void)fprintf(stderr, "read %" PRIuz " without data closed the connection\n", x);
			rc = -1;
			break;
		}
	}

	{
		DWORD status = 1;
		(void)SetEvent(s_stopEvent);
		(void)WaitForSingleObject(thread, INFINITE);
		if (!GetExitCodeThread(thread, &status) || (status != 0))
			rc = -1;
	}

fail:
	if (thread)
		(void)CloseHandle(thread);
	transport_layer_free(layer);
	freerdp_client_context_free(context);
	if (s_layerEvent)
		(void)CloseHandle(s_layerEvent);
	if (s_stopEvent)
		(void)CloseHandle(s_stopEvent);
	s_layerEvent = nullptr;
	s_stopEvent = nullptr;
	return rc;
}

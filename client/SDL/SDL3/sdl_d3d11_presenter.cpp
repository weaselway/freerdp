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

#include "sdl_d3d11_presenter.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

#define COBJMACROS
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <d3dcompiler.h>

namespace
{
	/* The mingw headers ship wrl only in newer releases, and all that is
	 * needed is Release() on scope exit. */
	template <typename T> class ComPtr
	{
	  public:
		ComPtr() = default;
		ComPtr(const ComPtr& other) = delete;
		ComPtr& operator=(const ComPtr& other) = delete;
		~ComPtr()
		{
			reset();
		}

		void reset()
		{
			if (_ptr)
				_ptr->Release();
			_ptr = nullptr;
		}

		[[nodiscard]] T* get() const
		{
			return _ptr;
		}

		T* operator->() const
		{
			return _ptr;
		}

		explicit operator bool() const
		{
			return _ptr != nullptr;
		}

		/* For out parameters; drops what is held. */
		T** put()
		{
			reset();
			return &_ptr;
		}

	  private:
		T* _ptr = nullptr;
	};

	bool failed(HRESULT hr, const char* what)
	{
		if (SUCCEEDED(hr))
			return false;
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: %s failed: 0x%08lx", what,
		             static_cast<unsigned long>(hr));
		return true;
	}

	/* One triangle covering the viewport, generated from the vertex id so no
	 * vertex buffer or input layout is needed. */
	const char vertexShader[] =
	    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
	    "VSOut main(uint id : SV_VertexID) {\n"
	    "  VSOut o;\n"
	    "  o.uv = float2((id << 1) & 2, id & 2);\n"
	    "  o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
	    "  return o;\n"
	    "}\n";

	/* The texture over a rounded box over its shadow, all premultiplied, so
	 * fading scales all four channels. Laid out like OverlayParams. The box is
	 * antialiased over one pixel, the shadow fades out over the blur.
	 *
	 * The overlays are sRGB. For a swap chain in another colour space
	 * (OverlayParams::mode) output() converts them: BT.709 to BT.2020 in
	 * linear light, then PQ with sRGB white at sdrWhite nits, or gamma 2.2. */
	const char overlayShader[] =
	    "Texture2D tex : register(t0);\n"
	    "SamplerState smp : register(s0);\n"
	    "cbuffer params : register(b0) {\n"
	    "  float alpha; float boxAlpha; float shadowAlpha; float radius;\n"
	    "  float4 box; float3 color; float blur; float drop; float2 size; float mode;\n"
	    "  float sdrWhite;\n"
	    "};\n"
	    "static const float3x3 bt709to2020 = {\n"
	    "  0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956 };\n"
	    "float4 output(float4 c) {\n"
	    "  if (mode == 0 || c.a <= 0) return c;\n"
	    "  float3 v = saturate(c.rgb / c.a);\n"
	    "  if (mode == 1) v = v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);\n"
	    "  else v = pow(v, 2.2);\n"
	    "  v = mul(bt709to2020, v);\n"
	    "  if (mode == 1) {\n"
	    "    float3 y = pow(max(v * sdrWhite / 10000, 0), 0.1593017578125);\n"
	    "    v = pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);\n"
	    "  } else v = pow(max(v, 0), 1 / 2.2);\n"
	    "  return float4(v * c.a, c.a);\n"
	    "}\n"
	    "float dist(float2 p) {\n"
	    "  float2 q = abs(p - box.xy - box.zw / 2) - (box.zw / 2 - radius);\n"
	    "  return length(max(q, 0)) + min(max(q.x, q.y), 0) - radius;\n"
	    "}\n"
	    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
	    "  float2 p = uv * size;\n"
	    "  float b = saturate(0.5 - dist(p)) * boxAlpha;\n"
	    "  float s = saturate(0.5 - dist(p - float2(0, drop)) / blur);\n"
	    "  float shadow = shadowAlpha * s * s * (3 - 2 * s);\n"
	    "  float4 under = float4(color * b, b + shadow * (1 - b));\n"
	    "  float4 t = tex.Sample(smp, uv);\n"
	    "  return output((t + (1 - t.a) * under) * alpha);\n"
	    "}\n";

	/* Alpha is forced: the X in BGRX is not guaranteed to be 0xff. */
	const char pixelShader[] =
	    "Texture2D tex : register(t0);\n"
	    "SamplerState smp : register(s0);\n"
	    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
	    "  return float4(tex.Sample(smp, uv).rgb, 1);\n"
	    "}\n";

	using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
	                                   ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
	                                   ID3DBlob**);

	/* Loaded at run time rather than linked, so a system without the compiler
	 * DLL falls back to the SDL renderer instead of failing to start. */
	CompileFn loadCompiler()
	{
		static HMODULE module = LoadLibraryA("d3dcompiler_47.dll");
		if (!module)
			return nullptr;
		return reinterpret_cast<CompileFn>(
		    reinterpret_cast<void*>(GetProcAddress(module, "D3DCompile")));
	}

	bool compile(const char* source, size_t length, const char* target, ComPtr<ID3DBlob>& blob)
	{
		const auto fn = loadCompiler();
		if (!fn)
		{
			SDL_LogError(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: no d3dcompiler_47.dll");
			return false;
		}

		ComPtr<ID3DBlob> errors;
		const auto hr = fn(source, length, nullptr, nullptr, nullptr, "main", target, 0, 0,
		                   blob.put(), errors.put());
		if (FAILED(hr) && errors)
			SDL_LogError(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: %s",
			             static_cast<const char*>(errors->GetBufferPointer()));
		return !failed(hr, "D3DCompile");
	}

	DXGI_FORMAT textureFormat(SDL_PixelFormat format)
	{
		switch (format)
		{
			case SDL_PIXELFORMAT_BGRA32:
			case SDL_PIXELFORMAT_BGRX32:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case SDL_PIXELFORMAT_RGBA32:
			case SDL_PIXELFORMAT_RGBX32:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case SDL_PIXELFORMAT_ABGR2101010:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			default:
				return DXGI_FORMAT_UNKNOWN;
		}
	}

	/* The desktop texture's format for a guest buffer of this one: the same,
	 * or the typed format of a typeless one, which it copies into as is. */
	DXGI_FORMAT sharedFormat(DXGI_FORMAT format)
	{
		switch (format)
		{
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_B8G8R8X8_TYPELESS:
			case DXGI_FORMAT_B8G8R8X8_UNORM:
				return DXGI_FORMAT_B8G8R8X8_UNORM;
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			default:
				return DXGI_FORMAT_UNKNOWN;
		}
	}

	/* The rects inside a w x h desktop; all of it for none, or when the
	 * texture is new and has no contents yet. */
	std::vector<SDL_Rect> clipRects(const std::vector<SDL_Rect>& rects, int w, int h,
	                                bool recreated)
	{
		const SDL_Rect full{ 0, 0, w, h };
		std::vector<SDL_Rect> clipped;
		if (rects.empty() || recreated)
			clipped.push_back(full);
		else
		{
			for (const auto& rect : rects)
			{
				SDL_Rect r{};
				if (SDL_GetRectIntersection(&rect, &full, &r))
					clipped.push_back(r);
			}
		}
		return clipped;
	}

	Uint64 rectBytes(const std::vector<SDL_Rect>& rects)
	{
		Uint64 bytes = 0;
		for (const auto& r : rects)
			bytes += static_cast<Uint64>(r.w) * static_cast<Uint64>(r.h) * 4;
		return bytes;
	}
} // namespace

struct SdlD3D11Presenter::Impl
{
	/* Enough that the staging texture mapped for a frame is never one the GPU
	 * is still copying out of from an earlier frame. */
	static constexpr size_t stagingCount = 3;

	HWND hwnd = nullptr;
	bool vsync = true;
	bool tearing = false;
	UINT swapFlags = 0;

	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<IDXGISwapChain2> swapChain;
	ComPtr<IDXGISwapChain3> swapChain3;

	/* The colour tag of the frame shown next (see setColorTag()), the swap
	 * chain's colour space, false when it has to be set again, and the
	 * spaces already found unsupported. */
	Uint32 tagColorspace = 0;
	Uint32 tagEotf = 0;
	float sdrWhite = 80.0f;
	DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
	bool spaceSet = false;
	std::vector<DXGI_COLOR_SPACE_TYPE> unsupported;

	/* How Windows showed the frames since compositionMode() was last asked,
	 * by DXGI_FRAME_PRESENTATION_MODE, once it was asked. */
	bool mediaStats = false;
	ComPtr<IDXGISwapChainMedia> media;
	UINT lastStatsPresent = 0;
	std::array<Uint64, 4> modes{};
	Uint64 noStats = 0;
	void countCompositionMode();
	void applyColorSpace();
	ComPtr<ID3D11RenderTargetView> backBuffer;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11PixelShader> overlayPs;
	ComPtr<ID3D11BlendState> overlayBlend;
	/* The overlay shader's constants, OverlayParams. */
	ComPtr<ID3D11Buffer> overlayParams;
	ComPtr<ID3D11SamplerState> sampler;
	struct OverlayParams
	{
		float alpha = 1.0f;
		float boxAlpha = 0.0f;
		float shadowAlpha = 0.0f;
		float radius = 0.0f;
		std::array<float, 4> box = {};
		std::array<float, 3> color = {};
		float blur = 1.0f;
		float drop = 0.0f;
		std::array<float, 2> size = { 1.0f, 1.0f };
		float mode = 0.0f; /* 0 sRGB, 1 PQ, 2 gamma 2.2 BT.2020; see overlayShader */
		float sdrWhite = 80.0f;
		std::array<float, 3> pad = {};
	};
	static_assert(sizeof(OverlayParams) == 80);
	struct Overlay
	{
		ComPtr<ID3D11ShaderResourceView> view;
		int w = 0;
		int h = 0;
		OverlayParams params;
	};
	Overlay overlay;
	Overlay notification;
	/* The guest's cursor, its hotspot, and where that is in desktop pixels. */
	Overlay cursor;
	SDL_Point cursorHot{};
	SDL_Point cursorPos{};
	bool cursorVisible = false;
	bool notificationBottom = false;
	/* When the notification began to fade in, or out with fadingOut. */
	Uint64 notificationSince = 0;
	bool notificationFadingOut = false;
	/* The last draw() was in the middle of a fade. */
	bool animating = false;
	/* One opaque pixel in the damage colour, stretched over each edge. */
	ComPtr<ID3D11ShaderResourceView> damageView;
	std::vector<SDL_Rect> damage;
	bool setOverlay(Overlay& target, SDL_Surface* surface);

	/* Set when a call fails because the device is gone. Everything is
	 * released and set up again, at most once a second. */
	bool lost = false;
	bool redraw = false;
	Uint64 lastRecover = 0;
	HANDLE waitable = nullptr;
	UINT backW = 0;
	UINT backH = 0;

	/* The desktop, and the staging ring it is filled through. */
	ComPtr<ID3D11Texture2D> frame;
	ComPtr<ID3D11ShaderResourceView> frameView;
	std::array<ComPtr<ID3D11Texture2D>, stagingCount> staging;
	size_t stagingNext = 0;
	int frameW = 0;
	int frameH = 0;
	DXGI_FORMAT frameFormat = DXGI_FORMAT_UNKNOWN;

	SDL_Point offset{ 0, 0 };
	SDL_FPoint scale{ 1.0f, 1.0f };

	/* Zero copy: a Direct3D 12 device on the same adapter copies from the
	 * shared memory section into frame, which it opens through an NT handle.
	 * One fence, shared by both devices, orders their work on frame. Set up
	 * in init() when wanted; zeroCopy is false when that or a later copy
	 * failed. */
	bool wantZeroCopy = false;
	bool zeroCopy = false;
	ComPtr<ID3D11DeviceContext4> context4;
	ComPtr<ID3D12Device3> d12;
	ComPtr<ID3D12CommandQueue> queue;
	/* One per copy in flight; slotValue is the fence value that ends its
	 * copy. */
	static constexpr size_t allocatorCount = 3;
	std::array<ComPtr<ID3D12CommandAllocator>, allocatorCount> allocators;
	std::array<UINT64, allocatorCount> slotValue{};
	size_t slotNext = 0;
	ComPtr<ID3D12GraphicsCommandList> list;
	ComPtr<ID3D12Fence> fence;
	ComPtr<ID3D11Fence> fence11;
	UINT64 fenceValue = 0;
	UINT64 copyValue = 0;          /* fenceValue once the newest copy is done */
	HANDLE fenceEvent = nullptr;   /* set when copyValue is reached */
	ComPtr<ID3D12Resource> frame12;
	/* The section as a heap, and a buffer over all of it to copy from. */
	ComPtr<ID3D12Heap> poolHeap;
	ComPtr<ID3D12Resource> poolBuffer;
	void* poolSection = nullptr;
	Uint64 poolSerial = 0;
	bool warnedLayout = false;
	/* Another adapter, which the guest renders on while the display hangs
	 * on ours: its copy queue copies a guest buffer into a cross-adapter
	 * buffer in system memory, and our copy reads it from there after
	 * waiting on a cross-adapter fence. */
	struct Remote
	{
		ComPtr<ID3D12Device> device;
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
		/* On device, and the same fence opened on d12. */
		ComPtr<ID3D12Fence> fence;
		ComPtr<ID3D12Fence> fence12;
		UINT64 fenceValue = 0;
		/* On device, and the same memory opened on d12. */
		ComPtr<ID3D12Heap> heap;
		ComPtr<ID3D12Heap> heap12;
		ComPtr<ID3D12Resource> buffer;
		ComPtr<ID3D12Resource> buffer12;
		UINT bufferW = 0;
		UINT bufferH = 0;
		UINT pitch = 0;
		/* Our fenceValue once our last copy out of buffer is done. */
		UINT64 readValue = 0;

		~Remote()
		{
			if (fence && (fence->GetCompletedValue() < fenceValue))
				(void)fence->SetEventOnCompletion(fenceValue, nullptr);
		}
	};
	std::vector<std::unique_ptr<Remote>> remotes;
	bool remotesListed = false;
	/* The textures the guest draws into, made by createShared(), by id.
	 * One on our adapter is drawn from directly, through texture and view;
	 * one on another adapter (remote set) is copied into frame. */
	struct Shared
	{
		ComPtr<ID3D12Resource> resource;
		Remote* remote = nullptr;
		ComPtr<ID3D11Texture2D> texture;
		ComPtr<ID3D11ShaderResourceView> view;
	};
	std::map<Uint64, Shared> shared;
	/* The entry draw() samples instead of frame, the same size and format. */
	Shared* shown = nullptr;

	~Impl()
	{
		release();
	}

	void release();
	void checkLost();
	bool recover();
	bool init();
	bool createBackBufferView();
	bool resizeIfNeeded();
	bool ensureFrame(int w, int h, DXGI_FORMAT format, bool& recreated);

	bool initZeroCopy(IDXGIAdapter* adapter);
	void releaseZeroCopy();
	void waitCopies();
	void disableZeroCopy(HRESULT hr, const char* what);
	bool copyFromPool(void* section, Uint64 serial, Uint64 offset, int pitch,
	                  const std::vector<SDL_Rect>& rects);
	/* A copy out of buffer laid out like frame, from offset with pitch;
	 * after waitFence reaches waitValue if given. */
	bool copyFromBuffer(ID3D12Resource* buffer, Uint64 offset, int pitch,
	                    const std::vector<SDL_Rect>& rects, ID3D12Fence* waitFence,
	                    UINT64 waitValue);
	HANDLE createShared(Shared& entry, UINT w, UINT h, DXGI_FORMAT format, LUID luid);
	/* Back to drawing frame, with the shown texture's pixels if keep. */
	void unshow(bool keep);
	void listRemotes();
	bool prepareRemote(Remote& remote, UINT w, UINT h);
	bool copyFromShared(const Shared& entry, const std::vector<SDL_Rect>& rects);
	/* Around the CopyTextureRegion calls into frame12 on list. */
	bool beginCopy();
	bool endCopy(ID3D12Fence* waitFence = nullptr, UINT64 waitValue = 0);
	/* Sets fenceEvent once fenceValue is reached. */
	bool trackCopy();
};

bool SdlD3D11Presenter::Impl::initZeroCopy(IDXGIAdapter* adapter)
{
	ComPtr<ID3D11Device5> device5;
	if (failed(device->QueryInterface(IID_PPV_ARGS(device5.put())), "ID3D11Device5") ||
	    failed(context->QueryInterface(IID_PPV_ARGS(context4.put())), "ID3D11DeviceContext4") ||
	    failed(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(d12.put())),
	           "D3D12CreateDevice"))
		return false;

	D3D12_FEATURE_DATA_EXISTING_HEAPS heaps = {};
	if (FAILED(d12->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &heaps, sizeof(heaps))) ||
	    !heaps.Supported)
	{
		SDL_LogInfo(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: no existing heaps, no zero copy");
		return false;
	}

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	if (failed(d12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())),
	           "CreateCommandQueue") ||
	    failed(d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence.put())),
	           "CreateFence"))
		return false;

	HANDLE shared = nullptr;
	if (failed(d12->CreateSharedHandle(fence.get(), nullptr, GENERIC_ALL, nullptr, &shared),
	           "CreateSharedHandle (fence)"))
		return false;
	const auto hr = device5->OpenSharedFence(shared, IID_PPV_ARGS(fence11.put()));
	CloseHandle(shared);
	if (failed(hr, "OpenSharedFence"))
		return false;

	for (auto& allocator : allocators)
	{
		if (failed(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
		                                       IID_PPV_ARGS(allocator.put())),
		           "CreateCommandAllocator"))
			return false;
	}
	if (failed(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].get(),
	                                  nullptr, IID_PPV_ARGS(list.put())),
	           "CreateCommandList") ||
	    failed(list->Close(), "Close"))
		return false;

	fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	fenceValue = 0;
	copyValue = 0;
	slotValue.fill(0);
	slotNext = 0;
	return fenceEvent != nullptr;
}

/* Resources may only go once the GPU is done with them. A removed device
 * completes every value, so this does not hang on one. */
void SdlD3D11Presenter::Impl::waitCopies()
{
	if (fence && (fence->GetCompletedValue() < fenceValue))
		(void)fence->SetEventOnCompletion(fenceValue, nullptr);
}

void SdlD3D11Presenter::Impl::releaseZeroCopy()
{
	waitCopies();
	zeroCopy = false;
	poolBuffer.reset();
	poolHeap.reset();
	poolSection = nullptr;
	poolSerial = 0;
	shown = nullptr;
	shared.clear();
	remotes.clear();
	remotesListed = false;
	frame12.reset();
	if (fenceEvent)
		CloseHandle(fenceEvent);
	fenceEvent = nullptr;
	fence11.reset();
	fence.reset();
	list.reset();
	for (auto& allocator : allocators)
		allocator.reset();
	queue.reset();
	d12.reset();
	context4.reset();
}

/* Zero copy is off from here on; uploads go through the staging ring. */
void SdlD3D11Presenter::Impl::disableZeroCopy(HRESULT hr, const char* what)
{
	SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
	            "d3d11 presenter: %s failed (0x%08lx), zero copy off", what,
	            static_cast<unsigned long>(hr));
	if (d12 && FAILED(d12->GetDeviceRemovedReason()))
		checkLost();
	releaseZeroCopy();
}

bool SdlD3D11Presenter::Impl::copyFromPool(void* section, Uint64 serial, Uint64 offset, int pitch,
                                           const std::vector<SDL_Rect>& rects)
{
	if (!poolHeap || (poolSection != section) || (poolSerial != serial))
	{
		poolBuffer.reset();
		poolHeap.reset();
		poolSection = nullptr;
		auto hr = d12->OpenExistingHeapFromFileMapping(static_cast<HANDLE>(section),
		                                               IID_PPV_ARGS(poolHeap.put()));
		if (FAILED(hr))
		{
			disableZeroCopy(hr, "OpenExistingHeapFromFileMapping");
			return false;
		}

		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = poolHeap->GetDesc().SizeInBytes;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		/* The heap is SHARED_CROSS_ADAPTER; E_INVALIDARG without this. */
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
		hr = d12->CreatePlacedResource(poolHeap.get(), 0, &desc, D3D12_RESOURCE_STATE_COPY_SOURCE,
		                               nullptr, IID_PPV_ARGS(poolBuffer.put()));
		if (FAILED(hr))
		{
			disableZeroCopy(hr, "CreatePlacedResource (pool)");
			return false;
		}
		poolSection = section;
		poolSerial = serial;
	}
	return copyFromBuffer(poolBuffer.get(), offset, pitch, rects, nullptr, 0);
}

bool SdlD3D11Presenter::Impl::copyFromBuffer(ID3D12Resource* buffer, Uint64 offset, int pitch,
                                             const std::vector<SDL_Rect>& rects,
                                             ID3D12Fence* waitFence, UINT64 waitValue)
{
	if (!beginCopy())
		return false;

	D3D12_TEXTURE_COPY_LOCATION src = {};
	src.pResource = buffer;
	src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.PlacedFootprint.Offset = offset;
	src.PlacedFootprint.Footprint = { frameFormat, static_cast<UINT>(frameW),
		                              static_cast<UINT>(frameH), 1, static_cast<UINT>(pitch) };
	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = frame12.get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	for (const auto& r : rects)
	{
		const D3D12_BOX box{ static_cast<UINT>(r.x),       static_cast<UINT>(r.y),       0,
			                 static_cast<UINT>(r.x + r.w), static_cast<UINT>(r.y + r.h), 1 };
		list->CopyTextureRegion(&dst, box.left, box.top, 0, &src, &box);
	}
	return endCopy(waitFence, waitValue);
}

HANDLE SdlD3D11Presenter::Impl::createShared(Shared& entry, UINT w, UINT h, DXGI_FORMAT format,
                                             LUID luid)
{
	const auto same = [&luid](LUID other)
	{ return (other.LowPart == luid.LowPart) && (other.HighPart == luid.HighPart); };
	ID3D12Device* target = d12.get();
	if (!same(d12->GetAdapterLuid()))
	{
		if (!remotesListed)
			listRemotes();
		target = nullptr;
		for (auto& remote : remotes)
		{
			if (same(remote->device->GetAdapterLuid()))
			{
				entry.remote = remote.get();
				target = remote->device.get();
				break;
			}
		}
		if (!target)
		{
			SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
			            "d3d11 presenter: no adapter with LUID %08lx:%08lx for VAIL",
			            static_cast<unsigned long>(luid.HighPart),
			            static_cast<unsigned long>(luid.LowPart));
			return nullptr;
		}
		SDL_LogInfo(SDL_LOG_CATEGORY_RENDER,
		            "d3d11 presenter: the guest draws on another adapter, its frames are "
		            "copied through system memory");
	}

	/* Like the textures the guest imports for itself: shared, and drawn
	 * into by its GPU while ours reads them. */
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = w;
	desc.Height = h;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags =
	    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
	HANDLE handle = nullptr;
	if (failed(target->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
	                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
	                                           IID_PPV_ARGS(entry.resource.put())),
	           "CreateCommittedResource (VAIL)") ||
	    failed(target->CreateSharedHandle(entry.resource.get(), nullptr, GENERIC_ALL, nullptr,
	                                      &handle),
	           "CreateSharedHandle (VAIL)"))
		return nullptr;
	if (entry.remote)
		return handle;

	ComPtr<ID3D11Device1> device1;
	if (failed(device->QueryInterface(IID_PPV_ARGS(device1.put())), "ID3D11Device1") ||
	    failed(device1->OpenSharedResource1(handle, IID_PPV_ARGS(entry.texture.put())),
	           "OpenSharedResource1 (VAIL)") ||
	    failed(device->CreateShaderResourceView(entry.texture.get(), nullptr, entry.view.put()),
	           "CreateShaderResourceView (VAIL)"))
	{
		CloseHandle(handle);
		return nullptr;
	}
	return handle;
}

void SdlD3D11Presenter::Impl::unshow(bool keep)
{
	if (shown && keep)
		context->CopyResource(frame.get(), shown->texture.get());
	shown = nullptr;
}

/* A device on each other hardware adapter, to open guest buffers on. */
void SdlD3D11Presenter::Impl::listRemotes()
{
	remotesListed = true;
	ComPtr<IDXGIFactory1> factory;
	if (failed(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1"))
		return;
	const auto own = d12->GetAdapterLuid();
	ComPtr<IDXGIAdapter1> adapter;
	for (UINT i = 0; factory->EnumAdapters1(i, adapter.put()) != DXGI_ERROR_NOT_FOUND; i++)
	{
		DXGI_ADAPTER_DESC1 desc = {};
		if (FAILED(adapter->GetDesc1(&desc)) || ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) ||
		    ((desc.AdapterLuid.LowPart == own.LowPart) &&
		     (desc.AdapterLuid.HighPart == own.HighPart)))
			continue;
		auto remote = std::make_unique<Remote>();
		if (SUCCEEDED(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_11_0,
		                                IID_PPV_ARGS(remote->device.put()))))
			remotes.push_back(std::move(remote));
	}
}

/* The queue and fence on first use, the buffer for each new size. */
bool SdlD3D11Presenter::Impl::prepareRemote(Remote& remote, UINT w, UINT h)
{
	auto* device = remote.device.get();
	if (!remote.queue)
	{
		D3D12_COMMAND_QUEUE_DESC queueDesc = {};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
		if (failed(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(remote.queue.put())),
		           "CreateCommandQueue (remote)") ||
		    failed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY,
		                                          IID_PPV_ARGS(remote.allocator.put())),
		           "CreateCommandAllocator (remote)") ||
		    failed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY,
		                                     remote.allocator.get(), nullptr,
		                                     IID_PPV_ARGS(remote.list.put())),
		           "CreateCommandList (remote)") ||
		    failed(remote.list->Close(), "Close (remote)") ||
		    failed(device->CreateFence(
		               0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER,
		               IID_PPV_ARGS(remote.fence.put())),
		           "CreateFence (remote)"))
		{
			remote.queue.reset();
			return false;
		}
		HANDLE handle = nullptr;
		auto hr =
		    device->CreateSharedHandle(remote.fence.get(), nullptr, GENERIC_ALL, nullptr, &handle);
		if (SUCCEEDED(hr))
		{
			hr = d12->OpenSharedHandle(handle, IID_PPV_ARGS(remote.fence12.put()));
			CloseHandle(handle);
		}
		if (failed(hr, "sharing the remote fence"))
		{
			remote.queue.reset();
			return false;
		}
	}
	if (remote.buffer && (remote.bufferW == w) && (remote.bufferH == h))
		return true;

	/* Our copies out of the old one first. */
	waitCopies();
	remote.buffer12.reset();
	remote.buffer.reset();
	remote.heap12.reset();
	remote.heap.reset();
	remote.pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) &
	               ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
	const UINT64 size = static_cast<UINT64>(remote.pitch) * h;

	/* As in Microsoft's D3D12HeterogeneousMultiadapter sample: a heap
	 * shared across adapters, and a buffer placed in it on each side. */
	D3D12_HEAP_DESC heapDesc = {};
	heapDesc.SizeInBytes = (size + D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1) &
	                       ~static_cast<UINT64>(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
	heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
	heapDesc.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;

	HANDLE handle = nullptr;
	if (failed(device->CreateHeap(&heapDesc, IID_PPV_ARGS(remote.heap.put())),
	           "CreateHeap (cross-adapter)") ||
	    failed(
	        device->CreateSharedHandle(remote.heap.get(), nullptr, GENERIC_ALL, nullptr, &handle),
	        "CreateSharedHandle (cross-adapter heap)"))
	{
		remote.heap.reset();
		return false;
	}
	const auto hr = d12->OpenSharedHandle(handle, IID_PPV_ARGS(remote.heap12.put()));
	CloseHandle(handle);
	if (failed(hr, "OpenSharedHandle (cross-adapter heap)") ||
	    failed(device->CreatePlacedResource(remote.heap.get(), 0, &desc,
	                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
	                                        IID_PPV_ARGS(remote.buffer.put())),
	           "CreatePlacedResource (remote)") ||
	    failed(d12->CreatePlacedResource(remote.heap12.get(), 0, &desc,
	                                     D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
	                                     IID_PPV_ARGS(remote.buffer12.put())),
	           "CreatePlacedResource (cross-adapter)"))
	{
		remote.buffer12.reset();
		remote.buffer.reset();
		remote.heap12.reset();
		remote.heap.reset();
		return false;
	}
	remote.bufferW = w;
	remote.bufferH = h;
	return true;
}

/* The source is in COMMON, the state a shared resource is in between command
 * lists; the copy promotes it to COPY_SOURCE, and it decays back after. */
bool SdlD3D11Presenter::Impl::copyFromShared(const Shared& entry,
                                             const std::vector<SDL_Rect>& rects)
{
	auto* source = entry.resource.get();
	if (entry.remote)
	{
		auto& remote = *entry.remote;
		const auto w = static_cast<UINT>(frameW);
		const auto h = static_cast<UINT>(frameH);
		if (!prepareRemote(remote, w, h))
			return false;
		/* Our last copy out of the buffer, and with it the remote copy
		 * before it, must be done before the buffer is written again. */
		if (fence->GetCompletedValue() < remote.readValue)
			(void)fence->SetEventOnCompletion(remote.readValue, nullptr);
		if (failed(remote.allocator->Reset(), "Reset (remote)") ||
		    failed(remote.list->Reset(remote.allocator.get(), nullptr), "Reset (remote list)"))
			return false;

		D3D12_TEXTURE_COPY_LOCATION src = {};
		src.pResource = source;
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		D3D12_TEXTURE_COPY_LOCATION dst = {};
		dst.pResource = remote.buffer.get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint.Footprint = { frameFormat, w, h, 1, remote.pitch };
		for (const auto& r : rects)
		{
			const D3D12_BOX box{ static_cast<UINT>(r.x),       static_cast<UINT>(r.y),       0,
				                 static_cast<UINT>(r.x + r.w), static_cast<UINT>(r.y + r.h), 1 };
			remote.list->CopyTextureRegion(&dst, box.left, box.top, 0, &src, &box);
		}
		if (failed(remote.list->Close(), "Close (remote)"))
			return false;
		ID3D12CommandList* lists[] = { remote.list.get() };
		remote.queue->ExecuteCommandLists(1, lists);
		remote.queue->Signal(remote.fence.get(), ++remote.fenceValue);

		if (!copyFromBuffer(remote.buffer12.get(), 0, static_cast<int>(remote.pitch), rects,
		                    remote.fence12.get(), remote.fenceValue))
			return false;
		remote.readValue = fenceValue;
		return true;
	}

	if (!beginCopy())
		return false;

	D3D12_TEXTURE_COPY_LOCATION src = {};
	src.pResource = source;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = frame12.get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	for (const auto& r : rects)
	{
		const D3D12_BOX box{ static_cast<UINT>(r.x),       static_cast<UINT>(r.y),       0,
			                 static_cast<UINT>(r.x + r.w), static_cast<UINT>(r.y + r.h), 1 };
		list->CopyTextureRegion(&dst, box.left, box.top, 0, &src, &box);
	}
	return endCopy();
}

bool SdlD3D11Presenter::Impl::beginCopy()
{
	/* Only waits if the GPU is three copies behind. */
	const auto slot = slotNext;
	slotNext = (slotNext + 1) % allocatorCount;
	if (fence->GetCompletedValue() < slotValue[slot])
		(void)fence->SetEventOnCompletion(slotValue[slot], nullptr);
	auto hr = allocators[slot]->Reset();
	if (SUCCEEDED(hr))
		hr = list->Reset(allocators[slot].get(), nullptr);
	if (FAILED(hr))
	{
		disableZeroCopy(hr, "command list Reset");
		return false;
	}
	return true;
}

bool SdlD3D11Presenter::Impl::endCopy(ID3D12Fence* waitFence, UINT64 waitValue)
{
	/* Back to COMMON for Direct3D 11; the copy promoted it to COPY_DEST. */
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = frame12.get();
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	list->ResourceBarrier(1, &barrier);
	auto hr = list->Close();
	if (FAILED(hr))
	{
		disableZeroCopy(hr, "command list Close");
		return false;
	}

	/* The copy waits for Direct3D 11 to be done with frame, and Direct3D 11
	 * work from here on waits for the copy. */
	context4->Signal(fence11.get(), ++fenceValue);
	context->Flush();
	queue->Wait(fence.get(), fenceValue);
	if (waitFence)
		queue->Wait(waitFence, waitValue);
	ID3D12CommandList* lists[] = { list.get() };
	queue->ExecuteCommandLists(1, lists);
	queue->Signal(fence.get(), ++fenceValue);
	context4->Wait(fence11.get(), fenceValue);

	slotValue[(slotNext + allocatorCount - 1) % allocatorCount] = fenceValue;
	return trackCopy();
}

bool SdlD3D11Presenter::Impl::trackCopy()
{
	copyValue = fenceValue;

	/* The caller must not ack the buffer to the server before this fires:
	 * the server may write it again from then on. Reset first, it may still
	 * be set from a copy nobody waited for. */
	(void)ResetEvent(fenceEvent);
	const auto hr = fence->SetEventOnCompletion(copyValue, fenceEvent);
	if (FAILED(hr))
	{
		disableZeroCopy(hr, "SetEventOnCompletion");
		return false;
	}
	return true;
}

void SdlD3D11Presenter::Impl::release()
{
	if (context)
		context->ClearState();
	if (waitable)
		CloseHandle(waitable);
	waitable = nullptr;

	releaseZeroCopy();
	overlay.view.reset();
	notification.view.reset();
	cursor.view.reset();
	damageView.reset();
	frameView.reset();
	frame.reset();
	for (auto& texture : staging)
		texture.reset();
	frameW = 0;
	frameH = 0;
	sampler.reset();
	overlayParams.reset();
	overlayBlend.reset();
	overlayPs.reset();
	ps.reset();
	vs.reset();
	backBuffer.reset();
	swapChain3.reset();
	media.reset();
	spaceSet = false;
	swapChain.reset();
	context.reset();
	device.reset();
}

/* Called when something failed: only a removed device is worth a new start. */
void SdlD3D11Presenter::Impl::checkLost()
{
	if (!device || lost)
		return;
	const auto reason = device->GetDeviceRemovedReason();
	if (reason == S_OK)
		return;
	SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: device lost (0x%08lx)",
	            static_cast<unsigned long>(reason));
	lost = true;
}

bool SdlD3D11Presenter::Impl::recover()
{
	const auto now = SDL_GetTicksNS();
	if ((lastRecover != 0) && (now - lastRecover < 1000000000ull))
		return false;
	lastRecover = now;

	release();
	if (!init())
	{
		release();
		return false;
	}

	SDL_LogInfo(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: device set up again");
	lost = false;
	redraw = true;
	return true;
}

bool SdlD3D11Presenter::Impl::init()
{
	const std::array<D3D_FEATURE_LEVEL, 4> levels = { D3D_FEATURE_LEVEL_11_1,
		                                              D3D_FEATURE_LEVEL_11_0,
		                                              D3D_FEATURE_LEVEL_10_1,
		                                              D3D_FEATURE_LEVEL_10_0 };
	auto hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels.data(),
	                            static_cast<UINT>(levels.size()), D3D11_SDK_VERSION, device.put(),
	                            nullptr, context.put());
	if (hr == E_INVALIDARG)
	{
		/* Systems without the 11.1 runtime reject the whole list. */
		hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels.data() + 1,
		                       static_cast<UINT>(levels.size() - 1), D3D11_SDK_VERSION,
		                       device.put(), nullptr, context.put());
	}
	if (failed(hr, "D3D11CreateDevice"))
		return false;

	ComPtr<IDXGIDevice1> dxgiDevice;
	if (failed(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())), "IDXGIDevice1"))
		return false;
	ComPtr<IDXGIAdapter> adapter;
	if (failed(dxgiDevice->GetAdapter(adapter.put()), "GetAdapter"))
		return false;
	ComPtr<IDXGIFactory2> factory;
	if (failed(adapter->GetParent(IID_PPV_ARGS(factory.put())), "IDXGIFactory2"))
		return false;

	if (wantZeroCopy)
	{
		zeroCopy = initZeroCopy(adapter.get());
		if (!zeroCopy)
			releaseZeroCopy();
		SDL_LogInfo(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: zero copy %s",
		            zeroCopy ? "on" : "unavailable");
	}

	ComPtr<IDXGIFactory5> factory5;
	if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(factory5.put()))))
	{
		BOOL allow = FALSE;
		if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow,
		                                            sizeof(allow))))
			tearing = (allow != FALSE);
	}

	swapFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
	if (tearing)
		swapFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	DXGI_SWAP_CHAIN_DESC1 desc = {};
	/* 10 bits, so that 10-bit and HDR frames keep their precision; it costs
	 * nothing against 8 bits and still scans out directly. */
	desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = 2;
	desc.Scaling = DXGI_SCALING_NONE;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	desc.Flags = swapFlags;

	ComPtr<IDXGISwapChain1> swapChain1;
	if (failed(factory->CreateSwapChainForHwnd(device.get(), hwnd, &desc, nullptr, nullptr,
	                                           swapChain1.put()),
	           "CreateSwapChainForHwnd"))
		return false;
	if (failed(swapChain1->QueryInterface(IID_PPV_ARGS(swapChain.put())), "IDXGISwapChain2"))
		return false;
	/* Without it, everything stays sRGB. */
	(void)swapChain1->QueryInterface(IID_PPV_ARGS(swapChain3.put()));

	/* SDL owns the window, including alt+enter. */
	(void)factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);

	/* One queued frame: with more, a frame waits behind older ones. */
	(void)swapChain->SetMaximumFrameLatency(1);
	waitable = swapChain->GetFrameLatencyWaitableObject();
	if (!waitable)
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: no frame latency waitable");
		return false;
	}

	if (!createBackBufferView())
		return false;

	ComPtr<ID3DBlob> blob;
	if (!compile(vertexShader, sizeof(vertexShader) - 1, "vs_4_0", blob))
		return false;
	if (failed(device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
	                                      vs.put()),
	           "CreateVertexShader"))
		return false;
	if (!compile(pixelShader, sizeof(pixelShader) - 1, "ps_4_0", blob))
		return false;
	if (failed(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
	                                     ps.put()),
	           "CreatePixelShader"))
		return false;
	if (!compile(overlayShader, sizeof(overlayShader) - 1, "ps_4_0", blob))
		return false;
	if (failed(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
	                                     overlayPs.put()),
	           "CreatePixelShader (overlay)"))
		return false;

	/* Premultiplied alpha. */
	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (failed(device->CreateBlendState(&blendDesc, overlayBlend.put()), "CreateBlendState"))
		return false;

	D3D11_BUFFER_DESC paramsDesc = {};
	paramsDesc.ByteWidth = sizeof(OverlayParams);
	paramsDesc.Usage = D3D11_USAGE_DEFAULT;
	paramsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	if (failed(device->CreateBuffer(&paramsDesc, nullptr, overlayParams.put()),
	           "CreateBuffer (overlay params)"))
		return false;

	{
		const UINT32 pink = 0xffff0080; /* BGRA in memory: 80 00 ff ff */
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = 1;
		desc.Height = 1;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA data = {};
		data.pSysMem = &pink;
		data.SysMemPitch = sizeof(pink);
		ComPtr<ID3D11Texture2D> texture;
		if (failed(device->CreateTexture2D(&desc, &data, texture.put()),
		           "CreateTexture2D (damage)") ||
		    failed(device->CreateShaderResourceView(texture.get(), nullptr, damageView.put()),
		           "CreateShaderResourceView (damage)"))
			return false;
	}

	D3D11_SAMPLER_DESC samplerDesc = {};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	return !failed(device->CreateSamplerState(&samplerDesc, sampler.put()), "CreateSamplerState");
}

bool SdlD3D11Presenter::Impl::createBackBufferView()
{
	ComPtr<ID3D11Texture2D> texture;
	if (failed(swapChain->GetBuffer(0, IID_PPV_ARGS(texture.put())), "GetBuffer"))
		return false;

	D3D11_TEXTURE2D_DESC desc = {};
	texture->GetDesc(&desc);
	backW = desc.Width;
	backH = desc.Height;
	return !failed(device->CreateRenderTargetView(texture.get(), nullptr, backBuffer.put()),
	               "CreateRenderTargetView");
}

bool SdlD3D11Presenter::Impl::resizeIfNeeded()
{
	RECT rc = {};
	if (!GetClientRect(hwnd, &rc))
		return true;

	const auto w = static_cast<UINT>(rc.right - rc.left);
	const auto h = static_cast<UINT>(rc.bottom - rc.top);
	/* Minimized. Keep what there is. */
	if ((w == 0) || (h == 0))
		return true;
	if ((w == backW) && (h == backH))
		return true;

	/* Every reference to the old buffers has to go first. */
	context->OMSetRenderTargets(0, nullptr, nullptr);
	backBuffer.reset();
	if (failed(swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, swapFlags), "ResizeBuffers"))
		return false;
	spaceSet = false;
	return createBackBufferView();
}

void SdlD3D11Presenter::Impl::applyColorSpace()
{
	/* weaselway's tags, as dxgdrm has them: EOTF 2 is PQ, colorspace 9
	 * BT.2020. Windows has no colour space for BT.2020 with sRGB's curve. */
	auto wanted = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
	if (tagEotf == 2)
		wanted = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
	else if ((tagColorspace == 9) && (tagEotf == 0))
		wanted = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
	if (!swapChain3 || (spaceSet && (wanted == space)))
		return;

	UINT support = 0;
	if (wanted != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
	    (FAILED(swapChain3->CheckColorSpaceSupport(wanted, &support)) ||
	     !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)))
	{
		if (std::find(unsupported.begin(), unsupported.end(), wanted) == unsupported.end())
		{
			SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
			            "d3d11 presenter: colour space %d not supported, staying sRGB", wanted);
			unsupported.push_back(wanted);
		}
		wanted = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		if (spaceSet && (wanted == space))
			return;
	}
	if (failed(swapChain3->SetColorSpace1(wanted), "SetColorSpace1"))
		return;
	if (!spaceSet || (wanted != space))
		SDL_LogInfo(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: colour space %d", wanted);
	space = wanted;
	spaceSet = true;
}

bool SdlD3D11Presenter::Impl::ensureFrame(int w, int h, DXGI_FORMAT format, bool& recreated)
{
	recreated = false;
	if (frame && (frameW == w) && (frameH == h) && (frameFormat == format))
		return true;

	waitCopies();
	unshow(false);
	frame12.reset();
	frameView.reset();
	frame.reset();
	for (auto& texture : staging)
		texture.reset();
	frameW = 0;
	frameH = 0;

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = static_cast<UINT>(w);
	desc.Height = static_cast<UINT>(h);
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (zeroCopy)
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	if (failed(device->CreateTexture2D(&desc, nullptr, frame.put()), "CreateTexture2D (frame)"))
		return false;
	if (zeroCopy)
	{
		ComPtr<IDXGIResource1> resource;
		HANDLE shared = nullptr;
		auto hr = frame->QueryInterface(IID_PPV_ARGS(resource.put()));
		if (SUCCEEDED(hr))
			hr = resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared);
		if (SUCCEEDED(hr))
		{
			hr = d12->OpenSharedHandle(shared, IID_PPV_ARGS(frame12.put()));
			CloseHandle(shared);
		}
		if (FAILED(hr))
			disableZeroCopy(hr, "sharing the frame texture");
	}
	desc.MiscFlags = 0;
	if (failed(device->CreateShaderResourceView(frame.get(), nullptr, frameView.put()),
	           "CreateShaderResourceView"))
		return false;

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	for (auto& texture : staging)
	{
		if (failed(device->CreateTexture2D(&desc, nullptr, texture.put()),
		           "CreateTexture2D (staging)"))
			return false;
	}

	frameW = w;
	frameH = h;
	frameFormat = format;
	stagingNext = 0;
	recreated = true;
	return true;
}

SdlD3D11Presenter::SdlD3D11Presenter(std::unique_ptr<Impl> impl) : _impl(std::move(impl))
{
}

SdlD3D11Presenter::~SdlD3D11Presenter() = default;

std::unique_ptr<SdlD3D11Presenter> SdlD3D11Presenter::create(void* hwnd, bool vsync,
                                                             bool zeroCopy)
{
	if (!hwnd)
		return nullptr;

	auto impl = std::make_unique<Impl>();
	impl->hwnd = static_cast<HWND>(hwnd);
	impl->vsync = vsync;
	impl->wantZeroCopy = zeroCopy;
	if (!impl->init())
		return nullptr;
	return std::unique_ptr<SdlD3D11Presenter>(new SdlD3D11Presenter(std::move(impl)));
}

void SdlD3D11Presenter::setMapping(SDL_Point offset, SDL_FPoint scale)
{
	_impl->offset = offset;
	_impl->scale = scale;
}

bool SdlD3D11Presenter::upload(SDL_Surface* surface, const std::vector<SDL_Rect>& rects,
                               UploadInfo* info)
{
	if (!surface || !surface->pixels)
		return false;

	const auto format = textureFormat(surface->format);
	if (format == DXGI_FORMAT_UNKNOWN)
	{
		SDL_LogError(SDL_LOG_CATEGORY_RENDER, "d3d11 presenter: unsupported pixel format %s",
		             SDL_GetPixelFormatName(surface->format));
		return false;
	}

	const auto props = SDL_GetSurfaceProperties(surface);
	setColorTag(static_cast<Uint32>(SDL_GetNumberProperty(props, colorspaceProperty, 0)),
	            static_cast<Uint32>(SDL_GetNumberProperty(props, eotfProperty, 0)));

	/* Nothing to draw into until the device is back; not the caller's problem. */
	if (_impl->lost && !_impl->recover())
		return true;

	bool recreated = false;
	if (!_impl->ensureFrame(surface->w, surface->h, format, recreated))
	{
		_impl->checkLost();
		return false;
	}

	_impl->unshow(true);
	const auto clipped = clipRects(rects, surface->w, surface->h, recreated);
	if (clipped.empty())
		return true;

	const size_t bpp = 4;
	const auto copied = rectBytes(clipped);
	auto section = SDL_GetPointerProperty(props, poolSectionProperty, nullptr);
	if (info)
		*info = { copied, section ? UploadPath::sectionCpu : UploadPath::cpu };

	if (_impl->zeroCopy)
	{
		const auto offset = static_cast<Uint64>(SDL_GetNumberProperty(props, poolOffsetProperty, 0));
		const auto serial = static_cast<Uint64>(SDL_GetNumberProperty(props, poolSerialProperty, 0));
		const bool aligned = (surface->pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0) &&
		                     (offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0);
		if (section && !aligned && !_impl->warnedLayout)
		{
			SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
			            "d3d11 presenter: pitch %d or offset %" SDL_PRIu64
			            " not aligned for Direct3D 12, copying with the CPU",
			            surface->pitch, offset);
			_impl->warnedLayout = true;
		}

		if (section && aligned &&
		    _impl->copyFromPool(section, serial, offset, surface->pitch, clipped))
		{
			if (info)
				*info = { copied, UploadPath::section };
			return true;
		}
		/* The device may be gone; otherwise copy this frame the old way. */
		if (_impl->lost)
			return false;
	}

	auto context = _impl->context.get();
	auto staging = _impl->staging[_impl->stagingNext].get();
	_impl->stagingNext = (_impl->stagingNext + 1) % Impl::stagingCount;

	D3D11_MAPPED_SUBRESOURCE mapped = {};
	if (failed(context->Map(staging, 0, D3D11_MAP_WRITE, 0, &mapped), "Map"))
	{
		_impl->checkLost();
		return false;
	}

	for (const auto& r : clipped)
	{
		const auto* src = static_cast<const uint8_t*>(surface->pixels) +
		                  (static_cast<size_t>(r.y) * static_cast<size_t>(surface->pitch)) +
		                  (static_cast<size_t>(r.x) * bpp);
		auto* dst = static_cast<uint8_t*>(mapped.pData) +
		            (static_cast<size_t>(r.y) * mapped.RowPitch) + (static_cast<size_t>(r.x) * bpp);
		const auto length = static_cast<size_t>(r.w) * bpp;

		if ((r.w == surface->w) && (mapped.RowPitch == static_cast<UINT>(surface->pitch)))
			memcpy(dst, src, static_cast<size_t>(surface->pitch) * static_cast<size_t>(r.h));
		else
		{
			for (int y = 0; y < r.h; y++)
			{
				memcpy(dst, src, length);
				src += surface->pitch;
				dst += mapped.RowPitch;
			}
		}
	}
	context->Unmap(staging, 0);

	for (const auto& r : clipped)
	{
		const D3D11_BOX box{ static_cast<UINT>(r.x),       static_cast<UINT>(r.y),       0,
			                 static_cast<UINT>(r.x + r.w), static_cast<UINT>(r.y + r.h), 1 };
		context->CopySubresourceRegion(_impl->frame.get(), 0, box.left, box.top, 0, staging, 0,
		                               &box);
	}

	/* Start the copies now: the caller is about to wait for the swap chain. */
	context->Flush();
	return true;
}

void* SdlD3D11Presenter::createShared(Uint64 id, int w, int h, Uint32 fourcc, Uint32 luidLow,
                                      Sint32 luidHigh)
{
	/* DRM formats as DXGI ones: DRM names the order in a little-endian word,
	 * DXGI the order in memory. */
	constexpr Uint32 drmArgb8888 = 0x34325241;    /* 'AR24' */
	constexpr Uint32 drmAbgr2101010 = 0x30334241; /* 'AB30' */
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	if (fourcc == drmArgb8888)
		format = DXGI_FORMAT_B8G8R8A8_UNORM;
	else if (fourcc == drmAbgr2101010)
		format = DXGI_FORMAT_R10G10B10A2_UNORM;
	else
	{
		SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
		            "d3d11 presenter: no VAIL texture in format 0x%08" SDL_PRIx32, fourcc);
		return nullptr;
	}

	if (_impl->lost && !_impl->recover())
		return nullptr;
	if (!_impl->zeroCopy || (w <= 0) || (h <= 0))
	{
		SDL_LogWarn(SDL_LOG_CATEGORY_RENDER,
		            "d3d11 presenter: no shared %dx%d texture (zero copy %s)", w, h,
		            _impl->zeroCopy ? "on" : "off");
		return nullptr;
	}

	dropShared(id);
	auto& entry = _impl->shared[id];
	auto handle = _impl->createShared(entry, static_cast<UINT>(w), static_cast<UINT>(h), format,
	                                  LUID{ luidLow, luidHigh });
	if (!handle)
		_impl->shared.erase(id);
	return handle;
}

bool SdlD3D11Presenter::uploadShared(Uint64 id, const std::vector<SDL_Rect>& rects,
                                     UploadInfo* info)
{
	if (_impl->lost && !_impl->recover())
		return true;
	if (!_impl->zeroCopy)
		return false;

	/* Gone with a lost device. */
	const auto it = _impl->shared.find(id);
	if (it == _impl->shared.end())
		return false;
	auto& entry = it->second;
	const auto desc = entry.resource->GetDesc();
	const auto format = sharedFormat(desc.Format);
	const auto w = static_cast<int>(desc.Width);
	const auto h = static_cast<int>(desc.Height);
	bool recreated = false;
	if (!_impl->ensureFrame(w, h, format, recreated))
	{
		_impl->checkLost();
		return false;
	}
	/* Sharing the new desktop texture with Direct3D 12 can fail. */
	if (!_impl->zeroCopy)
		return false;

	const auto clipped = clipRects(rects, w, h, recreated);
	if (clipped.empty())
		return true;
	if (entry.view)
	{
		/* Drawn from directly. Once the draws queued so far are done, the
		 * other texture is no longer read. */
		_impl->shown = &entry;
		_impl->context4->Signal(_impl->fence11.get(), ++_impl->fenceValue);
		_impl->context->Flush();
		if (!_impl->trackCopy())
			return false;
	}
	else
	{
		_impl->unshow(true);
		if (!_impl->copyFromShared(entry, clipped))
			return false;
	}
	if (info)
		*info = { rectBytes(clipped),
			      entry.remote ? UploadPath::vailCrossAdapter : UploadPath::vail };
	return true;
}

void SdlD3D11Presenter::dropShared(Uint64 id)
{
	const auto it = _impl->shared.find(id);
	if (it == _impl->shared.end())
		return;
	if (_impl->shown == &it->second)
		_impl->unshow(true);
	/* The copies may still read it. */
	_impl->waitCopies();
	_impl->shared.erase(it);
}

void* SdlD3D11Presenter::waitHandle() const
{
	return _impl->waitable;
}

bool SdlD3D11Presenter::copyPending() const
{
	return _impl->zeroCopy && (_impl->fence->GetCompletedValue() < _impl->copyValue);
}

void* SdlD3D11Presenter::copyHandle() const
{
	return _impl->zeroCopy ? _impl->fenceEvent : nullptr;
}

bool SdlD3D11Presenter::setOverlay(SDL_Surface* surface)
{
	return _impl->setOverlay(_impl->overlay, surface);
}

bool SdlD3D11Presenter::setNotification(SDL_Surface* surface, bool bottom)
{
	/* Hiding fades the one shown out; draw() drops it after. */
	if (!surface)
	{
		if (_impl->notification.view && !_impl->notificationFadingOut)
		{
			_impl->notificationFadingOut = true;
			_impl->notificationSince = SDL_GetTicksNS();
		}
		return true;
	}
	_impl->notificationBottom = bottom;
	_impl->notificationFadingOut = false;
	_impl->notificationSince = SDL_GetTicksNS();
	return _impl->setOverlay(_impl->notification, surface);
}

bool SdlD3D11Presenter::setCursor(SDL_Surface* surface, SDL_Point hotspot)
{
	_impl->cursorHot = hotspot;
	return _impl->setOverlay(_impl->cursor, surface);
}

void SdlD3D11Presenter::setCursorPosition(SDL_Point pos, bool visible)
{
	_impl->cursorPos = pos;
	_impl->cursorVisible = visible;
}

bool SdlD3D11Presenter::animating() const
{
	return _impl->animating;
}

bool SdlD3D11Presenter::Impl::setOverlay(Overlay& target, SDL_Surface* surface)
{
	target.view.reset();
	if (!surface || lost)
		return true;

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = static_cast<UINT>(surface->w);
	desc.Height = static_cast<UINT>(surface->h);
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA data = {};
	data.pSysMem = surface->pixels;
	data.SysMemPitch = static_cast<UINT>(surface->pitch);

	ComPtr<ID3D11Texture2D> texture;
	if (failed(device->CreateTexture2D(&desc, &data, texture.put()), "CreateTexture2D (overlay)"))
		return false;
	if (failed(device->CreateShaderResourceView(texture.get(), nullptr, target.view.put()),
	           "CreateShaderResourceView (overlay)"))
		return false;
	target.w = surface->w;
	target.h = surface->h;

	target.params = {};
	target.params.size = { static_cast<float>(surface->w), static_cast<float>(surface->h) };
	const auto props = SDL_GetSurfaceProperties(surface);
	if (!SDL_HasProperty(props, SDL_D3D11_OVERLAY_BOX_W))
		return true;
	const auto get = [props](const char* name) { return SDL_GetFloatProperty(props, name, 0.0f); };
	auto& p = target.params;
	p.box = { get(SDL_D3D11_OVERLAY_BOX_X), get(SDL_D3D11_OVERLAY_BOX_Y),
		      get(SDL_D3D11_OVERLAY_BOX_W), get(SDL_D3D11_OVERLAY_BOX_H) };
	p.radius = get(SDL_D3D11_OVERLAY_BOX_RADIUS);
	p.boxAlpha = get(SDL_D3D11_OVERLAY_BOX_ALPHA);
	const auto rgb = SDL_GetNumberProperty(props, SDL_D3D11_OVERLAY_BOX_COLOR, 0);
	for (size_t c = 0; c < 3; c++)
		p.color[c] = static_cast<float>((rgb >> (16 - 8 * c)) & 0xff) / 255.0f;
	p.shadowAlpha = get(SDL_D3D11_OVERLAY_SHADOW_ALPHA);
	p.blur = std::max(get(SDL_D3D11_OVERLAY_SHADOW_BLUR), 1.0f);
	p.drop = get(SDL_D3D11_OVERLAY_SHADOW_DROP);
	return true;
}

void SdlD3D11Presenter::setDamage(const std::vector<SDL_Rect>& rects)
{
	_impl->damage = rects;
}

bool SdlD3D11Presenter::takeRedrawRequest()
{
	const auto redraw = _impl->redraw;
	_impl->redraw = false;
	return redraw;
}

void SdlD3D11Presenter::setColorTag(Uint32 colorspace, Uint32 eotf)
{
	_impl->tagColorspace = colorspace;
	_impl->tagEotf = eotf;
}

void SdlD3D11Presenter::setSdrWhite(float nits)
{
	_impl->sdrWhite = nits;
}

const char* SdlD3D11Presenter::colorSpaceName() const
{
	switch (_impl->space)
	{
		case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
			return "PQ";
		case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
			return "BT.2020";
		default:
			return "sRGB";
	}
}

std::string SdlD3D11Presenter::compositionMode()
{
	/* Counted per present from now on: asked only now and then, DXGI
	 * reports the statistics as disjoint. */
	_impl->mediaStats = true;
	static const std::array<const char*, 4> names = { "composed", "overlay", "direct", "failed" };
	std::string text;
	for (size_t i = 0; i < names.size(); i++)
	{
		if (_impl->modes[i] > 0)
			text += std::string(text.empty() ? "" : " ") + names[i] + " " +
			        std::to_string(_impl->modes[i]);
	}
	if (_impl->noStats > 0)
		text += std::string(text.empty() ? "" : " ") + "no stats " + std::to_string(_impl->noStats);
	_impl->modes.fill(0);
	_impl->noStats = 0;
	return text.empty() ? "-" : text;
}

void SdlD3D11Presenter::Impl::countCompositionMode()
{
	if (!media && FAILED(swapChain->QueryInterface(IID_PPV_ARGS(media.put()))))
		return;
	DXGI_FRAME_STATISTICS_MEDIA stats = {};
	if (FAILED(media->GetFrameStatisticsMedia(&stats)))
	{
		noStats++;
		return;
	}
	/* The statistics are of the last frame shown, which may be the same. */
	if (stats.PresentCount == lastStatsPresent)
		return;
	lastStatsPresent = stats.PresentCount;
	const auto mode = static_cast<size_t>(stats.CompositionMode);
	if (mode < modes.size())
		modes[mode]++;
}

bool SdlD3D11Presenter::draw()
{
	if (_impl->lost)
		return false;
	if (!_impl->resizeIfNeeded())
	{
		_impl->checkLost();
		return false;
	}
	_impl->applyColorSpace();

	auto context = _impl->context.get();
	auto target = _impl->backBuffer.get();
	if (!target)
		return false;

	/* The flip model unbinds the back buffer on every present. */
	context->OMSetRenderTargets(1, &target, nullptr);
	const std::array<float, 4> black = { 0.0f, 0.0f, 0.0f, 1.0f };
	context->ClearRenderTargetView(target, black.data());

	if (!_impl->frameView)
		return true;

	D3D11_VIEWPORT viewport = {};
	viewport.TopLeftX = static_cast<float>(_impl->offset.x);
	viewport.TopLeftY = static_cast<float>(_impl->offset.y);
	viewport.Width = static_cast<float>(_impl->frameW) * _impl->scale.x;
	viewport.Height = static_cast<float>(_impl->frameH) * _impl->scale.y;
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	auto view = _impl->shown ? _impl->shown->view.get() : _impl->frameView.get();
	auto sampler = _impl->sampler.get();
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(_impl->vs.get(), nullptr, 0);
	context->PSSetShader(_impl->ps.get(), nullptr, 0);
	context->PSSetShaderResources(0, 1, &view);
	context->PSSetSamplers(0, 1, &sampler);
	context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
	context->Draw(3, 0);

	auto params = _impl->overlayParams.get();
	float mode = 0.0f;
	if (_impl->space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
		mode = 1.0f;
	else if (_impl->space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020)
		mode = 2.0f;
	const auto setParams = [&](Impl::OverlayParams data, float alpha)
	{
		data.alpha = alpha;
		data.mode = mode;
		data.sdrWhite = _impl->sdrWhite;
		context->UpdateSubresource(params, 0, nullptr, &data, 0, 0);
		context->PSSetConstantBuffers(0, 1, &params);
	};
	const auto drawOverlay = [&](const Impl::Overlay& overlay, float x, float y, float alpha,
	                             SDL_FPoint scale = { 1.0f, 1.0f })
	{
		if (!overlay.view)
			return;
		setParams(overlay.params, alpha);
		viewport.TopLeftX = x;
		viewport.TopLeftY = y;
		viewport.Width = static_cast<float>(overlay.w) * scale.x;
		viewport.Height = static_cast<float>(overlay.h) * scale.y;
		context->RSSetViewports(1, &viewport);

		view = overlay.view.get();
		context->PSSetShader(_impl->overlayPs.get(), nullptr, 0);
		context->PSSetShaderResources(0, 1, &view);
		context->OMSetBlendState(_impl->overlayBlend.get(), nullptr, 0xffffffff);
		context->Draw(3, 0);
	};
	if (!_impl->damage.empty() && _impl->damageView)
	{
		setParams({}, 1.0f);
		view = _impl->damageView.get();
		context->PSSetShader(_impl->overlayPs.get(), nullptr, 0);
		context->PSSetShaderResources(0, 1, &view);
		context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
		const auto edge = [&](int x, int y, int w, int h)
		{
			viewport.TopLeftX = static_cast<float>(x);
			viewport.TopLeftY = static_cast<float>(y);
			viewport.Width = static_cast<float>(std::max(w, 1));
			viewport.Height = static_cast<float>(std::max(h, 1));
			context->RSSetViewports(1, &viewport);
			context->Draw(3, 0);
		};
		/* Two pixels wide, inside the rect. */
		for (const auto& r : _impl->damage)
		{
			const int t = std::min({ 2, r.w, r.h });
			if (t <= 0)
				continue;
			edge(r.x, r.y, r.w, t);
			edge(r.x, r.y + r.h - t, r.w, t);
			edge(r.x, r.y, t, r.h);
			edge(r.x + r.w - t, r.y, t, r.h);
		}
	}
	drawOverlay(_impl->overlay, 0.0f, 0.0f, 1.0f);

	/* Fades in over 200 ms and out over 150 ms, quick at first. */
	const auto fadeMs = _impl->notificationFadingOut ? 150.0f : 200.0f;
	const auto elapsedMs =
	    static_cast<float>(SDL_GetTicksNS() - _impl->notificationSince) / 1000000.0f;
	const auto progress = std::clamp(elapsedMs / fadeMs, 0.0f, 1.0f);
	const auto eased = 1.0f - ((1.0f - progress) * (1.0f - progress) * (1.0f - progress));
	const auto shown = _impl->notificationFadingOut ? 1.0f - eased : eased;
	_impl->animating = _impl->notification.view && (progress < 1.0f);
	if (_impl->notificationFadingOut && (progress >= 1.0f))
		_impl->notification.view.reset();
	/* It slides in from its edge by a sixth of its height, and back out. */
	const auto slide = static_cast<int>(
	    std::lround((1.0f - shown) * static_cast<float>(_impl->notification.h) / 6.0f));
	drawOverlay(
	    _impl->notification,
	    static_cast<float>(
	        std::max(0, (static_cast<int>(_impl->backW) - _impl->notification.w) / 2)),
	    static_cast<float>(
	        _impl->notificationBottom
	            ? std::max(0, static_cast<int>(_impl->backH) - _impl->notification.h) + slide
	            : -slide),
	    shown);

	/* On top of everything, like a hardware cursor. */
	if (_impl->cursorVisible)
	{
		const auto& s = _impl->scale;
		drawOverlay(_impl->cursor,
		            static_cast<float>(_impl->offset.x) +
		                static_cast<float>(_impl->cursorPos.x - _impl->cursorHot.x) * s.x,
		            static_cast<float>(_impl->offset.y) +
		                static_cast<float>(_impl->cursorPos.y - _impl->cursorHot.y) * s.y,
		            1.0f, s);
	}
	return true;
}

bool SdlD3D11Presenter::present()
{
	const UINT interval = _impl->vsync ? 1 : 0;
	const UINT flags = (!_impl->vsync && _impl->tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0;
	if (_impl->lost)
		return false;
	const auto hr = _impl->swapChain->Present(interval, flags);
	/* Occluded and friends are success codes. */
	if (!failed(hr, "Present"))
	{
		if (_impl->mediaStats)
			_impl->countCompositionMode();
		return true;
	}
	_impl->checkLost();
	return false;
}

#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <Windows.h>

inline bool isSetup = false;
inline bool shuttingDown = false;

inline HWND window = nullptr;
inline WNDPROC originalWindowProcess = nullptr;

inline ID3D11Device* device = nullptr;
inline ID3D11DeviceContext* context = nullptr;
inline ID3D11RenderTargetView* renderTargetView = nullptr;
inline UINT backBufferWidth = 0;
inline UINT backBufferHeight = 0;

void Setup();
void Destroy() noexcept;

using PresentFn = long(__stdcall*)(IDXGISwapChain*, UINT, UINT);
inline PresentFn PresentOriginal = nullptr;
long __stdcall Present(IDXGISwapChain* currentSwapChain, UINT syncInterval, UINT flags) noexcept;

using ResizeBuffersFn = HRESULT(__stdcall*)(
	IDXGISwapChain*,
	UINT,
	UINT,
	UINT,
	DXGI_FORMAT,
	UINT);
inline ResizeBuffersFn ResizeBuffersOriginal = nullptr;
HRESULT __stdcall ResizeBuffers(
	IDXGISwapChain* currentSwapChain,
	UINT bufferCount,
	UINT width,
	UINT height,
	DXGI_FORMAT newFormat,
	UINT swapChainFlags) noexcept;

LRESULT CALLBACK WindowProcess(
	HWND hwnd,
	UINT message,
	WPARAM wideParam,
	LPARAM longParam);

#include "bootstrapper.hpp"
#include "gui.hpp"
#include "pages/misc/misc.hpp"

#include <cstdio>
#include <stdexcept>

#include "../../ext/minhook/minhook.h"
#include "../../ext/imgui/imgui.h"
#include "../../ext/imgui/imgui_impl_win32.h"
#include "../../ext/imgui/imgui_impl_dx11.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
	HWND hwnd,
	UINT message,
	WPARAM wideParam,
	LPARAM longParam);

namespace
{
	struct ProcessWindowSearch
	{
		DWORD processId = 0;
		HWND bestWindow = nullptr;
		LONG bestArea = 0;
	};

	BOOL CALLBACK CollectProcessWindow(HWND hwnd, LPARAM param) noexcept
	{
		auto* search = reinterpret_cast<ProcessWindowSearch*>(param);
		DWORD windowProcessId = 0;
		GetWindowThreadProcessId(hwnd, &windowProcessId);
		if (windowProcessId != search->processId)
		{
			return TRUE;
		}

		if (!IsWindowVisible(hwnd))
		{
			return TRUE;
		}

		RECT clientRect{};
		if (!GetClientRect(hwnd, &clientRect))
		{
			return TRUE;
		}

		const LONG width = clientRect.right - clientRect.left;
		const LONG height = clientRect.bottom - clientRect.top;
		if (width <= 0 || height <= 0)
		{
			return TRUE;
		}

		const LONG area = width * height;
		if (area > search->bestArea)
		{
			search->bestArea = area;
			search->bestWindow = hwnd;
		}

		return TRUE;
	}

	HWND FindLargestProcessWindow() noexcept
	{
		ProcessWindowSearch search{};
		search.processId = GetCurrentProcessId();
		EnumWindows(CollectProcessWindow, reinterpret_cast<LPARAM>(&search));
		return search.bestWindow;
	}

	bool WaitForD3D11(const int maxAttempts, const DWORD sleepMs) noexcept
	{
		for (int attempt = 0; attempt < maxAttempts; ++attempt)
		{
			const HMODULE d3d11Module = GetModuleHandleA("d3d11.dll");
			const HMODULE dxgiModule = GetModuleHandleA("dxgi.dll");
			if (d3d11Module != nullptr
				&& GetProcAddress(d3d11Module, "D3D11CreateDevice") != nullptr
				&& dxgiModule != nullptr
				&& GetProcAddress(dxgiModule, "CreateDXGIFactory") != nullptr)
			{
				return true;
			}

			Sleep(sleepMs);
		}

		return false;
	}

	bool TryCreateProbeSwapChain(
		HWND outputWindow,
		D3D_DRIVER_TYPE driverType,
		IDXGISwapChain** outSwapChain,
		ID3D11Device** outDevice,
		ID3D11DeviceContext** outContext,
		HRESULT* lastResult) noexcept
	{
		if (outputWindow == nullptr || outSwapChain == nullptr || outDevice == nullptr || outContext == nullptr)
		{
			if (lastResult != nullptr)
			{
				*lastResult = E_INVALIDARG;
			}
			return false;
		}

		RECT clientRect{};
		if (!GetClientRect(outputWindow, &clientRect))
		{
			if (lastResult != nullptr)
			{
				*lastResult = E_FAIL;
			}
			return false;
		}

		const UINT width = static_cast<UINT>(clientRect.right - clientRect.left);
		const UINT height = static_cast<UINT>(clientRect.bottom - clientRect.top);
		if (width == 0 || height == 0)
		{
			if (lastResult != nullptr)
			{
				*lastResult = E_INVALIDARG;
			}
			return false;
		}

		DXGI_SWAP_CHAIN_DESC sd{};
		sd.BufferCount = 1;
		sd.BufferDesc.Width = width;
		sd.BufferDesc.Height = height;
		sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.OutputWindow = outputWindow;
		sd.SampleDesc.Count = 1;
		sd.Windowed = TRUE;
		sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

		const D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
		const HRESULT result = D3D11CreateDeviceAndSwapChain(
			nullptr,
			driverType,
			nullptr,
			0,
			&featureLevel,
			1,
			D3D11_SDK_VERSION,
			&sd,
			outSwapChain,
			outDevice,
			nullptr,
			outContext);

		if (lastResult != nullptr)
		{
			*lastResult = result;
		}

		return SUCCEEDED(result);
	}
}

static void ReleaseRenderTarget() noexcept
{
	if (renderTargetView == nullptr)
	{
		return;
	}

	renderTargetView->Release();
	renderTargetView = nullptr;
}

static bool TryCreateRenderTarget(IDXGISwapChain* currentSwapChain) noexcept
{
	if (device == nullptr || currentSwapChain == nullptr)
	{
		return false;
	}

	ID3D11Texture2D* backBuffer = nullptr;
	if (FAILED(currentSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer))))
	{
		return false;
	}

	const HRESULT createResult = device->CreateRenderTargetView(backBuffer, nullptr, &renderTargetView);
	backBuffer->Release();

	return SUCCEEDED(createResult) && renderTargetView != nullptr;
}

static void OnBeforeResize() noexcept
{
	if (shuttingDown || !isSetup)
	{
		return;
	}

	ReleaseRenderTarget();
	ImGui_ImplDX11_InvalidateDeviceObjects();
}

static bool TryReattachWindow(const HWND newWindow) noexcept
{
	if (newWindow == nullptr)
	{
		return false;
	}

	if (newWindow == window)
	{
		return true;
	}

	if (window != nullptr && originalWindowProcess != nullptr)
	{
		SetWindowLongPtr(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(originalWindowProcess));
	}

	ImGui_ImplWin32_Shutdown();

	window = newWindow;
	originalWindowProcess = reinterpret_cast<WNDPROC>(
		SetWindowLongPtr(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(WindowProcess))
	);

	return ImGui_ImplWin32_Init(window) != 0;
}

static bool TryRefreshDevice(IDXGISwapChain* currentSwapChain) noexcept
{
	ID3D11Device* currentDevice = nullptr;
	if (FAILED(currentSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&currentDevice))))
	{
		return false;
	}

	if (currentDevice == device)
	{
		currentDevice->Release();
		return true;
	}

	ReleaseRenderTarget();
	ImGui_ImplDX11_Shutdown();

	if (context != nullptr)
	{
		context->Release();
		context = nullptr;
	}

	if (device != nullptr)
	{
		device->Release();
		device = nullptr;
	}

	device = currentDevice;
	device->GetImmediateContext(&context);
	ImGui_ImplDX11_Init(device, context);

	return true;
}

static bool EnsureDisplayBinding(IDXGISwapChain* currentSwapChain) noexcept
{
	if (shuttingDown || !isSetup || currentSwapChain == nullptr)
	{
		return false;
	}

	DXGI_SWAP_CHAIN_DESC desc{};
	if (FAILED(currentSwapChain->GetDesc(&desc)))
	{
		return false;
	}

	if (!TryRefreshDevice(currentSwapChain))
	{
		return false;
	}

	if (!TryReattachWindow(desc.OutputWindow))
	{
		return false;
	}

	const bool bufferSizeChanged =
		desc.BufferDesc.Width != backBufferWidth ||
		desc.BufferDesc.Height != backBufferHeight;

	if (bufferSizeChanged)
	{
		backBufferWidth = desc.BufferDesc.Width;
		backBufferHeight = desc.BufferDesc.Height;
		ReleaseRenderTarget();
		ImGui_ImplDX11_InvalidateDeviceObjects();
	}

	if (renderTargetView == nullptr)
	{
		if (!TryCreateRenderTarget(currentSwapChain))
		{
			return false;
		}

		ImGui_ImplDX11_CreateDeviceObjects();
	}

	return true;
}

static void AbortOverlaySetup() noexcept
{
	if (ImGui::GetCurrentContext() != nullptr)
	{
		ImGui_ImplDX11_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
	}

	ReleaseRenderTarget();

	if (window != nullptr && originalWindowProcess != nullptr)
	{
		SetWindowLongPtr(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(originalWindowProcess));
	}

	window = nullptr;
	originalWindowProcess = nullptr;
	backBufferWidth = 0;
	backBufferHeight = 0;

	if (context != nullptr)
	{
		context->Release();
		context = nullptr;
	}

	if (device != nullptr)
	{
		device->Release();
		device = nullptr;
	}

	isSetup = false;
}

static void SetupOverlay(IDXGISwapChain* currentSwapChain) noexcept
{
	if (currentSwapChain == nullptr)
	{
		return;
	}

	if (!SUCCEEDED(currentSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))))
	{
		return;
	}

	device->GetImmediateContext(&context);

	DXGI_SWAP_CHAIN_DESC desc{};
	if (FAILED(currentSwapChain->GetDesc(&desc)))
	{
		AbortOverlaySetup();
		return;
	}

	backBufferWidth = desc.BufferDesc.Width;
	backBufferHeight = desc.BufferDesc.Height;
	window = desc.OutputWindow;

	if (window == nullptr)
	{
		AbortOverlaySetup();
		return;
	}

	originalWindowProcess = reinterpret_cast<WNDPROC>(
		SetWindowLongPtr(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(WindowProcess))
	);

	ImGui::CreateContext();
	gui::pages::ApplyTheme(vars::iTheme);

	if (!ImGui_ImplWin32_Init(window))
	{
		AbortOverlaySetup();
		return;
	}

	if (!ImGui_ImplDX11_Init(device, context))
	{
		AbortOverlaySetup();
		return;
	}

	if (!TryCreateRenderTarget(currentSwapChain))
	{
		AbortOverlaySetup();
		return;
	}

	isSetup = true;
}

static void TeardownOverlay() noexcept
{
	if (!isSetup && ImGui::GetCurrentContext() == nullptr)
	{
		return;
	}

	ImGui_ImplDX11_Shutdown();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();

	ReleaseRenderTarget();

	if (context != nullptr)
	{
		context->Release();
		context = nullptr;
	}

	if (device != nullptr)
	{
		device->Release();
		device = nullptr;
	}

	if (window != nullptr && originalWindowProcess != nullptr)
	{
		SetWindowLongPtr(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(originalWindowProcess));
	}

	window = nullptr;
	originalWindowProcess = nullptr;
	backBufferWidth = 0;
	backBufferHeight = 0;
	isSetup = false;
}

void Setup()
{
	if (MH_Initialize() != MH_OK)
	{
		throw std::runtime_error("Unable to initialize minhook");
	}

	constexpr int maxAttempts = 50;
	constexpr DWORD waitSleepMs = 100;

	if (!WaitForD3D11(maxAttempts, waitSleepMs))
	{
		throw std::runtime_error("Timed out waiting for d3d11.dll and dxgi.dll");
	}

	(void)FindLargestProcessWindow();

	IDXGISwapChain* probeSwapChain = nullptr;
	ID3D11Device* probeDevice = nullptr;
	ID3D11DeviceContext* probeContext = nullptr;
	HRESULT lastResult = E_FAIL;
	bool probeCreated = false;

	for (int attempt = 0; attempt < maxAttempts; ++attempt)
	{
		const HWND outputWindow = FindLargestProcessWindow();
		if (outputWindow != nullptr)
		{
			const bool hardwareCreated = TryCreateProbeSwapChain(
				outputWindow,
				D3D_DRIVER_TYPE_HARDWARE,
				&probeSwapChain,
				&probeDevice,
				&probeContext,
				&lastResult);
			if (hardwareCreated)
			{
				probeCreated = true;
				break;
			}

			const bool warpCreated = TryCreateProbeSwapChain(
				outputWindow,
				D3D_DRIVER_TYPE_WARP,
				&probeSwapChain,
				&probeDevice,
				&probeContext,
				&lastResult);
			if (warpCreated)
			{
				probeCreated = true;
				break;
			}
		}

		Sleep(waitSleepMs);
	}

	if (!probeCreated)
	{
		char message[128];
		snprintf(
			message,
			sizeof(message),
			"Failed to create D3D11 device and swapchain (HRESULT=0x%08X).",
			static_cast<unsigned>(lastResult));
		throw std::runtime_error(message);
	}

	void** vtable = *reinterpret_cast<void***>(probeSwapChain);

	if (MH_CreateHook(
		vtable[8],
		&Present,
		reinterpret_cast<void**>(&PresentOriginal)) != MH_OK)
	{
		probeDevice->Release();
		probeContext->Release();
		probeSwapChain->Release();
		throw std::runtime_error("Unable to hook Present()");
	}

	if (MH_CreateHook(
		vtable[13],
		&ResizeBuffers,
		reinterpret_cast<void**>(&ResizeBuffersOriginal)) != MH_OK)
	{
		probeDevice->Release();
		probeContext->Release();
		probeSwapChain->Release();
		throw std::runtime_error("Unable to hook ResizeBuffers()");
	}

	if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK)
	{
		probeDevice->Release();
		probeContext->Release();
		probeSwapChain->Release();
		throw std::runtime_error("Unable to enable hooks");
	}

	probeDevice->Release();
	probeContext->Release();
	probeSwapChain->Release();
}

void Destroy() noexcept
{
	if (shuttingDown)
	{
		return;
	}

	shuttingDown = true;

	MH_DisableHook(MH_ALL_HOOKS);
	Sleep(150);

	TeardownOverlay();

	MH_RemoveHook(MH_ALL_HOOKS);
	MH_Uninitialize();
}

HRESULT __stdcall ResizeBuffers(
	IDXGISwapChain* currentSwapChain,
	const UINT bufferCount,
	const UINT width,
	const UINT height,
	const DXGI_FORMAT newFormat,
	const UINT swapChainFlags) noexcept
{
	if (shuttingDown)
	{
		return ResizeBuffersOriginal(
			currentSwapChain,
			bufferCount,
			width,
			height,
			newFormat,
			swapChainFlags);
	}

	OnBeforeResize();

	return ResizeBuffersOriginal(
		currentSwapChain,
		bufferCount,
		width,
		height,
		newFormat,
		swapChainFlags);
}

long __stdcall Present(
	IDXGISwapChain* currentSwapChain,
	const UINT syncInterval,
	const UINT flags) noexcept
{
	if (shuttingDown)
	{
		return PresentOriginal(currentSwapChain, syncInterval, flags);
	}

	if (!isSetup)
	{
		SetupOverlay(currentSwapChain);
	}

	if (!isSetup)
	{
		return PresentOriginal(currentSwapChain, syncInterval, flags);
	}

	if (!EnsureDisplayBinding(currentSwapChain))
	{
		TeardownOverlay();
		return PresentOriginal(currentSwapChain, syncInterval, flags);
	}

	ImGui_ImplDX11_NewFrame();
	ImGui_ImplWin32_NewFrame();

	ImGuiIO& io = ImGui::GetIO();
	io.WantCaptureKeyboard = gui::open;
	io.WantCaptureMouse = gui::open;
	io.MouseDrawCursor = gui::open;

	ImGui::NewFrame();

	if (gui::open)
	{
		gui::Render();
	}

	ImGui::EndFrame();
	ImGui::Render();

	context->OMSetRenderTargets(1, &renderTargetView, nullptr);
	ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

	return PresentOriginal(currentSwapChain, syncInterval, flags);
}

LRESULT CALLBACK WindowProcess(
	const HWND hwnd,
	const UINT message,
	const WPARAM wideParam,
	const LPARAM longParam)
{
	if (shuttingDown)
	{
		if (originalWindowProcess != nullptr)
		{
			return CallWindowProc(
				originalWindowProcess,
				hwnd,
				message,
				wideParam,
				longParam);
		}

		return DefWindowProc(hwnd, message, wideParam, longParam);
	}

	if (message == WM_KEYDOWN && wideParam == VK_INSERT)
	{
		gui::open = !gui::open;
	}

	if (gui::open && ImGui::GetCurrentContext() != nullptr)
	{
		const LRESULT imguiResult = ImGui_ImplWin32_WndProcHandler(
			hwnd,
			message,
			wideParam,
			longParam);

		if (imguiResult != 0)
		{
			return imguiResult;
		}
	}

	return CallWindowProc(
		originalWindowProcess,
		hwnd,
		message,
		wideParam,
		longParam);
}

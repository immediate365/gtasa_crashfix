#include <windows.h>
#include <d3d9.h>
#include <string.h>
#include "borderless.h"

typedef IDirect3D9* (WINAPI *Direct3DCreate9_t)(UINT);
typedef HRESULT (STDMETHODCALLTYPE *CreateDevice_t)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
typedef HRESULT (STDMETHODCALLTYPE *Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

enum HookState
{
	HOOK_NONE,
	HOOK_HOTPATCH,
	HOOK_VTABLE
};

static const int VTBL_D3D9_CREATEDEVICE = 16;
static const int VTBL_DEVICE_RESET = 16;
static const DWORD WINDOW_STATE_BITS = WS_MINIMIZE | WS_MAXIMIZE | WS_VISIBLE | WS_DISABLED;

static Direct3DCreate9_t originalDirect3DCreate9 = NULL;
static CreateDevice_t originalCreateDevice = NULL;
static Reset_t originalReset = NULL;
static HookState createDeviceHook = HOOK_NONE;
static HookState resetHook = HOOK_NONE;

static IDirect3DDevice9* volatile gameDevice = NULL;
static HWND volatile gameWindow = NULL;
static WNDPROC originalWndProc = NULL;
static RECT monitorRect = { 0, 0, 0, 0 };
static volatile bool applyingPlacement = false;

static LRESULT CALLBACK BorderlessWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_SIZE && applyingPlacement)
	{
		return DefWindowProcA(window, message, wParam, lParam);
	}

	if (message == WM_STYLECHANGING && !applyingPlacement)
	{
		STYLESTRUCT* style = (STYLESTRUCT*)lParam;
		if ((int)wParam == GWL_STYLE)
		{
			style->styleNew = WS_POPUP | (style->styleNew & WINDOW_STATE_BITS);
		}
		else if ((int)wParam == GWL_EXSTYLE)
		{
			style->styleNew &= ~WS_EX_TOPMOST;
		}
	}

	if (message == WM_WINDOWPOSCHANGING && !applyingPlacement && !IsIconic(window))
	{
		WINDOWPOS* position = (WINDOWPOS*)lParam;
		bool minimizing = position->x == -32000 && position->y == -32000;
		if (!minimizing)
		{
			position->x = monitorRect.left;
			position->y = monitorRect.top;
			position->cx = monitorRect.right - monitorRect.left;
			position->cy = monitorRect.bottom - monitorRect.top;
		}
	}

	if (message == WM_WINDOWPOSCHANGED && (GetWindowLongPtrA(window, GWL_EXSTYLE) & WS_EX_TOPMOST))
	{
		SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}

	return CallWindowProcA(originalWndProc, window, message, wParam, lParam);
}

static bool IsCursorHidden()
{
	CURSORINFO cursor = { sizeof(CURSORINFO) };
	return GetCursorInfo(&cursor) && !(cursor.flags & CURSOR_SHOWING);
}

static DWORD WINAPI KeepCursorInGame(LPVOID)
{
	bool clipped = false;
	while (true)
	{
		bool shouldClip = GetForegroundWindow() == gameWindow && !IsIconic(gameWindow) && IsCursorHidden();
		if (shouldClip)
		{
			ClipCursor(&monitorRect);
		}
		else if (clipped)
		{
			ClipCursor(NULL);
		}
		clipped = shouldClip;
		Sleep(20);
	}
}

static void TakeOverWindow(HWND window)
{
	if (gameWindow)
	{
		return;
	}

	gameWindow = window;
	originalWndProc = (WNDPROC)GetWindowLongPtrA(window, GWLP_WNDPROC);
	SetWindowLongPtrA(window, GWLP_WNDPROC, (LONG_PTR)BorderlessWndProc);

	HANDLE thread = CreateThread(NULL, 0, KeepCursorInGame, NULL, 0, NULL);
	if (thread)
	{
		CloseHandle(thread);
	}
}

static void CoverMonitor(HWND window)
{
	MONITORINFO monitor = { sizeof(MONITORINFO) };
	if (!GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor))
	{
		return;
	}
	monitorRect = monitor.rcMonitor;

	applyingPlacement = true;
	SetWindowLongPtrA(window, GWL_STYLE, WS_POPUP | WS_VISIBLE);
	SetWindowLongPtrA(window, GWL_EXSTYLE, GetWindowLongPtrA(window, GWL_EXSTYLE) & ~WS_EX_TOPMOST);
	SetWindowPos(window, HWND_NOTOPMOST, monitorRect.left, monitorRect.top,
		monitorRect.right - monitorRect.left, monitorRect.bottom - monitorRect.top,
		SWP_FRAMECHANGED | SWP_SHOWWINDOW);
	applyingPlacement = false;
}

static D3DPRESENT_PARAMETERS MakeBorderless(const D3DPRESENT_PARAMETERS& requested, HWND focusWindow)
{
	D3DPRESENT_PARAMETERS params = requested;
	params.Windowed = TRUE;
	params.FullScreen_RefreshRateInHz = 0;
	if (params.PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE && params.PresentationInterval != D3DPRESENT_INTERVAL_DEFAULT)
	{
		params.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
	}

	HWND window = params.hDeviceWindow ? params.hDeviceWindow : focusWindow;
	if (window)
	{
		TakeOverWindow(window);
		CoverMonitor(window);
	}
	return params;
}

static void ReturnParams(D3DPRESENT_PARAMETERS* requested, const D3DPRESENT_PARAMETERS& used)
{
	D3DPRESENT_PARAMETERS result = used;
	result.Windowed = requested->Windowed;
	result.FullScreen_RefreshRateInHz = requested->FullScreen_RefreshRateInHz;
	result.PresentationInterval = requested->PresentationInterval;
	*requested = result;
}

static bool WritePointer(void** slot, void* value)
{
	DWORD oldProtect;
	if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect))
	{
		return false;
	}
	*slot = value;
	VirtualProtect(slot, sizeof(void*), oldProtect, &oldProtect);
	return true;
}

static bool HotPatch(BYTE* function, void* hook, void** original)
{
	BYTE* gap = function - 5;
	bool unhooked = function[0] == 0x8B && function[1] == 0xFF;
	bool hookedByOther = function[0] == 0xEB && function[1] == 0xF9 && gap[0] == 0xE9;
	if (!unhooked && !hookedByOther)
	{
		return false;
	}

	if (unhooked)
	{
		for (int i = 0; i < 5; i++)
		{
			if (gap[i] != 0xCC && gap[i] != 0x90)
			{
				return false;
			}
		}
	}

	DWORD oldProtect;
	if (!VirtualProtect(gap, 7, PAGE_EXECUTE_READWRITE, &oldProtect))
	{
		return false;
	}
	*original = unhooked ? function + 2 : function + *(INT32*)(gap + 1);
	gap[0] = 0xE9;
	*(DWORD*)(gap + 1) = (DWORD)((BYTE*)hook - function);
	*(volatile WORD*)function = 0xF9EB;
	VirtualProtect(gap, 7, oldProtect, &oldProtect);
	FlushInstructionCache(GetCurrentProcess(), gap, 7);
	return true;
}

static void HookMethod(void* object, int index, void* hook, void** original, HookState* state)
{
	void** vtable = *(void***)object;
	void* target = vtable[index];
	if (target == hook || *state == HOOK_HOTPATCH)
	{
		return;
	}

	if (*state == HOOK_NONE)
	{
		if (HotPatch((BYTE*)target, hook, original))
		{
			*state = HOOK_HOTPATCH;
			return;
		}
		*original = target;
	}
	else if (target != *original)
	{
		return;
	}

	*state = HOOK_VTABLE;
	WritePointer(&vtable[index], hook);
}

static HRESULT STDMETHODCALLTYPE HookedReset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* requested)
{
	if (!requested || requested->Windowed || device != gameDevice)
	{
		return originalReset(device, requested);
	}

	D3DPRESENT_PARAMETERS params = MakeBorderless(*requested, gameWindow);
	HRESULT result = originalReset(device, &params);
	ReturnParams(requested, params);
	return result;
}

static HRESULT STDMETHODCALLTYPE HookedCreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focusWindow,
	DWORD flags, D3DPRESENT_PARAMETERS* requested, IDirect3DDevice9** device)
{
	if (!requested || requested->Windowed)
	{
		return originalCreateDevice(d3d, adapter, type, focusWindow, flags, requested, device);
	}

	D3DPRESENT_PARAMETERS params = MakeBorderless(*requested, focusWindow);
	HRESULT result = originalCreateDevice(d3d, adapter, type, focusWindow, flags, &params, device);
	ReturnParams(requested, params);

	if (SUCCEEDED(result) && device && *device)
	{
		gameDevice = *device;
		HookMethod(*device, VTBL_DEVICE_RESET, (void*)HookedReset, (void**)&originalReset, &resetHook);
	}
	return result;
}

static IDirect3D9* WINAPI HookedDirect3DCreate9(UINT sdkVersion)
{
	IDirect3D9* d3d = originalDirect3DCreate9(sdkVersion);
	if (d3d)
	{
		HookMethod(d3d, VTBL_D3D9_CREATEDEVICE, (void*)HookedCreateDevice, (void**)&originalCreateDevice, &createDeviceHook);
	}
	return d3d;
}

static IMAGE_NT_HEADERS* GetHeaders(HMODULE module)
{
	BYTE* base = (BYTE*)module;
	return (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
}

static void HookImportByName(HMODULE module, const char* dllName, const char* functionName, void* hook)
{
	BYTE* base = (BYTE*)module;
	IMAGE_DATA_DIRECTORY directory = GetHeaders(module)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!directory.VirtualAddress)
	{
		return;
	}

	for (IMAGE_IMPORT_DESCRIPTOR* import = (IMAGE_IMPORT_DESCRIPTOR*)(base + directory.VirtualAddress); import->Name; import++)
	{
		if (_stricmp((const char*)(base + import->Name), dllName) != 0 || !import->OriginalFirstThunk)
		{
			continue;
		}

		IMAGE_THUNK_DATA* name = (IMAGE_THUNK_DATA*)(base + import->OriginalFirstThunk);
		IMAGE_THUNK_DATA* address = (IMAGE_THUNK_DATA*)(base + import->FirstThunk);
		for (; name->u1.AddressOfData; name++, address++)
		{
			if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal))
			{
				continue;
			}
			IMAGE_IMPORT_BY_NAME* byName = (IMAGE_IMPORT_BY_NAME*)(base + name->u1.AddressOfData);
			if (strcmp((const char*)byName->Name, functionName) == 0)
			{
				WritePointer((void**)&address->u1.Function, hook);
			}
		}
	}
}

static void HookExport(HMODULE module, const char* functionName, void* hook)
{
	BYTE* base = (BYTE*)module;
	IMAGE_DATA_DIRECTORY directory = GetHeaders(module)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!directory.VirtualAddress)
	{
		return;
	}

	IMAGE_EXPORT_DIRECTORY* exports = (IMAGE_EXPORT_DIRECTORY*)(base + directory.VirtualAddress);
	DWORD* names = (DWORD*)(base + exports->AddressOfNames);
	WORD* ordinals = (WORD*)(base + exports->AddressOfNameOrdinals);
	DWORD* functions = (DWORD*)(base + exports->AddressOfFunctions);
	for (DWORD i = 0; i < exports->NumberOfNames; i++)
	{
		if (strcmp((const char*)(base + names[i]), functionName) == 0)
		{
			WritePointer((void**)&functions[ordinals[i]], (void*)((BYTE*)hook - base));
			return;
		}
	}
}

static void ReplacePointers(HMODULE module, void* oldPointer, void* newPointer)
{
	const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
		PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
	BYTE* position = (BYTE*)module;
	BYTE* end = position + GetHeaders(module)->OptionalHeader.SizeOfImage;

	while (position < end)
	{
		MEMORY_BASIC_INFORMATION region;
		if (!VirtualQuery(position, &region, sizeof(region)))
		{
			return;
		}

		BYTE* regionEnd = min((BYTE*)region.BaseAddress + region.RegionSize, end);
		if (region.State == MEM_COMMIT && (region.Protect & readable) && !(region.Protect & PAGE_GUARD))
		{
			for (void** slot = (void**)region.BaseAddress; (BYTE*)(slot + 1) <= regionEnd; slot++)
			{
				if (*slot == oldPointer)
				{
					WritePointer(slot, newPointer);
				}
			}
		}
		position = regionEnd;
	}
}

void InstallBorderlessMode()
{
	HMODULE d3d9 = LoadLibraryA("d3d9.dll");
	if (!d3d9)
	{
		return;
	}
	originalDirect3DCreate9 = (Direct3DCreate9_t)GetProcAddress(d3d9, "Direct3DCreate9");
	if (!originalDirect3DCreate9)
	{
		return;
	}

	HMODULE game = GetModuleHandleA(NULL);
	HookImportByName(game, "d3d9.dll", "Direct3DCreate9", (void*)HookedDirect3DCreate9);
	ReplacePointers(game, (void*)originalDirect3DCreate9, (void*)HookedDirect3DCreate9);
	HookExport(d3d9, "Direct3DCreate9", (void*)HookedDirect3DCreate9);
}

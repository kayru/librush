#include "Rush.h"

#ifdef RUSH_PLATFORM_WINDOWS

#include "Platform.h"
#include "WindowWin32.h"
#include "UtilLog.h"
#include "MathCommon.h"

#include <stdio.h>
#include <windowsx.h>

namespace Rush
{
void runModalFrame();
void suspendApp();
void resumeApp();
} // namespace Rush

#ifndef WM_NCMOUSEHOVER
#define WM_NCMOUSEHOVER 0x02A0
#endif // WM_NCMOUSEHOVER

#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif // WM_MOUSEHWHEEL

namespace Rush
{
static Key translateKeyWin32(WPARAM key, LPARAM lparam)
{
	const bool extended = (lparam & (1 << 24)) != 0;
	switch (key)
	{
	case VK_SPACE: return Key_Space;
	case 0xBC: return Key_Comma;
	case 0xBD: return Key_Minus;
	case 0xBE: return Key_Period;
	case 0xBF: return Key_Slash;
	case '0': return Key_0;
	case '1': return Key_1;
	case '2': return Key_2;
	case '3': return Key_3;
	case '4': return Key_4;
	case '5': return Key_5;
	case '6': return Key_6;
	case '7': return Key_7;
	case '8': return Key_8;
	case '9': return Key_9;
	case 0xBA: return Key_Semicolon;
	case 0xBB: return Key_Equal;
	case 'A': return Key_A;
	case 'B': return Key_B;
	case 'C': return Key_C;
	case 'D': return Key_D;
	case 'E': return Key_E;
	case 'F': return Key_F;
	case 'G': return Key_G;
	case 'H': return Key_H;
	case 'I': return Key_I;
	case 'J': return Key_J;
	case 'K': return Key_K;
	case 'L': return Key_L;
	case 'M': return Key_M;
	case 'N': return Key_N;
	case 'O': return Key_O;
	case 'P': return Key_P;
	case 'Q': return Key_Q;
	case 'R': return Key_R;
	case 'S': return Key_S;
	case 'T': return Key_T;
	case 'U': return Key_U;
	case 'V': return Key_V;
	case 'W': return Key_W;
	case 'X': return Key_X;
	case 'Y': return Key_Y;
	case 'Z': return Key_Z;
	case 0xDB: return Key_LeftBracket;
	case 0xDC: return Key_Backslash;
	case 0xDD: return Key_RightBracket;
	case 0xC0: return Key_Backquote;
	case VK_ESCAPE: return Key_Escape;
	case VK_RETURN: return extended ? Key_KPEnter : Key_Enter;
	case VK_TAB: return Key_Tab;
	case VK_BACK: return Key_Backspace;
	case VK_INSERT: return Key_Insert;
	case VK_DELETE: return Key_Delete;
	case VK_RIGHT: return Key_Right;
	case VK_LEFT: return Key_Left;
	case VK_DOWN: return Key_Down;
	case VK_UP: return Key_Up;
	case VK_PRIOR: return Key_PageUp;
	case VK_NEXT: return Key_PageDown;
	case VK_HOME: return Key_Home;
	case VK_END: return Key_End;
	case VK_CAPITAL: return Key_CapsLock;
	case VK_SCROLL: return Key_ScrollLock;
	case VK_NUMLOCK: return Key_NumLock;
	case VK_PRINT: return Key_PrintScreen;
	case VK_PAUSE: return Key_Pause;
	case VK_F1: return Key_F1;
	case VK_F2: return Key_F2;
	case VK_F3: return Key_F3;
	case VK_F4: return Key_F4;
	case VK_F5: return Key_F5;
	case VK_F6: return Key_F6;
	case VK_F7: return Key_F7;
	case VK_F8: return Key_F8;
	case VK_F9: return Key_F9;
	case VK_F10: return Key_F10;
	case VK_F11: return Key_F11;
	case VK_F12: return Key_F12;
	case VK_F13: return Key_F13;
	case VK_F14: return Key_F14;
	case VK_F15: return Key_F15;
	case VK_F16: return Key_F16;
	case VK_F17: return Key_F17;
	case VK_F18: return Key_F18;
	case VK_F19: return Key_F19;
	case VK_F20: return Key_F20;
	case VK_F21: return Key_F21;
	case VK_F22: return Key_F22;
	case VK_F23: return Key_F23;
	case VK_F24: return Key_F24;
	case VK_SHIFT:
		return MapVirtualKeyW(UINT((lparam >> 16) & 0xFF), MAPVK_VSC_TO_VK_EX) == VK_RSHIFT ? Key_RightShift : Key_LeftShift;
	case VK_CONTROL: return extended ? Key_RightControl : Key_LeftControl;
	case VK_MENU: return extended ? Key_RightAlt : Key_LeftAlt;
	case VK_LWIN: return Key_LeftSuper;
	case VK_RWIN: return Key_RightSuper;
	case VK_OEM_7: return Key_Apostrophe;
	case VK_NUMPAD0: return Key_KP0;
	case VK_NUMPAD1: return Key_KP1;
	case VK_NUMPAD2: return Key_KP2;
	case VK_NUMPAD3: return Key_KP3;
	case VK_NUMPAD4: return Key_KP4;
	case VK_NUMPAD5: return Key_KP5;
	case VK_NUMPAD6: return Key_KP6;
	case VK_NUMPAD7: return Key_KP7;
	case VK_NUMPAD8: return Key_KP8;
	case VK_NUMPAD9: return Key_KP9;
	case VK_DECIMAL: return Key_KPDecimal;
	case VK_DIVIDE: return Key_KPDivide;
	case VK_MULTIPLY: return Key_KPMultiply;
	case VK_SUBTRACT: return Key_KPSubtract;
	case VK_ADD: return Key_KPAdd;
	default: return Key_Unknown;
	}
}

namespace
{
	// UTF-8 to a NUL-terminated UTF-16 string
	DynamicArray<wchar_t> toWide(const char* text)
	{
		if (!text)
		{
			text = "";
		}
		const int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
		DynamicArray<wchar_t> result(size_t(count > 0 ? count : 1), L'\0');
		if (count > 0)
		{
			MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), count);
		}
		return result;
	}
}

WindowWin32::WindowWin32(const WindowDesc& desc)
: Window(desc), m_hwnd(0), m_pendingSize(m_size), m_windowedSize(m_size)
{
	SetProcessDPIAware();

	// register window class

	// A Unicode window: typed text comes as UTF-16 and the caption takes any character
	WNDCLASSEXW wc = {};

	HINSTANCE hInst = GetModuleHandle(nullptr);

	// WNDPROC;

	wc.cbSize        = sizeof(WNDCLASSEXW);
	wc.style         = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc   = windowProc;
	wc.cbClsExtra    = 0;
	wc.cbWndExtra    = 0;
	wc.hInstance     = hInst;
	wc.hIcon         = HICON(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
	wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
	wc.hbrBackground = nullptr;
	wc.lpszMenuName  = nullptr;
	wc.lpszClassName = L"RushWindowWin32";
	wc.hIconSm       = HICON(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
	if (!wc.hIcon)
	{
		wc.hIcon   = LoadIcon(nullptr, IDI_APPLICATION);
		wc.hIconSm = wc.hIcon;
	}

	// Registered once per process: windows after the first find it there
	if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
	{
		RUSH_LOG_FATAL("RegisterClassExW failed (%lu)", GetLastError());
	}

	m_windowStyle = WS_CAPTION | WS_MINIMIZEBOX | WS_SYSMENU | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;

	if (desc.resizable)
		m_windowStyle |= WS_SIZEBOX | WS_MAXIMIZEBOX;

	// find screen center and create our window there

	int posX = GetSystemMetrics(SM_CXSCREEN) / 2 - m_size.x / 2;
	int posY = GetSystemMetrics(SM_CYSCREEN) / 2 - m_size.y / 2;

	// calculate window size for required client area

	RECT clientRect = {posX, posY, posX + m_size.x, posY + m_size.y};
	AdjustWindowRect(&clientRect, m_windowStyle, FALSE);

	m_windowedPos.x = posX;
	m_windowedPos.y = posY;

	// create window

	m_hwnd = CreateWindowW(L"RushWindowWin32",
	    toWide(desc.caption).data(),
	    m_windowStyle,
	    clientRect.left,
	    clientRect.top,
	    clientRect.right - clientRect.left,
	    clientRect.bottom - clientRect.top,
	    nullptr,
	    nullptr,
	    hInst,
	    nullptr);
	if (!m_hwnd)
	{
		RUSH_LOG_FATAL("CreateWindowW failed (%lu)", GetLastError());
	}

	// setup window owner for message handling

	SetWindowLongPtr(m_hwnd, GWLP_USERDATA, (LONG_PTR)this);

	if (desc.fullScreen)
	{
		setFullscreen(true);
	}

	if (desc.background)
	{
		// SW_SHOWMAXIMIZED always activates
		ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
		SetWindowPos(m_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	else if (desc.maximized)
	{
		ShowWindow(m_hwnd, SW_SHOWMAXIMIZED);
	}
	else
	{
		ShowWindow(m_hwnd, SW_SHOWNORMAL);
	}

	UpdateWindow(m_hwnd);
}

WindowWin32::~WindowWin32()
{
	if (m_mouseLocked)
	{
		setMouseLock(false);
	}
	// Messages sent during and after destruction must not reach this object
	SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, 0);
	DestroyWindow(m_hwnd);
}

void WindowWin32::processChar(u32 unit)
{
	// Characters outside the BMP come as two WM_CHAR messages, a surrogate pair
	if (unit >= 0xD800 && unit < 0xDC00)
	{
		m_highSurrogate = unit;
		return;
	}
	const u32 high = m_highSurrogate;
	m_highSurrogate = 0;
	if (unit >= 0xDC00 && unit < 0xE000)
	{
		if (high)
		{
			processInput(WindowEvent::Char(0x10000 + ((high - 0xD800) << 10) + (unit - 0xDC00)));
		}
		return;
	}
	processInput(WindowEvent::Char(unit));
}

LRESULT APIENTRY WindowWin32::windowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	WindowWin32* window = reinterpret_cast<WindowWin32*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));

	bool handled = false;
	if (window)
	{
		handled = window->processMessage(hwnd, msg, wparam, lparam);
	}

	if (handled)
	{
		return 0;
	}
	else
	{
		return (LRESULT)DefWindowProcW(hwnd, msg, wparam, lparam);
	}
}

void* WindowWin32::nativeHandle() { return m_hwnd; }

void WindowWin32::setCaption(const char* str)
{
	if (str == nullptr)
	{
		str = "";
	}

	m_caption = str;
	SetWindowTextW(m_hwnd, toWide(str).data());
}

static void clipCursorToClient(HWND hwnd)
{
	RECT clientRect;
	GetClientRect(hwnd, &clientRect);
	POINT topLeft = { clientRect.left, clientRect.top };
	POINT bottomRight = { clientRect.right, clientRect.bottom };
	ClientToScreen(hwnd, &topLeft);
	ClientToScreen(hwnd, &bottomRight);
	RECT clipRect = { topLeft.x, topLeft.y, bottomRight.x, bottomRight.y };
	ClipCursor(&clipRect);
}

bool WindowWin32::processMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	switch (msg)
	{
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
	case WM_MBUTTONDOWN:
	case WM_LBUTTONUP:
	case WM_RBUTTONUP:
	case WM_MBUTTONUP:
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
		if (!m_osInputEnabled || m_inSizeMove)
		{
			return false;
		}
		processMouseEvent(msg, wparam, lparam);
		return true;

	case WM_INPUT:
		if (m_mouseLocked && m_osInputEnabled && !m_inSizeMove)
		{
			processRawMouse(HRAWINPUT(lparam));
		}
		break; // DefWindowProc releases the input

	case WM_SYSKEYDOWN:
	case WM_SYSKEYUP:
	case WM_KEYDOWN:
	case WM_KEYUP:
	case WM_CHAR:
	case WM_SYSCHAR: return m_osInputEnabled && !m_inSizeMove && processKeyEvent(msg, wparam, lparam);

	case WM_SIZE: processSizeEvent(wparam, lparam); return true;

	case WM_ENTERSIZEMOVE:
		m_inSizeMove = true;
		setFocused(false);
		if (m_mouseLocked)
		{
			ClipCursor(nullptr);
		}
		break;

	case WM_SYSCOMMAND:
		if ((wparam & 0xFFF0) != SC_MOVE)
		{
			break;
		}
		m_inMove = true;
		suspendApp();
		DefWindowProcW(hwnd, msg, wparam, lparam);
		m_inMove = false;
		resumeApp();
		return true;

	case WM_PAINT:
		if (!m_inSizeMove)
		{
			break;
		}
		{
			PAINTSTRUCT paint;
			BeginPaint(m_hwnd, &paint);
			EndPaint(m_hwnd, &paint);
		}

		if (!m_inMove)
		{
			runModalFrame();
		}
		return true;

	case WM_EXITSIZEMOVE:
		m_inSizeMove = false;
		finishResizing();
		if (GetFocus() == m_hwnd)
		{
			setFocused(true);
			if (m_mouseLocked)
			{
				clipCursorToClient(m_hwnd);
			}
		}
		break;

	case WM_SETFOCUS:
		if (m_inSizeMove)
		{
			break;
		}
		setFocused(true);
		// Losing focus drops the clip
		if (m_mouseLocked)
		{
			clipCursorToClient(m_hwnd);
		}
		break;

	case WM_KILLFOCUS: setFocused(false); break;

	case WM_CAPTURECHANGED:
		if ((HWND)lparam != m_hwnd)
		{
			releaseMouseButtons(0);
		}
		break;

	case WM_CLOSE:
		RUSH_LOG("Close requested: WM_CLOSE (close button, Alt+F4 or system)");
		requestClose();
		return true;
	}

	return false;
}

static void registerRawMouse(DWORD flags, HWND target)
{
	const RAWINPUTDEVICE mouse = {0x01, 0x02, flags, target}; // HID generic desktop, mouse
	if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse)))
	{
		RUSH_LOG_ERROR("RegisterRawInputDevices failed (%lu)", GetLastError());
	}
}

void WindowWin32::processRawMouse(HRAWINPUT handle)
{
	RAWINPUT raw;
	UINT size = sizeof(raw);
	if (GetRawInputData(handle, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == UINT(-1) || raw.header.dwType != RIM_TYPEMOUSE)
	{
		return;
	}
	const RAWMOUSE& mouse = raw.data.mouse;
	Vec2 delta((float)mouse.lLastX, (float)mouse.lLastY);
	// Remote desktops and VMs report absolute positions
	if (mouse.usFlags & MOUSE_MOVE_ABSOLUTE)
	{
		const bool virtualDesktop = (mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
		const float width = (float)GetSystemMetrics(virtualDesktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
		const float height = (float)GetSystemMetrics(virtualDesktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
		const Vec2 absolute(delta.x / 65535.0f * width, delta.y / 65535.0f * height);
		delta = m_rawAbsoluteValid ? absolute - m_rawAbsolute : Vec2(0.0f);
		m_rawAbsolute = absolute;
		m_rawAbsoluteValid = true;
	}
	if (delta.x != 0.0f || delta.y != 0.0f)
	{
		processInput(WindowEvent::MouseMove(m_mouse.pos + delta));
	}
}

void WindowWin32::warpCursor(Vec2 clientPos)
{
	m_warpTarget = Vec2(floorf(clientPos.x), floorf(clientPos.y));
	POINT pos = {(LONG)m_warpTarget.x, (LONG)m_warpTarget.y};
	ClientToScreen(m_hwnd, &pos);
	SetCursorPos(pos.x, pos.y);
}

Vec2 WindowWin32::lockAnchor() const
{
	return m_mouseLockMode == MouseLock::Pinned && !m_pinnedPastEdge ? pinnedCursorPos() : Vec2(float(m_size.x / 2), float(m_size.y / 2));
}

void WindowWin32::applyMouseLock(bool state)
{
	if (state)
	{
		clipCursorToClient(m_hwnd);
		if (m_mouseLockMode == MouseLock::Look)
		{
			m_rawAbsoluteValid = false;
			registerRawMouse(0, m_hwnd);
		}
		else
		{
			warpCursor(lockAnchor());
		}

		if (m_mouseLockMode != MouseLock::Pinned)
		{
			ShowCursor(FALSE);
		}
	}
	else
	{
		if (m_mouseLockMode == MouseLock::Look)
		{
			registerRawMouse(RIDEV_REMOVE, nullptr);
		}
		ClipCursor(nullptr);
		setPinnedPastEdge(false);

		POINT restorePos;
		restorePos.x = (LONG)m_preLockMousePos.x;
		restorePos.y = (LONG)m_preLockMousePos.y;
		ClientToScreen(m_hwnd, &restorePos);
		SetCursorPos(restorePos.x, restorePos.y);

		if (m_mouseLockMode != MouseLock::Pinned)
		{
			ShowCursor(TRUE);
		}
	}
}

void WindowWin32::setPinnedPastEdge(bool state)
{
	if (state != m_pinnedPastEdge)
	{
		m_pinnedPastEdge = state;
		ShowCursor(state ? FALSE : TRUE);
	}
}

void WindowWin32::processMouseEvent(UINT message, WPARAM wparam, LPARAM lparam)
{
	switch (message)
	{
	case WM_MOUSEHWHEEL:
		// WM_MOUSEHWHEEL is > 0 for right: negated to the x > 0 left of the other platforms
		processInput(WindowEvent::Scroll(-(float)GET_WHEEL_DELTA_WPARAM(wparam) / WHEEL_DELTA, 0.0f));
		return;
	case WM_MOUSEWHEEL:
		processInput(WindowEvent::Scroll(0.0f, (float)GET_WHEEL_DELTA_WPARAM(wparam) / WHEEL_DELTA));
		return;
	default:
		break;
	}

	const int xPos = GET_X_LPARAM(lparam);
	const int yPos = GET_Y_LPARAM(lparam);
	Vec2 pos;
	if (m_mouseLocked)
	{
		// A look lock's motion comes from WM_INPUT; the others' from the cursor, put back after each move
		if (message == WM_MOUSEMOVE)
		{
			const Vec2 delta = Vec2((float)xPos, (float)yPos) - m_warpTarget;
			if (m_mouseLockMode != MouseLock::Look && (delta.x != 0.0f || delta.y != 0.0f))
			{
				processInput(WindowEvent::MouseMove(m_mouse.pos + delta));
				if (m_mouseLockMode == MouseLock::Pinned)
				{
					const Vec2 pinned = pinnedCursorPos();
					setPinnedPastEdge(pinned.x != m_mouse.pos.x || pinned.y != m_mouse.pos.y);
				}
				warpCursor(lockAnchor());
			}
			return;
		}
		pos = m_mouse.pos;
	}
	else
	{
		const Tuple2i size = getSize();
		pos = Vec2(clamp((float)xPos, 0.0f, (float)size.x), clamp((float)yPos, 0.0f, (float)size.y));
	}

	switch (message)
	{
	case WM_MOUSEMOVE: processInput(WindowEvent::MouseMove(pos)); break;
	case WM_LBUTTONDOWN: onMouseButton(0, true, pos); break;
	case WM_LBUTTONUP: onMouseButton(0, false, pos); break;
	case WM_RBUTTONDOWN: onMouseButton(1, true, pos); break;
	case WM_RBUTTONUP: onMouseButton(1, false, pos); break;
	case WM_MBUTTONDOWN: onMouseButton(2, true, pos); break;
	case WM_MBUTTONUP: onMouseButton(2, false, pos); break;
	}
}

void WindowWin32::onMouseButton(u32 button, bool down, Vec2 pos)
{
	if (down && GetCapture() != m_hwnd)
	{
		SetCapture(m_hwnd);
	}
	processInput(down ? WindowEvent::MouseDown(pos, button) : WindowEvent::MouseUp(pos, button));
	if (!down && !m_mouse.buttons[0] && !m_mouse.buttons[1] && !m_mouse.buttons[2] && GetCapture() == m_hwnd)
	{
		ReleaseCapture();
	}
}

// Win+Space and Win+G swallow the Win key's release without taking focus
void WindowWin32::pollEvents()
{
	if (!m_osInputEnabled)
	{
		return;
	}
	const auto releaseIfUp = [this](bool& pressed, int virtualKey, Key key)
	{
		if (pressed && !(GetKeyState(virtualKey) & 0x8000))
		{
			pressed = false;
			processInput(WindowEvent::KeyUp(key));
		}
	};
	releaseIfUp(m_leftWinPressed, VK_LWIN, Key_LeftSuper);
	releaseIfUp(m_rightWinPressed, VK_RWIN, Key_RightSuper);
}

bool WindowWin32::processKeyEvent(UINT message, WPARAM wparam, LPARAM lparam)
{
	const Key key = translateKeyWin32(wparam, lparam);

	switch (message)
	{
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		if (key == Key_F4 && (m_keyboard.isKeyDown(Key_LeftAlt) || m_keyboard.isKeyDown(Key_RightAlt)) && getDesc().handleShortcutQuit)
		{
			return false;
		}
		m_leftWinPressed |= key == Key_LeftSuper;
		m_rightWinPressed |= key == Key_RightSuper;
		processInput(WindowEvent::KeyDown(key));
		return true;

	case WM_SYSKEYUP:
	case WM_KEYUP:
		// With both Shift keys down, releasing the first sends nothing
		if (key == Key_LeftShift || key == Key_RightShift)
		{
			if (!(GetKeyState(VK_LSHIFT) & 0x8000))
			{
				processInput(WindowEvent::KeyUp(Key_LeftShift));
			}
			if (!(GetKeyState(VK_RSHIFT) & 0x8000))
			{
				processInput(WindowEvent::KeyUp(Key_RightShift));
			}
			return true;
		}
		processInput(WindowEvent::KeyUp(key));
		return true;

	case WM_SYSCHAR:
	case WM_CHAR: processChar(u32(wparam)); return true;
	}

	return false;
}

void WindowWin32::finishResizing() { processResize(m_pendingSize); }

void WindowWin32::processSizeEvent(WPARAM wparam, LPARAM lparam)
{
	m_pendingSize.x = LOWORD(lparam);
	m_pendingSize.y = HIWORD(lparam);

	if (wparam == SIZE_MINIMIZED)
	{
		m_maximized = false;
		m_minimized = true;
		setFocused(false);
	}
	if (wparam == SIZE_MAXIMIZED)
	{
		m_maximized = true;
		m_minimized = false;
		finishResizing();
	}
	if (wparam == SIZE_RESTORED)
	{
		m_minimized = false;
		m_maximized = false;
		finishResizing();
	}
}

void WindowWin32::setSize(const Tuple2i& size)
{
	RECT rect = {0, 0, size.x, size.y};
	AdjustWindowRect(&rect, m_windowStyle, GetMenu(m_hwnd) != nullptr);

	SetWindowPos(m_hwnd, HWND_TOP, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
	    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOZORDER);

	if (!m_fullScreen)
	{
		m_windowedSize = size;
	}
}
bool WindowWin32::setFullscreen(bool wantFullScreen)
{
	if (wantFullScreen == m_fullScreen)
	{
		return true;
	}

	if (wantFullScreen)
	{
		m_windowedSize = m_size;

		RECT rect = {};
		GetWindowRect(m_hwnd, &rect);
		m_windowedPos.x = rect.left;
		m_windowedPos.y = rect.top;

		int w = GetSystemMetrics(SM_CXSCREEN);
		int h = GetSystemMetrics(SM_CYSCREEN);
		SetWindowLongPtr(m_hwnd, GWL_STYLE, WS_VISIBLE | WS_POPUP);
		SetWindowPos(m_hwnd, HWND_TOP, 0, 0, w, h, SWP_FRAMECHANGED);
	}
	else
	{
		SetWindowLongPtr(m_hwnd, GWL_STYLE, WS_VISIBLE | m_windowStyle);
		RECT rect = { 0, 0, m_windowedSize.x, m_windowedSize.y };
		AdjustWindowRect(&rect, m_windowStyle, GetMenu(m_hwnd) != nullptr);
		SetWindowPos(m_hwnd, HWND_TOP,
			m_windowedPos.x, m_windowedPos.y,
			rect.right - rect.left, rect.bottom - rect.top,
			SWP_FRAMECHANGED);
	}

	m_fullScreen = wantFullScreen;

	return true;
}
}

#else // RUSH_PLATFORM_WINDOWS

char WindowWin32_cpp_dummy; // suppress linker warning

#endif // RUSH_PLATFORM_WINDOWS

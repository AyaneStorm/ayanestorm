/**
 * @file asrtestwindowwin32.cpp
 * asrtestwindowwin32.cpp
 * Windows implementation of the asrenderer_test window.
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#include "asrtestwindow.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace asrtest
{

namespace
{

bool sClosed = false;

LRESULT CALLBACK onMessage(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_CLOSE)
    {
        sClosed = true;
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

bool TestWindow::create(uint32_t width, uint32_t height, const char* title)
{
    // Its own pixels, as the viewer's manifest asks: Windows stretched the window on a scaled screen.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = onMessage;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
    windowClass.lpszClassName = L"ASRTestWindow";
    RegisterClassW(&windowClass);

    wchar_t wideTitle[256];
    MultiByteToWideChar(CP_UTF8, 0, title, -1, wideTitle, 256);

    RECT rect{ 0, 0, LONG(width), LONG(height) };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND window = CreateWindowExW(0, windowClass.lpszClassName, wideTitle, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                  CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
                                  nullptr, nullptr, instance, nullptr);
    mWindow = window;
    if (window)
    {
        resize(width, height); // the frame's size follows the screen's scale, known only now
    }
    return window != nullptr;
}

bool TestWindow::pumpEvents()
{
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return !sClosed;
}

void TestWindow::resize(uint32_t width, uint32_t height)
{
    RECT rect{ 0, 0, LONG(width), LONG(height) };
    AdjustWindowRectExForDpi(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(static_cast<HWND>(mWindow)));
    SetWindowPos(static_cast<HWND>(mWindow), nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
                 SWP_NOMOVE | SWP_NOZORDER);
}

void TestWindow::pixelSize(uint32_t& width, uint32_t& height) const
{
    RECT rect;
    GetClientRect(static_cast<HWND>(mWindow), &rect);
    width = uint32_t(rect.right);
    height = uint32_t(rect.bottom);
}

asr::SurfaceTarget TestWindow::surfaceTarget() const
{
    asr::SurfaceTarget target;
    target.nativeWindow = mWindow;
    target.nativeInstance = GetModuleHandleW(nullptr);
    return target;
}

bool glContextIsCurrent()
{
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl)
    {
        return false;
    }
    using GetContext = void*(WINAPI*)();
    GetContext getContext = reinterpret_cast<GetContext>(GetProcAddress(gl, "wglGetCurrentContext"));
    return getContext && getContext();
}

} // namespace asrtest

// ==WindhawkMod==
// @id           taskmgr-dark-mode-native
// @name         Task Manager Native Dark Mode Fix
// @description  Dark theme for classic Task Manager, with highlighted tabs, white process chevrons, and optional dark performance charts.
// @version      1.14.0
// @author       Me
// @include      taskmgr.exe
// @architecture x86-64
// @compilerOptions -luxtheme -lgdi32 -luser32 -lcomctl32 -ldwmapi -lmsimg32
// ==/WindhawkMod==

// ==WindhawkModSettings==
/*
- chevrons: true
  $name: White process chevrons
- graphs: true
  $name: Graph recoloring (experimental)
- monochromeGraphs: false
  $name: Use monochrome graph traces
  $description: When graph recoloring is enabled, use white traces on black instead of each resource's color on charcoal.
- hangReports: true
  $name: Save a report if Task Manager freezes
  $description: Writes a small text file named TaskMgr-hang to your Temp folder, listing which Windows functions Task Manager was waiting in. It stays on your PC.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <atomic>
#include <algorithm>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdio.h>

typedef void (WINAPI *pfnSetPreferredAppMode)(int mode);
typedef BOOL (WINAPI *pfnAllowDarkModeForWindow)(HWND hwnd, BOOL bAllow);
typedef void (WINAPI *pfnFlushMenuThemes)();

enum AppMode { Default, AllowDark, ForceDark, ForceLight, Max };

pfnSetPreferredAppMode SetPreferredAppMode = NULL;
pfnAllowDarkModeForWindow AllowDarkModeForWindow = NULL;
pfnFlushMenuThemes FlushMenuThemes = NULL;

thread_local unsigned g_iconDrawingDepth = 0;
std::atomic<bool> g_drawChevrons{true};
enum class GraphStyle { Off, Color, Monochrome };
std::atomic<GraphStyle> g_graphStyle{GraphStyle::Off};

GraphStyle ReadGraphStyle() {
    if (!Wh_GetIntSetting(L"graphs")) return GraphStyle::Off;
    return Wh_GetIntSetting(L"monochromeGraphs") ? GraphStyle::Monochrome : GraphStyle::Color;
}

struct IconDrawingScope {
    IconDrawingScope() { ++g_iconDrawingDepth; }
    ~IconDrawingScope() { --g_iconDrawingDepth; }
};

bool PreserveBitmapColors(HDC hdc) {
    if (g_iconDrawingDepth) return true;
    if (!hdc || GetObjectType(hdc) != OBJ_MEMDC) return false;
    BITMAP bitmap = {};
    HGDIOBJ object = GetCurrentObject(hdc, OBJ_BITMAP);
    return object && GetObjectW(object, sizeof(bitmap), &bitmap) == sizeof(bitmap) &&
           bitmap.bmPlanes == 1 && bitmap.bmBitsPixel == 1;
}

// These locks only guard small lookup tables, so never wait on them forever: a thread that is
// ended while holding one would otherwise freeze the window for good.
bool TryLock(SRWLOCK *lock, bool shared = false) {
    for (int i = 0; i < 500; ++i) {
        if (shared ? TryAcquireSRWLockShared(lock) : TryAcquireSRWLockExclusive(lock)) return true;
        if (i < 50) YieldProcessor(); else SwitchToThread();
    }
    return false;
}

struct ThemeTracking {
    HTHEME hTheme;
    WCHAR szClass[64];
    unsigned references;
};
ThemeTracking g_ThemeLog[1024] = {};
int g_ThemeLogCount = 0;
SRWLOCK g_ThemeLock = SRWLOCK_INIT;

void RegisterTheme(HTHEME theme, LPCWSTR name) {
    if (!theme || !name) return;
    if (!TryLock(&g_ThemeLock)) return;
    for (int i = 0; i < g_ThemeLogCount; ++i) {
        if (g_ThemeLog[i].hTheme == theme) {
            ++g_ThemeLog[i].references;
            ReleaseSRWLockExclusive(&g_ThemeLock);
            return;
        }
    }
    if (g_ThemeLogCount < 1024) {
        ThemeTracking &entry = g_ThemeLog[g_ThemeLogCount++];
        entry.hTheme = theme;
        wcsncpy(entry.szClass, name, 63);
        entry.szClass[63] = L'\0';
        entry.references = 1;
    }
    ReleaseSRWLockExclusive(&g_ThemeLock);
}

void UnregisterTheme(HTHEME theme) {
    if (!TryLock(&g_ThemeLock)) return;
    for (int i = 0; i < g_ThemeLogCount; ++i) {
        if (g_ThemeLog[i].hTheme == theme) {
            if (--g_ThemeLog[i].references == 0) g_ThemeLog[i] = g_ThemeLog[--g_ThemeLogCount];
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_ThemeLock);
}

LPCWSTR GetThemeClassName(HTHEME theme) {
    thread_local WCHAR name[64];
    name[0] = L'\0';
    if (!TryLock(&g_ThemeLock, true)) return name;
    for (int i = 0; i < g_ThemeLogCount; ++i) {
        if (g_ThemeLog[i].hTheme == theme) {
            memcpy(name, g_ThemeLog[i].szClass, sizeof(name));
            break;
        }
    }
    ReleaseSRWLockShared(&g_ThemeLock);
    return name;
}

// Private uxtheme export (ordinal 74): the class of any theme handle, including handles
// that were opened before the mod was loaded and therefore are not in g_ThemeLog.
using GetThemeClass_t = HRESULT (WINAPI *)(HTHEME, LPWSTR, int);
GetThemeClass_t g_GetThemeClass;

using CloseThemeData_t = HRESULT (WINAPI *)(HTHEME);
CloseThemeData_t real_CloseThemeData;
HRESULT WINAPI CloseThemeData_Hook(HTHEME theme) {
    HRESULT result = real_CloseThemeData(theme);
    if (SUCCEEDED(result)) UnregisterTheme(theme);
    return result;
}

struct DCMapping {
    HDC hMemoryDC;
    HWND hWnd;
};
DCMapping g_DCMaps[128] = {};
int g_DCMapCount = 0;
SRWLOCK g_DCLock = SRWLOCK_INIT;

void RegisterDC(HDC dc, HWND hwnd) {
    if (!dc || !hwnd) return;
    if (!TryLock(&g_DCLock)) return;
    for (int i = 0; i < g_DCMapCount; ++i) {
        if (g_DCMaps[i].hMemoryDC == dc) {
            g_DCMaps[i].hWnd = hwnd;
            ReleaseSRWLockExclusive(&g_DCLock);
            return;
        }
    }
    if (g_DCMapCount < 128) g_DCMaps[g_DCMapCount++] = {dc, hwnd};
    ReleaseSRWLockExclusive(&g_DCLock);
}

void UnregisterDC(HDC dc) {
    if (!TryLock(&g_DCLock)) return;
    for (int i = 0; i < g_DCMapCount; ++i) {
        if (g_DCMaps[i].hMemoryDC == dc) {
            g_DCMaps[i] = g_DCMaps[--g_DCMapCount];
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_DCLock);
}

HWND GetWindowFromDCExtended(HDC dc) {
    if (!dc) return NULL;
    HWND hwnd = WindowFromDC(dc);
    if (hwnd) return hwnd;
    if (!TryLock(&g_DCLock, true)) return NULL;
    for (int i = 0; i < g_DCMapCount; ++i) {
        if (g_DCMaps[i].hMemoryDC == dc) {
            hwnd = g_DCMaps[i].hWnd;
            break;
        }
    }
    ReleaseSRWLockShared(&g_DCLock);
    return hwnd;
}

using GetSysColor_t = COLORREF (WINAPI *)(int nIndex);
GetSysColor_t real_GetSysColor;

using GetSysColorBrush_t = HBRUSH (WINAPI *)(int nIndex);
GetSysColorBrush_t real_GetSysColorBrush;

using SetTextColor_t = COLORREF (WINAPI *)(HDC hdc, COLORREF color);
SetTextColor_t real_SetTextColor = SetTextColor;

using SetBkColor_t = COLORREF (WINAPI *)(HDC hdc, COLORREF color);
SetBkColor_t real_SetBkColor = SetBkColor;

using CreateSolidBrush_t = HBRUSH (WINAPI *)(COLORREF color);
CreateSolidBrush_t real_CreateSolidBrush = CreateSolidBrush;

using GetStockObject_t = HGDIOBJ (WINAPI *)(int fnObject);
GetStockObject_t real_GetStockObject = GetStockObject;

using PatBlt_t = BOOL (WINAPI *)(HDC hdc, int x, int y, int w, int h, DWORD dwRop);
PatBlt_t real_PatBlt;

using BitBlt_t = BOOL (WINAPI *)(HDC hdc, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop);
BitBlt_t real_BitBlt;

using StretchBlt_t = BOOL (WINAPI *)(HDC hdcDest, int xDest, int yDest, int wDest, int hDest, HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop);
StretchBlt_t real_StretchBlt;

using OpenThemeData_t = HTHEME (WINAPI *)(HWND hwnd, LPCWSTR pszClassList);
OpenThemeData_t real_OpenThemeData;

using DrawThemeBackground_t = HRESULT (WINAPI *)(HTHEME hTheme, HDC hdc, int iPartId, int iStateId, const RECT *pRect, const RECT *pClipRect);
DrawThemeBackground_t real_DrawThemeBackground;

using CreateWindowExW_t = HWND (WINAPI *)(DWORD dwExStyle, LPCWSTR lpszClassName, LPCWSTR lpszWindowName, DWORD dwStyle, int x, int y, int nWidth, int nHeight, HWND hwndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam);
CreateWindowExW_t real_CreateWindowExW;

using SetDCBrushColor_t = COLORREF (WINAPI *)(HDC hdc, COLORREF color);
SetDCBrushColor_t real_SetDCBrushColor = SetDCBrushColor;

using SetDCPenColor_t = COLORREF (WINAPI *)(HDC hdc, COLORREF color);
SetDCPenColor_t real_SetDCPenColor;

using CreatePen_t = HPEN (WINAPI *)(int iStyle, int cWidth, COLORREF color);
CreatePen_t real_CreatePen;

using CreatePenIndirect_t = HPEN (WINAPI *)(const LOGPEN *plp);
CreatePenIndirect_t real_CreatePenIndirect;

using DwmSetWindowAttribute_t = HRESULT (WINAPI *)(HWND hwnd, DWORD dwAttribute, LPCVOID pvAttribute, DWORD cbAttribute);
DwmSetWindowAttribute_t real_DwmSetWindowAttribute;

using SetWindowTheme_t = HRESULT (WINAPI *)(HWND hwnd, LPCWSTR pszSubAppName, LPCWSTR pszSubIdList);
SetWindowTheme_t real_SetWindowTheme;

using GradientFill_t = BOOL (WINAPI *)(HDC hdc, PTRIVERTEX pVertex, ULONG nVertex, PVOID pMesh, ULONG nMesh, ULONG ulMode);
GradientFill_t real_GradientFill;

using FillRect_t = int (WINAPI *)(HDC hdc, const RECT *lprc, HBRUSH hbr);
FillRect_t real_FillRect;

using ExtTextOutW_t = BOOL (WINAPI *)(HDC hdc, int x, int y, UINT fuOptions, const RECT *lprect, LPCWSTR lpString, UINT cchString, CONST INT *lpDx);
ExtTextOutW_t real_ExtTextOutW;

using FillRgn_t = int (WINAPI *)(HDC hdc, HRGN hrgn, HBRUSH hbr);
FillRgn_t real_FillRgn;

using FrameRgn_t = int (WINAPI *)(HDC hdc, HRGN hrgn, HBRUSH hbr, int w, int h);
FrameRgn_t real_FrameRgn;

using CreateCompatibleDC_t = HDC (WINAPI *)(HDC hdc);
CreateCompatibleDC_t real_CreateCompatibleDC;

using DeleteDC_t = BOOL (WINAPI *)(HDC hdc);
DeleteDC_t real_DeleteDC;

typedef BOOL (WINAPI* pfnExtTextOutW)(HDC hdc, int x, int y, UINT options, const RECT *lprc, LPCWSTR lpString, UINT c, const int *lpDx);
typedef int (WINAPI* pfnDrawTextW)(HDC hdc, LPCWSTR lpchText, int cchText, LPRECT lprc, UINT format);
typedef int (WINAPI* pfnDrawTextExW)(HDC hdc, LPWSTR lpchText, int cchText, LPRECT lprc, UINT format, LPDRAWTEXTPARAMS lpdtp);

pfnDrawTextW real_DrawTextW = DrawTextW;
pfnDrawTextExW real_DrawTextExW = DrawTextExW;

COLORREF GetTargetBgColor(HDC hdc) {
    if (hdc) {
        HWND hwnd = GetWindowFromDCExtended(hdc);
        if (hwnd) {
            WCHAR szClass[64] = {0};
            GetClassNameW(hwnd, szClass, 64);
            if (wcscmp(szClass, L"NativeHWNDHost") == 0) {
                return RGB(0, 0, 0); 
            }
        }
    }
    return RGB(15, 15, 15); 
}

COLORREF ConvertTaskMgrColor(COLORREF color, HDC hdc) {
    BYTE r = GetRValue(color);
    BYTE g = GetGValue(color);
    BYTE b = GetBValue(color);

    if (r < 45 && g < 45 && b < 45) {
        return color;
    }

    // The light blues Windows uses for hovered and selected rows. They are so pale that the
    // general rule below would turn them into the plain background, hiding the highlight.
    int blueTint = (int)b - r;
    if (b >= 240 && g >= r && b >= g && blueTint >= 16 && blueTint <= 110) {
        int grey = 40 + (std::min)(40, blueTint / 2);
        return RGB(grey, grey, grey);
    }

    if (r > 230 && g > 230 && b > 230 && abs((int)r - g) < 12 && abs((int)g - b) < 12) {
        return GetTargetBgColor(hdc);
    }

    int deficit = (255 - r) + (255 - g) + (255 - b);

    if (deficit < 65) {
        return GetTargetBgColor(hdc);
    }

    float t = (float)(deficit - 65) / (500 - 65);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    int minGrey = 30;
    int maxGrey = 110;
    int greyVal = minGrey + (int)(t * (maxGrey - minGrey));

    return RGB(greyVal, greyVal, greyVal);
}

BOOL IsSectionHeaderFill(HDC hdc, const RECT *lprc, COLORREF brushColor) {
    BYTE r = GetRValue(brushColor);
    BYTE g = GetGValue(brushColor);
    BYTE b = GetBValue(brushColor);
    
    BOOL bIsNeutralGrey = (abs((int)r - (int)g) < 12 && abs((int)g - (int)b) < 12 && r > 180);
    if (!bIsNeutralGrey) return FALSE;
    
    RECT rcClient;
    HWND hwnd = GetWindowFromDCExtended(hdc);
    if (!hwnd || !GetClientRect(hwnd, &rcClient)) return FALSE;
    
    int fillWidth = lprc->right - lprc->left;
    int fillHeight = lprc->bottom - lprc->top;
    int clientWidth = rcClient.right - rcClient.left;
    
    return (fillWidth > (clientWidth * 9 / 10)) && (fillHeight >= 18 && fillHeight <= 35);
}

int FillSolidRect(HDC hdc, const RECT *rect, COLORREF color) {
    if (!real_FillRect) return 0;
    if (real_GetStockObject && real_SetDCBrushColor) {
        HBRUSH brush = (HBRUSH)real_GetStockObject(DC_BRUSH);
        if (brush) {
            COLORREF previous = real_SetDCBrushColor(hdc, color);
            if (previous != CLR_INVALID) {
                int result = real_FillRect(hdc, rect, brush);
                real_SetDCBrushColor(hdc, previous);
                return result;
            }
        }
    }
    if (!real_CreateSolidBrush) return 0;
    HBRUSH brush = real_CreateSolidBrush(color);
    if (!brush) return 0;
    int result = real_FillRect(hdc, rect, brush);
    DeleteObject(brush);
    return result;
}

void RefreshDarkTitle(HWND hwnd) {
    if (!hwnd || !real_DwmSetWindowAttribute || (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD)) return;
    WCHAR name[64] = {};
    GetClassNameW(hwnd, name, 64);
    if (wcscmp(name, L"TaskManagerWindow") != 0 && wcscmp(name, L"#32770") != 0) return;
    if (AllowDarkModeForWindow) AllowDarkModeForWindow(hwnd, TRUE);
    BOOL dark = TRUE;
    if (FAILED(real_DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        real_DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
}

HDC WINAPI CreateCompatibleDC_Hook(HDC hdc) {
    HDC hNewDC = real_CreateCompatibleDC ? real_CreateCompatibleDC(hdc) : NULL;
    if (hNewDC && hdc) {
        HWND hwnd = GetWindowFromDCExtended(hdc);
        if (hwnd) {
            RegisterDC(hNewDC, hwnd);
        }
    }
    return hNewDC;
}

void ForgetChevrons(HDC dc);

BOOL WINAPI DeleteDC_Hook(HDC hdc) {
    BOOL result = real_DeleteDC(hdc);
    if (result) {
        UnregisterDC(hdc);
        ForgetChevrons(hdc);
    }
    return result;
}

constexpr COLORREF kTooltipBackground = RGB(43, 43, 43);

COLORREF WINAPI GetSysColor_Hook(int nIndex) {
    if (g_iconDrawingDepth) return real_GetSysColor(nIndex);
    switch (nIndex) {
        case COLOR_WINDOW:      case COLOR_BACKGROUND: return RGB(15, 15, 15);
        case COLOR_WINDOWTEXT:  case COLOR_BTNTEXT:    case COLOR_CAPTIONTEXT:
        case COLOR_MENUTEXT:    case COLOR_INFOTEXT:   return RGB(255, 255, 255);
        case COLOR_BTNFACE:                            return RGB(25, 25, 25);
        case COLOR_MENUBAR:     case COLOR_MENU:       return RGB(15, 15, 15);
        case COLOR_ACTIVEBORDER: case COLOR_BTNSHADOW:
        case COLOR_3DLIGHT:                            return RGB(35, 35, 35);
        case COLOR_BTNHIGHLIGHT:                       return RGB(55, 55, 55);
        case COLOR_3DDKSHADOW:                          return RGB(20, 20, 20);
        case COLOR_GRAYTEXT:                           return RGB(160, 160, 160);
        case COLOR_INFOBK:                             return kTooltipBackground;
    }
    return real_GetSysColor ? real_GetSysColor(nIndex) : GetSysColor(nIndex);
}

HBRUSH WINAPI GetSysColorBrush_Hook(int nIndex) {
    if (g_iconDrawingDepth) return real_GetSysColorBrush(nIndex);
    switch (nIndex) {
        case COLOR_WINDOW:     case COLOR_BACKGROUND: { static HBRUSH b = NULL; if(!b && real_CreateSolidBrush) b = real_CreateSolidBrush(RGB(15, 15, 15)); return b; }
        case COLOR_BTNFACE:                           { static HBRUSH b = NULL; if(!b && real_CreateSolidBrush) b = real_CreateSolidBrush(RGB(25, 25, 25)); return b; }
        case COLOR_MENU:       case COLOR_MENUBAR:    { static HBRUSH b = NULL; if(!b && real_CreateSolidBrush) b = real_CreateSolidBrush(RGB(15, 15, 15)); return b; }
        case COLOR_ACTIVEBORDER: case COLOR_BTNSHADOW: case COLOR_3DLIGHT: {
            static HBRUSH brush = real_CreateSolidBrush(RGB(35, 35, 35));
            return brush ? brush : real_GetSysColorBrush(nIndex);
        }
        case COLOR_BTNHIGHLIGHT: {
            static HBRUSH brush = real_CreateSolidBrush(RGB(55, 55, 55));
            return brush ? brush : real_GetSysColorBrush(nIndex);
        }
        case COLOR_INFOBK: {
            static HBRUSH brush = real_CreateSolidBrush(kTooltipBackground);
            return brush ? brush : real_GetSysColorBrush(nIndex);
        }
        case COLOR_3DDKSHADOW: {
            static HBRUSH brush = real_CreateSolidBrush(RGB(20, 20, 20));
            return brush ? brush : real_GetSysColorBrush(nIndex);
        }
    }
    return real_GetSysColorBrush ? real_GetSysColorBrush(nIndex) : GetSysColorBrush(nIndex);
}





COLORREF WINAPI SetDCPenColor_Hook(HDC hdc, COLORREF color) {
    if (PreserveBitmapColors(hdc)) return real_SetDCPenColor(hdc, color);
    if (!real_SetDCPenColor) return color;
    
    BYTE r = GetRValue(color);
    BYTE g = GetGValue(color);
    BYTE b = GetBValue(color);
    if (r > 200 && g > 200 && b > 200) {
        return real_SetDCPenColor(hdc, RGB(45, 45, 45)); 
    }
    return real_SetDCPenColor(hdc, color);
}

HPEN WINAPI CreatePen_Hook(int iStyle, int cWidth, COLORREF color) {
    if (g_iconDrawingDepth) return real_CreatePen(iStyle, cWidth, color);
    if (!real_CreatePen) return CreatePen(iStyle, cWidth, color);
    
    BYTE r = GetRValue(color);
    BYTE g = GetGValue(color);
    BYTE b = GetBValue(color);
    if (r > 200 && g > 200 && b > 200) {
        return real_CreatePen(iStyle, cWidth, RGB(45, 45, 45));
    }
    return real_CreatePen(iStyle, cWidth, color);
}

HPEN WINAPI CreatePenIndirect_Hook(const LOGPEN *plp) {
    if (g_iconDrawingDepth) return real_CreatePenIndirect(plp);
    if (!real_CreatePenIndirect) return CreatePenIndirect(plp);
    
    if (plp) {
        BYTE r = GetRValue(plp->lopnColor);
        BYTE g = GetGValue(plp->lopnColor);
        BYTE b = GetBValue(plp->lopnColor);
        if (r > 200 && g > 200 && b > 200) {
            LOGPEN lp = *plp;
            lp.lopnColor = RGB(45, 45, 45);
            return real_CreatePenIndirect(&lp);
        }
    }
    return real_CreatePenIndirect(plp);
}


BOOL PaintDarkPattern(HDC hdc, int x, int y, int width, int height, COLORREF color) {
    HGDIOBJ brush = real_GetStockObject(DC_BRUSH);
    if (!brush) return FALSE;
    COLORREF previousColor = real_SetDCBrushColor(hdc, color);
    if (previousColor == CLR_INVALID) return FALSE;
    HGDIOBJ previousBrush = SelectObject(hdc, brush);
    if (!previousBrush || previousBrush == HGDI_ERROR) {
        real_SetDCBrushColor(hdc, previousColor);
        return FALSE;
    }
    BOOL result = real_PatBlt(hdc, x, y, width, height, PATCOPY);
    SelectObject(hdc, previousBrush);
    real_SetDCBrushColor(hdc, previousColor);
    return result;
}

BOOL WINAPI PatBlt_Hook(HDC hdc, int x, int y, int w, int h, DWORD rop) {
    if ((rop == WHITENESS || rop == PATCOPY) &&
        !PreserveBitmapColors(hdc) && GetWindowFromDCExtended(hdc)) {
        if (rop == WHITENESS) {
            return PaintDarkPattern(hdc, x, y, w, h, GetTargetBgColor(hdc));
        }
        if (rop == PATCOPY) {
            HGDIOBJ brush = GetCurrentObject(hdc, OBJ_BRUSH);
            LOGBRUSH info = {};
            if (brush && GetObjectW(brush, sizeof(info), &info) == sizeof(info) && info.lbStyle == BS_SOLID) {
                COLORREF color = brush == real_GetStockObject(DC_BRUSH) ? GetDCBrushColor(hdc) : info.lbColor;
                COLORREF target = ConvertTaskMgrColor(color, hdc);
                if (target != color) return PaintDarkPattern(hdc, x, y, w, h, target);
            }
        }
    }
    return real_PatBlt(hdc, x, y, w, h, rop);
}

// peak carries the strongest trace color of the chart between a full copy and later partial ones.
bool DarkenChartPixels(BYTE *pixels, int count, GraphStyle style, int &peak, bool known) {
    int light = 0;
    for (int i = 0; i < count; ++i) {
        const BYTE *p = pixels + i * 4;
        int low = (std::min)({p[0], p[1], p[2]});
        int chroma = (std::max)({p[0], p[1], p[2]}) - low;
        if (chroma <= 12 && low >= 185) ++light;
        peak = (std::max)(peak, chroma);
    }
    // This is the actual frame being presented, so a uniformly light idle chart is valid.
    if (count == 0 || (!known && light * 5 < count)) return false;
    for (int i = 0; i < count; ++i) {
        BYTE *p = pixels + i * 4;
        int lum = (p[0] + p[1] + p[2]) / 3;
        int low = (std::min)({p[0], p[1], p[2]});
        int chroma = (std::max)({p[0], p[1], p[2]}) - low;
        if (style == GraphStyle::Monochrome) {
            int gray = chroma > 12 ? (chroma * 255 + peak / 2) / peak :
                (lum >= 185 ? 0 : (std::clamp)((227 - lum) * 48 / 177, 0, 48));
            p[0] = p[1] = p[2] = static_cast<BYTE>(gray);
        } else {
            int base = 15 + (std::max)(0, 205 - lum) * 40 / 205;
            if (chroma <= 3) {
                p[0] = p[1] = p[2] = static_cast<BYTE>(base);
            } else {
                base += (std::min)(24, chroma / 4);
                int span = (std::min)(245 - base, (3 * chroma + 1) / 2);
                for (int c = 0; c < 3; ++c)
                    p[c] = static_cast<BYTE>(base + ((p[c] - low) * span + chroma / 2) / chroma);
            }
        }
        p[3] = 255;
    }
    return true;
}

constexpr WCHAR kChartPeakProp[] = L"TaskMgrDarkChartPeak";

bool PaintChartCopy(HDC dst, int x, int y, HDC src, int sx, int sy, int width, int height) {
    GraphStyle style = g_graphStyle.load(std::memory_order_relaxed);
    if (style == GraphStyle::Off || g_iconDrawingDepth || !src || !real_BitBlt ||
        !real_CreateCompatibleDC || !real_DeleteDC || x < 0 || y < 0 || width <= 0 || height <= 0 ||
        width > 4096 || height > 4096 || width * height > 4000000) return false;
    HWND hwnd = WindowFromDC(dst);
    WCHAR name[32];
    RECT client;
    if (!hwnd || !GetClassNameW(hwnd, name, 32) || wcscmp(name, L"CvChartWindow") != 0 ||
        !GetClientRect(hwnd, &client) || x + width > client.right || y + height > client.bottom ||
        client.right < 24 || client.bottom < 16 || !RectVisible(dst, &client) ||
        GetObjectType(src) != OBJ_MEMDC || GetMapMode(src) != MM_TEXT || GetMapMode(dst) != MM_TEXT ||
        GetLayout(src) != 0 || GetLayout(dst) != 0 ||
        GetGraphicsMode(src) != GM_COMPATIBLE || GetGraphicsMode(dst) != GM_COMPATIBLE) return false;

    bool whole = width == client.right && height == client.bottom;
    int stored = static_cast<int>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, kChartPeakProp)));
    int peak = whole || !stored ? 0 : stored - 1;

    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    HDC buffer = real_CreateCompatibleDC(dst);
    if (!buffer) return false;
    void *bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dst, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ previous = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    bool painted = false;
    if (previous && previous != HGDI_ERROR) {
        // Only read the chart's own back buffer. Never sample the screen, even when occluded.
        if (bits && real_BitBlt(buffer, 0, 0, width, height, src, sx, sy, SRCCOPY) &&
            GdiFlush() && DarkenChartPixels(static_cast<BYTE *>(bits), width * height, style, peak, !whole && stored)) {
            if (whole) SetPropW(hwnd, kChartPeakProp, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(peak + 1)));
            painted = real_BitBlt(dst, x, y, width, height, buffer, 0, 0, SRCCOPY) != FALSE;
        }
        SelectObject(buffer, previous);
    }
    if (bitmap) DeleteObject(bitmap);
    real_DeleteDC(buffer);
    return painted;
}

BOOL DrawExpansionChevron(HDC dc, const RECT *rect, int direction);
bool ChevronVisible(HDC dc, const RECT *rect, int direction);

// Task Manager paints a row's chevron first and can fill the row's background afterwards.
// Remember the chevrons of the current frame and draw them again right before it is shown.
struct PendingChevron {
    HDC dc;
    RECT rect;  // Device coordinates: the origin of a paint buffer can change before it is copied.
    RECT clip;
    int direction;
    DWORD time;
};
thread_local PendingChevron t_chevrons[128];
thread_local int t_chevronCount = 0;
thread_local HDC t_paintDC = NULL;

void RememberChevron(HDC dc, const RECT *rect, int direction) {
    if ((dc != t_paintDC && GetObjectType(dc) != OBJ_MEMDC)) return;
    if (t_chevronCount == 128) t_chevronCount = 0;
    PendingChevron item = {dc, *rect, {}, direction, GetTickCount()};
    if (GetClipBox(dc, &item.clip) <= NULLREGION) return;  // Error or nothing visible.
    LPtoDP(dc, reinterpret_cast<POINT *>(&item.rect), 2);
    LPtoDP(dc, reinterpret_cast<POINT *>(&item.clip), 2);
    for (int i = 0; i < t_chevronCount; ++i) {
        if (t_chevrons[i].dc == dc && EqualRect(&t_chevrons[i].rect, &item.rect)) {
            t_chevrons[i] = item;
            return;
        }
    }
    t_chevrons[t_chevronCount++] = item;
}

void ForgetChevrons(HDC dc) {
    int kept = 0;
    for (int i = 0; i < t_chevronCount; ++i) {
        if (t_chevrons[i].dc != dc) t_chevrons[kept++] = t_chevrons[i];
    }
    t_chevronCount = kept;
}

void FlushChevrons(HDC dc) {
    if (!t_chevronCount || !dc) return;
    for (int i = 0; i < t_chevronCount; ++i) {
        PendingChevron item = t_chevrons[i];
        if (item.dc != dc || GetTickCount() - item.time > 1000) continue;  // Not of this frame.
        int saved = SaveDC(dc);
        if (!saved) continue;
        DPtoLP(dc, reinterpret_cast<POINT *>(&item.rect), 2);
        DPtoLP(dc, reinterpret_cast<POINT *>(&item.clip), 2);
        IntersectClipRect(dc, item.clip.left, item.clip.top, item.clip.right, item.clip.bottom);
        // Only if it was really covered: smooth edges drawn twice would look thick.
        if (!ChevronVisible(dc, &item.rect, item.direction)) DrawExpansionChevron(dc, &item.rect, item.direction);
        RestoreDC(dc, saved);
    }
    ForgetChevrons(dc);
}

decltype(&BeginPaint) real_BeginPaint;
HDC WINAPI BeginPaint_Hook(HWND hwnd, LPPAINTSTRUCT paint) {
    HDC dc = real_BeginPaint(hwnd, paint);
    if (dc) {
        ForgetChevrons(dc);
        t_paintDC = dc;
    }
    return dc;
}

decltype(&EndPaint) real_EndPaint;
BOOL WINAPI EndPaint_Hook(HWND hwnd, const PAINTSTRUCT *paint) {
    if (paint && paint->hdc) {
        FlushChevrons(paint->hdc);
        if (t_paintDC == paint->hdc) t_paintDC = NULL;
    }
    return real_EndPaint(hwnd, paint);
}

BOOL WINAPI BitBlt_Hook(HDC hdc, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop) {
    if (rop == SRCCOPY && t_chevronCount) FlushChevrons(hdcSrc);
    if (rop == SRCCOPY && PaintChartCopy(hdc, x, y, hdcSrc, x1, y1, cx, cy)) return TRUE;
    if (rop == WHITENESS && !PreserveBitmapColors(hdc) && GetWindowFromDCExtended(hdc)) {
        return PaintDarkPattern(hdc, x, y, cx, cy, GetTargetBgColor(hdc));
    }
    return real_BitBlt(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop);
}

BOOL WINAPI StretchBlt_Hook(HDC hdcDest, int xDest, int yDest, int wDest, int hDest,
                          HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop) {
    if (rop == SRCCOPY && wSrc == wDest && hSrc == hDest &&
        PaintChartCopy(hdcDest, xDest, yDest, hdcSrc, xSrc, ySrc, wDest, hDest)) return TRUE;
    if (rop == WHITENESS && !PreserveBitmapColors(hdcDest) && GetWindowFromDCExtended(hdcDest)) {
        return PaintDarkPattern(hdcDest, xDest, yDest, wDest, hDest, GetTargetBgColor(hdcDest));
    }
    return real_StretchBlt(hdcDest, xDest, yDest, wDest, hDest, hdcSrc, xSrc, ySrc, wSrc, hSrc, rop);
}

bool IsBackgroundRectangle(float width, float height) {
    return (width >= 48.0f && height >= 24.0f) ||
           (width > 0.0f && width <= 16.0f && height >= 96.0f);
}

bool IsNearWhite(COLORREF color) {
    int r = GetRValue(color);
    int g = GetGValue(color);
    int b = GetBValue(color);
    return r >= 210 && g >= 210 && b >= 210 &&
           abs(r - g) <= 12 && abs(r - b) <= 12 && abs(g - b) <= 12;
}

using Rectangle_t = BOOL (WINAPI *)(HDC, int, int, int, int);
Rectangle_t real_Rectangle;
BOOL WINAPI Rectangle_Hook(HDC dc, int left, int top, int right, int bottom) {
    if (IsBackgroundRectangle(static_cast<float>(right) - left, static_cast<float>(bottom) - top) &&
        !PreserveBitmapColors(dc)) {
        HGDIOBJ originalBrush = GetCurrentObject(dc, OBJ_BRUSH);
        LOGBRUSH info = {};
        if (originalBrush && GetObjectW(originalBrush, sizeof(info), &info) == sizeof(info) && info.lbStyle == BS_SOLID) {
            COLORREF color = originalBrush == real_GetStockObject(DC_BRUSH) ? GetDCBrushColor(dc) : info.lbColor;
            if (IsNearWhite(color)) {
                HGDIOBJ brush = real_GetStockObject(DC_BRUSH);
                if (brush) {
                    COLORREF oldColor = real_SetDCBrushColor(dc, GetTargetBgColor(dc));
                    if (oldColor != CLR_INVALID) {
                        HGDIOBJ oldBrush = SelectObject(dc, brush);
                        if (oldBrush && oldBrush != HGDI_ERROR) {
                            BOOL result = real_Rectangle(dc, left, top, right, bottom);
                            SelectObject(dc, oldBrush);
                            real_SetDCBrushColor(dc, oldColor);
                            return result;
                        }
                        real_SetDCBrushColor(dc, oldColor);
                    }
                }
            }
        }
    }
    return real_Rectangle(dc, left, top, right, bottom);
}

thread_local unsigned g_themeOpenDepth = 0;
struct ThemeOpenScope {
    ThemeOpenScope() { ++g_themeOpenDepth; }
    ~ThemeOpenScope() { --g_themeOpenDepth; }
};
using OpenThemeDataEx_t = HTHEME (WINAPI *)(HWND, LPCWSTR, DWORD);
using OpenThemeDataForDpi_t = HTHEME (WINAPI *)(HWND, LPCWSTR, UINT);
OpenThemeDataEx_t real_OpenThemeDataEx;
OpenThemeDataForDpi_t real_OpenThemeDataForDpi;

HTHEME WINAPI OpenThemeData_Hook(HWND hwnd, LPCWSTR name) {
    ThemeOpenScope scope;
    HTHEME theme = real_OpenThemeData(hwnd, name);
    if (g_themeOpenDepth == 1) RegisterTheme(theme, name);
    return theme;
}

HTHEME WINAPI OpenThemeDataEx_Hook(HWND hwnd, LPCWSTR name, DWORD flags) {
    ThemeOpenScope scope;
    HTHEME theme = real_OpenThemeDataEx(hwnd, name, flags);
    if (g_themeOpenDepth == 1) RegisterTheme(theme, name);
    return theme;
}

HTHEME WINAPI OpenThemeDataForDpi_Hook(HWND hwnd, LPCWSTR name, UINT dpi) {
    ThemeOpenScope scope;
    HTHEME theme = real_OpenThemeDataForDpi(hwnd, name, dpi);
    if (g_themeOpenDepth == 1) RegisterTheme(theme, name);
    return theme;
}

class ThemeClipScope {
    HDC dc;
    int saved = 0;
public:
    ThemeClipScope(HDC target, const RECT *clip) : dc(target) {
        if (clip) {
            saved = SaveDC(dc);
            if (saved && IntersectClipRect(dc, clip->left, clip->top, clip->right, clip->bottom) == ERROR) {
                RestoreDC(dc, saved);
                saved = 0;
            }
        }
    }
    bool Ready(const RECT *clip) const { return !clip || saved != 0; }
    ~ThemeClipScope() { if (saved) RestoreDC(dc, saved); }
    ThemeClipScope(const ThemeClipScope &) = delete;
    ThemeClipScope &operator=(const ThemeClipScope &) = delete;
};

bool IsThemeClass(LPCWSTR name, LPCWSTR expected) {
    if (!name) return false;
    LPCWSTR base = name;
    for (LPCWSTR pos = name; *pos; ++pos) {
        if (pos[0] == L':' && pos[1] == L':') base = pos + 2;
    }
    return _wcsicmp(base, expected) == 0;
}

int ExpansionGlyphDirection(LPCWSTR name, int part, int state) {
    if (IsThemeClass(name, L"TreeView") && (part == 2 || part == 4)) {
        if (state == 1) return 1;
        if (state == 2) return 2;
    }
    if (IsThemeClass(name, L"ListView") && state >= 1 && state <= 3) {
        if (part == 8) return 1;
        if (part == 9) return 2;
    }
    return 0;
}

// ChevronRight and ChevronDown of the icon font that Windows itself uses for its arrows.
struct ChevronFont {
    int height = 0;  // 0: not created yet, -1: the font is not installed.
    HFONT font = NULL;
    GLYPHMETRICS metrics[2] = {};
};
constexpr WCHAR kChevronGlyphs[2] = {0xE76C, 0xE70D};
thread_local ChevronFont t_chevronFont;

bool PrepareChevronFont(HDC dc, int height) {
    ChevronFont &cache = t_chevronFont;
    if (cache.height == -1) return false;
    if (cache.height == height) return SelectObject(dc, cache.font) != NULL;
    HFONT replaced = cache.font;
    cache = {};
    for (LPCWSTR name : {L"Segoe MDL2 Assets", L"Segoe Fluent Icons"}) {
        // Grey smoothing: ClearType would leave colored edges on such thin strokes.
        HFONT font = CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, name);
        if (!font) continue;
        HGDIOBJ previous = SelectObject(dc, font);
        WCHAR actual[LF_FACESIZE] = {};
        WORD indices[2] = {};
        const MAT2 identity = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
        if (GetTextFaceW(dc, LF_FACESIZE, actual) && _wcsicmp(actual, name) == 0 &&
            GetGlyphIndicesW(dc, kChevronGlyphs, 2, indices, GGI_MARK_NONEXISTING_GLYPHS) == 2 &&
            indices[0] != 0xFFFF && indices[1] != 0xFFFF &&
            GetGlyphOutlineW(dc, kChevronGlyphs[0], GGO_METRICS, &cache.metrics[0], 0, NULL, &identity) != GDI_ERROR &&
            GetGlyphOutlineW(dc, kChevronGlyphs[1], GGO_METRICS, &cache.metrics[1], 0, NULL, &identity) != GDI_ERROR) {
            cache.font = font;
            cache.height = height;
            if (replaced) DeleteObject(replaced);
            return true;
        }
        SelectObject(dc, previous);
        DeleteObject(font);
    }
    if (replaced) DeleteObject(replaced);
    cache.height = -1;
    return false;
}

bool DrawChevronGlyph(HDC dc, const RECT *rect, int direction) {
    int size = (std::min)(rect->right - rect->left, rect->bottom - rect->top);
    if (size < 5) return false;
    int saved = SaveDC(dc);
    if (!saved) return false;
    bool drawn = false;
    // 9 px at 100% scaling, the size Windows uses for tree chevrons.
    if (PrepareChevronFont(dc, (std::min)(size, MulDiv(9, GetDeviceCaps(dc, LOGPIXELSY), 96)))) {
        // Center the visible shape, not the character cell around it.
        const GLYPHMETRICS &shape = t_chevronFont.metrics[direction == 1 ? 0 : 1];
        int x = (rect->left + rect->right - static_cast<int>(shape.gmBlackBoxX)) / 2 - shape.gmptGlyphOrigin.x;
        int y = (rect->top + rect->bottom - static_cast<int>(shape.gmBlackBoxY)) / 2 + shape.gmptGlyphOrigin.y;
        SetTextAlign(dc, TA_LEFT | TA_BASELINE | TA_NOUPDATECP);
        SetTextCharacterExtra(dc, 0);
        SetBkMode(dc, TRANSPARENT);
        real_SetTextColor(dc, RGB(255, 255, 255));
        drawn = (real_ExtTextOutW ? real_ExtTextOutW : ExtTextOutW)(
            dc, x, y, ETO_CLIPPED, rect, &kChevronGlyphs[direction == 1 ? 0 : 1], 1, NULL) != FALSE;
    }
    RestoreDC(dc, saved);
    return drawn;
}

// Is the chevron still there? Every chevron crosses the middle line of its box.
bool ChevronVisible(HDC dc, const RECT *rect, int direction) {
    int cx = (rect->left + rect->right) / 2, cy = (rect->top + rect->bottom) / 2;
    COLORREF base = direction == 1 ? GetPixel(dc, rect->left, cy) : GetPixel(dc, cx, rect->top);
    if (base == CLR_INVALID) return true;  // Clipped: nothing of it is being shown now.
    int length = direction == 1 ? rect->right - rect->left : rect->bottom - rect->top;
    for (int i = 1; i < length; ++i) {
        COLORREF pixel = direction == 1 ? GetPixel(dc, rect->left + i, cy) : GetPixel(dc, cx, rect->top + i);
        if (pixel != CLR_INVALID && GetGValue(pixel) > GetGValue(base) + 50) return true;
    }
    return false;
}

BOOL DrawExpansionChevron(HDC dc, const RECT *rect, int direction) {
    if (!rect || !direction || !real_CreatePen) return FALSE;
    if (DrawChevronGlyph(dc, rect, direction)) return TRUE;
    int width = rect->right - rect->left;
    int height = rect->bottom - rect->top;
    int size = width < height ? width : height;
    if (size < 5) return FALSE;
    // About 4 px at 100% scaling, like the original glyph, even if the element is as tall as the row.
    int radius = (std::min)(size / 4, MulDiv(4, GetDeviceCaps(dc, LOGPIXELSY), 96));
    if (radius < 2) radius = 2;
    int stroke = size >= 20 ? 2 : 1;
    HPEN pen = real_CreatePen(PS_SOLID, stroke, RGB(255, 255, 255));
    if (!pen) return FALSE;
    int saved = SaveDC(dc);
    if (!saved) { DeleteObject(pen); return FALSE; }
    HGDIOBJ previous = SelectObject(dc, pen);
    BOOL result = FALSE;
    if (previous && previous != HGDI_ERROR &&
        IntersectClipRect(dc, rect->left, rect->top, rect->right, rect->bottom) != ERROR) {
        int cx = rect->left + width / 2;
        int cy = rect->top + height / 2;
        POINT points[3];
        if (direction == 1) {
            points[0] = {cx - radius / 2, cy - radius};
            points[1] = {cx + radius / 2 + 1, cy};
            points[2] = {cx - radius / 2, cy + radius};
        } else {
            points[0] = {cx - radius, cy - radius / 2};
            points[1] = {cx, cy + radius / 2 + 1};
            points[2] = {cx + radius, cy - radius / 2};
        }
        SetROP2(dc, R2_COPYPEN);
        result = Polyline(dc, points, 3);
    }
    RestoreDC(dc, saved);
    DeleteObject(pen);
    return result;
}

// Fills only where something light would otherwise shine through.
bool DarkenLightArea(HDC dc, const RECT *rect, COLORREF color) {
    COLORREF pixel = GetPixel(dc, (rect->left + rect->right) / 2, (rect->top + rect->bottom) / 2);
    return pixel != CLR_INVALID && IsNearWhite(pixel) && FillSolidRect(dc, rect, color);
}

bool IsThemeOf(HTHEME theme, LPCWSTR tracked, LPCWSTR expected) {
    if (IsThemeClass(tracked, expected)) return true;
    WCHAR name[128] = {};
    return theme && g_GetThemeClass && SUCCEEDED(g_GetThemeClass(theme, name, 128)) &&
           IsThemeClass(name, expected);
}

bool IsTooltipWindow(HWND hwnd) {
    WCHAR name[32] = {};
    return hwnd && GetClassNameW(hwnd, name, 32) && _wcsicmp(name, TOOLTIPS_CLASSW) == 0;
}

// The box of a tip. Its text is already made light by the text hooks.
bool DrawDarkTooltip(HTHEME theme, LPCWSTR cls, HDC dc, int part, const RECT *rect) {
    if (part != TTP_STANDARD && part != TTP_STANDARDTITLE) return false;
    bool known = cls && *cls;  // Ask uxtheme only about themes opened before the mod was loaded.
    if (!(known ? IsThemeClass(cls, L"Tooltip") : IsThemeOf(theme, cls, L"Tooltip")) &&
        !IsTooltipWindow(GetWindowFromDCExtended(dc))) return false;
    if (!FillSolidRect(dc, rect, RGB(100, 100, 100))) return false;
    RECT inner = *rect;
    InflateRect(&inner, -1, -1);
    if (inner.right > inner.left && inner.bottom > inner.top) FillSolidRect(dc, &inner, kTooltipBackground);
    return true;
}

// What happened while one DirectUI element was painting itself.
struct DuiPaintState {
    void *element = nullptr;
    bool chevron = false;     // The expand/collapse image of a process row.
    bool background = false;  // The element has a themed background, whether or not it drew.
    int glyphState = 0;       // 1 collapsed, 2 expanded, 0 unknown.
};
thread_local DuiPaintState *t_duiPaint = nullptr;

// TVP_TREEITEM: the background of process rows and of the Performance sidebar entries.
bool DrawDarkTreeItem(HDC dc, int state, const RECT *rect) {
    switch (state) {
        case TREIS_HOT:              return FillSolidRect(dc, rect, RGB(50, 50, 50)) != 0;
        case TREIS_SELECTED:         return FillSolidRect(dc, rect, RGB(62, 62, 62)) != 0;
        case TREIS_SELECTEDNOTFOCUS: return FillSolidRect(dc, rect, RGB(55, 55, 55)) != 0;
        case TREIS_HOTSELECTED:      return FillSolidRect(dc, rect, RGB(74, 74, 74)) != 0;
    }
    // A normal row is transparent in the original theme. Filling it here is what used to
    // erase the highlight and the chevron painted underneath.
    DarkenLightArea(dc, rect, RGB(15, 15, 15));
    return true;
}

// Rows and chevrons for both theme drawing functions.
bool DrawDarkTreePart(HTHEME theme, LPCWSTR cls, HDC dc, int part, int state, const RECT *rect) {
    if (part != TVP_TREEITEM && part != TVP_GLYPH && part != TVP_HOTGLYPH) return false;
    if (!IsThemeOf(theme, cls, L"TreeView")) return false;
    if (part == TVP_TREEITEM) return DrawDarkTreeItem(dc, state, rect);
    int direction = ExpansionGlyphDirection(L"TreeView", part, state);
    // DuiPaintChevron draws it as soon as this element is done painting.
    if (direction && t_duiPaint && t_duiPaint->chevron && g_drawChevrons.load(std::memory_order_relaxed)) return true;
    if (!direction || !g_drawChevrons.load(std::memory_order_relaxed) ||
        !DrawExpansionChevron(dc, rect, direction)) return false;
    RememberChevron(dc, rect, direction);
    return true;
}

bool DrawDarkTab(HDC dc, int part, int state, const RECT *rect) {
    bool item = part >= TABP_TABITEM && part <= TABP_TOPTABITEMBOTHEDGE;
    if (!item && part != TABP_PANE && part != TABP_BODY) return false;
    COLORREF background = RGB(20, 20, 20);
    if (item && state == TIS_HOT) background = RGB(46, 46, 46);
    if (item && (state == TIS_SELECTED || state == TIS_FOCUSED)) background = RGB(38, 38, 38);
    if (!FillSolidRect(dc, rect, background)) return false;
    if (item && (state == TIS_SELECTED || state == TIS_FOCUSED)) {
        RECT indicator = *rect;
        // Scale the underline with the tab height, including at higher DPI.
        LONG height = rect->bottom - rect->top;
        if (height <= 0) return true;
        LONG thickness = 1 + height / 16;
        indicator.top = rect->bottom - thickness;
        return FillSolidRect(dc, &indicator, RGB(112, 186, 250)) != 0;
    }
    return true;
}

void NoteThemePart(int part, int state) {
    if (t_duiPaint && t_duiPaint->chevron && (part == TVP_GLYPH || part == TVP_HOTGLYPH) &&
        (state == GLPS_CLOSED || state == GLPS_OPENED)) t_duiPaint->glyphState = state;
}

using DrawThemeBackgroundEx_t = HRESULT (WINAPI *)(HTHEME, HDC, int, int, const RECT *, const DTBGOPTS *);
DrawThemeBackgroundEx_t real_DrawThemeBackgroundEx;
HRESULT WINAPI DrawThemeBackgroundEx_Hook(HTHEME theme, HDC dc, int part, int state,
                                         const RECT *rect, const DTBGOPTS *options) {
    NoteThemePart(part, state);
    if (rect && (!options || (options->dwSize == sizeof(DTBGOPTS) && !(options->dwFlags & ~DTBG_CLIPRECT)))) {
        LPCWSTR cls = GetThemeClassName(theme);
        bool tab = IsThemeClass(cls, L"Tab");
        int direction = g_drawChevrons.load(std::memory_order_relaxed) ? ExpansionGlyphDirection(cls, part, state) : 0;
        bool tree = part == TVP_TREEITEM || part == TVP_GLYPH || part == TVP_HOTGLYPH;
        if (tab || direction || tree) {
            const RECT *clipRect = options && (options->dwFlags & DTBG_CLIPRECT) ? &options->rcClip : nullptr;
            ThemeClipScope clip(dc, clipRect);
            if (clip.Ready(clipRect) && !tab && DrawDarkTooltip(theme, cls, dc, part, rect)) return S_OK;
            if (clip.Ready(clipRect) && tree && !tab && DrawDarkTreePart(theme, cls, dc, part, state, rect)) return S_OK;
            if (clip.Ready(clipRect) && (tab || direction) &&
                (tab ? DrawDarkTab(dc, part, state, rect) : DrawExpansionChevron(dc, rect, direction))) return S_OK;
        }
    }
    return real_DrawThemeBackgroundEx(theme, dc, part, state, rect, options);
}

HRESULT WINAPI DrawThemeBackground_Hook(HTHEME hTheme, HDC hdc, int iPartId, int iStateId, const RECT *pRect, const RECT *pClipRect) {
    NoteThemePart(iPartId, iStateId);
    if (!real_DrawThemeBackground) {
        return DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    }
    
    if (!pRect) return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    ThemeClipScope clip(hdc, pClipRect);
    if (!clip.Ready(pClipRect)) return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);

    LPCWSTR cls = hTheme ? GetThemeClassName(hTheme) : NULL;
    if (DrawDarkTooltip(hTheme, cls, hdc, iPartId, pRect)) return S_OK;
    if (DrawDarkTreePart(hTheme, cls, hdc, iPartId, iStateId, pRect)) return S_OK;

    int direction = ExpansionGlyphDirection(cls, iPartId, iStateId);
    if (direction) {
        if (g_drawChevrons.load(std::memory_order_relaxed) &&
            DrawExpansionChevron(hdc, pRect, direction)) return S_OK;
        return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    }

    if (IsThemeClass(cls, L"Tab")) {
        if (DrawDarkTab(hdc, iPartId, iStateId, pRect)) return S_OK;
        return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    }

    bool isMenu = cls && wcsstr(cls, L"Menu");
    if (!isMenu && (iPartId == 7 || iPartId == 8)) {
        HWND hwnd = WindowFromDC(hdc);
        WCHAR name[64] = {};
        isMenu = hwnd && GetClassNameW(hwnd, name, 64) && wcscmp(name, L"TaskManagerWindow") == 0;
    }
    
    if (isMenu) {
        if (iPartId == 7) { // MENU_BARBACKGROUND
            FillSolidRect(hdc, pRect, RGB(0, 0, 0));
            return S_OK;
        }
        if (iPartId == 8) { // MENU_BARITEM
            COLORREF bg = RGB(0, 0, 0); // Pure Black when idle
            if (iStateId == 2 || iStateId == 3) { // MBI_HOT or MBI_PUSHED
                bg = RGB(55, 55, 55); 
            }
            FillSolidRect(hdc, pRect, bg);
            return S_OK;
        }
        if (iPartId == 9) { // MENU_POPUPBACKGROUND
            FillSolidRect(hdc, pRect, RGB(25, 25, 25));
            return S_OK;
        }
        if (iPartId == 14) { // MENU_POPUPITEM
            COLORREF bg = RGB(25, 25, 25);
            if (iStateId == 2) { // MPI_HOT
                bg = RGB(50, 50, 50);
            }
            FillSolidRect(hdc, pRect, bg);
            return S_OK;
        }
    }

    if (cls && wcscmp(cls, L"Button") == 0) {
        if (iPartId == 1) { // BP_PUSHBUTTON
            COLORREF btnBg = RGB(45, 45, 45);
            COLORREF btnBorder = RGB(80, 80, 80);
            
            if (iStateId == 2) { // PBS_HOT
                btnBg = RGB(65, 65, 65);
                btnBorder = RGB(110, 110, 110);
            } else if (iStateId == 3) { // PBS_PRESSED
                btnBg = RGB(25, 25, 25);
                btnBorder = RGB(60, 60, 60);
            } else if (iStateId == 4) { // PBS_DISABLED
                btnBg = RGB(30, 30, 30);
                btnBorder = RGB(45, 45, 45);
            } else if (iStateId == 5) { // PBS_DEFAULTED
                btnBg = RGB(45, 45, 45);
                btnBorder = RGB(0, 120, 215); 
            }
            
            FillSolidRect(hdc, pRect, btnBg);
            
            if (real_CreatePen && real_GetStockObject) {
                HPEN hPen = real_CreatePen(PS_SOLID, 1, btnBorder);
                if (hPen) {
                    HGDIOBJ oldPen = SelectObject(hdc, hPen);
                    HGDIOBJ oldBrush = SelectObject(hdc, real_GetStockObject(NULL_BRUSH));
                    Rectangle(hdc, pRect->left, pRect->top, pRect->right, pRect->bottom);
                    SelectObject(hdc, oldBrush);
                    SelectObject(hdc, oldPen);
                    DeleteObject(hPen);
                }
            }
            return S_OK;
        }
    }

    if (cls && wcscmp(cls, L"Header") == 0) {
        FillSolidRect(hdc, pRect, RGB(30, 30, 30));
        
        if (real_CreatePen) {
            HPEN hPen = CreatePen(PS_SOLID, 1, RGB(60, 60, 60));
            if (hPen) {
                HGDIOBJ oldPen = SelectObject(hdc, hPen);
                MoveToEx(hdc, pRect->right - 1, pRect->top, NULL);
                LineTo(hdc, pRect->right - 1, pRect->bottom);
                SelectObject(hdc, oldPen);
                DeleteObject(hPen);
            }
        }
        return S_OK;
    }
    
    return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
}

std::atomic<HWND> g_mainWindow{NULL};

HWND WINAPI CreateWindowExW_Hook(DWORD dwExStyle, LPCWSTR lpszClassName, LPCWSTR lpszWindowName, DWORD dwStyle, int x, int y, int nWidth, int nHeight, HWND hwndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam) {
    HWND hwnd = real_CreateWindowExW ? real_CreateWindowExW(dwExStyle, lpszClassName, lpszWindowName, dwStyle, x, y, nWidth, nHeight, hwndParent, hMenu, hInstance, lpParam) : 
                                     CreateWindowExW(dwExStyle, lpszClassName, lpszWindowName, dwStyle, x, y, nWidth, nHeight, hwndParent, hMenu, hInstance, lpParam);
    
    // Message-only windows (COM, input methods, timers) are never drawn. Leave them alone.
    if (hwnd && hwndParent != HWND_MESSAGE) {
        DWORD pid;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == GetCurrentProcessId()) {
            WCHAR szClass[64] = {0};
            GetClassNameW(hwnd, szClass, 64);
            if (wcscmp(szClass, L"TaskManagerWindow") == 0) g_mainWindow = hwnd;
            
            if (wcscmp(szClass, L"#32770") == 0 && !(dwStyle & WS_CHILD)) {
                if (AllowDarkModeForWindow) AllowDarkModeForWindow(hwnd, TRUE);
                if (real_DwmSetWindowAttribute) {
                    BOOL dark = TRUE;
                    if (FAILED(real_DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
                        real_DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
                    }
                }
            }

            // Skip standard dialog classes entirely - let Windows handle them
            if (wcscmp(szClass, L"#32770") != 0 && 
                wcscmp(szClass, L"Edit") != 0 &&
                wcscmp(szClass, L"Button") != 0 &&
                wcscmp(szClass, L"ComboBox") != 0 &&
                wcscmp(szClass, L"ListBox") != 0 &&
                wcscmp(szClass, L"Static") != 0) {
                
                // Only apply DWM/theme attributes here, NOT subclassing
                if (AllowDarkModeForWindow) AllowDarkModeForWindow(hwnd, TRUE);
                
                BOOL isTopLevel = !(dwStyle & WS_CHILD);
                if (wcscmp(szClass, L"TaskManagerWindow") == 0 || isTopLevel) {
                    if (real_SetWindowTheme) real_SetWindowTheme(hwnd, L"DarkMode", NULL);
                } else {
                    if (real_SetWindowTheme) real_SetWindowTheme(hwnd, L"DarkMode_Explorer", NULL);
                }
                
                if (isTopLevel && real_DwmSetWindowAttribute) {
                    BOOL bDark = TRUE;
                    real_DwmSetWindowAttribute(hwnd, 19, &bDark, sizeof(BOOL));
                    real_DwmSetWindowAttribute(hwnd, 20, &bDark, sizeof(BOOL));
                }
            }
        }
    }
    return hwnd;
}

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    DWORD pid;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) {
        WCHAR name[64] = {};
        if (GetClassNameW(hwnd, name, 64) && wcscmp(name, L"TaskManagerWindow") == 0) g_mainWindow = hwnd;
        RefreshDarkTitle(hwnd);
        RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
    return TRUE;
}

HRESULT WINAPI DwmSetWindowAttribute_Hook(HWND hwnd, DWORD dwAttribute, LPCVOID pvAttribute, DWORD cbAttribute) {
    if (!real_DwmSetWindowAttribute) {
        return DwmSetWindowAttribute(hwnd, dwAttribute, pvAttribute, cbAttribute);
    }
    
    if (dwAttribute == 19 || dwAttribute == 20) {
        BOOL bDark = TRUE;
        return real_DwmSetWindowAttribute(hwnd, dwAttribute, &bDark, sizeof(BOOL));
    }
    if (dwAttribute == 35 || dwAttribute == 36) {
        COLORREF col = (dwAttribute == 35) ? RGB(15, 15, 15) : RGB(255, 255, 255);
        return real_DwmSetWindowAttribute(hwnd, dwAttribute, &col, sizeof(COLORREF));
    }
    return real_DwmSetWindowAttribute(hwnd, dwAttribute, pvAttribute, cbAttribute);
}

HRESULT WINAPI SetWindowTheme_Hook(HWND hwnd, LPCWSTR pszSubAppName, LPCWSTR pszSubIdList) {
    if (!real_SetWindowTheme) {
        return SetWindowTheme(hwnd, pszSubAppName, pszSubIdList);
    }
    
    WCHAR szClass[64] = {0};
    GetClassNameW(hwnd, szClass, 64);
    if (wcscmp(szClass, L"TaskManagerWindow") == 0) {
        return real_SetWindowTheme(hwnd, L"DarkMode", NULL);
    }
    if (wcscmp(szClass, L"#32770") == 0 || wcscmp(szClass, L"Button") == 0 ||
        wcscmp(szClass, L"Edit") == 0 || wcscmp(szClass, L"ComboBox") == 0 ||
        wcscmp(szClass, L"Static") == 0) {
        return real_SetWindowTheme(hwnd, pszSubAppName, pszSubIdList);
    }
    return real_SetWindowTheme(hwnd, L"DarkMode_Explorer", NULL);
}

BOOL WINAPI GradientFill_Hook(HDC hdc, PTRIVERTEX pVertex, ULONG nVertex, PVOID pMesh, ULONG nMesh, ULONG ulMode) {
    if (PreserveBitmapColors(hdc)) return real_GradientFill(hdc, pVertex, nVertex, pMesh, nMesh, ulMode);
    if (!real_GradientFill) {
        return GradientFill(hdc, pVertex, nVertex, pMesh, nMesh, ulMode);
    }
    
    if (!pVertex || !nVertex) return real_GradientFill(hdc, pVertex, nVertex, pMesh, nMesh, ulMode);
    TRIVERTEX stackVertices[32];
    std::vector<TRIVERTEX> heapVertices;
    TRIVERTEX *vertices = stackVertices;
    if (nVertex > 32) {
        heapVertices.resize(nVertex);
        vertices = heapVertices.data();
    }
    memcpy(vertices, pVertex, static_cast<size_t>(nVertex) * sizeof(TRIVERTEX));
    for (ULONG i = 0; i < nVertex; ++i) {
        COLORREF color = RGB(vertices[i].Red >> 8, vertices[i].Green >> 8, vertices[i].Blue >> 8);
        COLORREF target = ConvertTaskMgrColor(color, hdc);
        vertices[i].Red = GetRValue(target) * 256;
        vertices[i].Green = GetGValue(target) * 256;
        vertices[i].Blue = GetBValue(target) * 256;
    }
    return real_GradientFill(hdc, vertices, nVertex, pMesh, nMesh, ulMode);
}

int WINAPI FillRect_Hook(HDC hdc, const RECT *lprc, HBRUSH hbr) {
    if (PreserveBitmapColors(hdc)) return real_FillRect(hdc, lprc, hbr);
    if (!real_FillRect) {
        return FillRect(hdc, lprc, hbr);
    }
    
    HWND hwnd = GetWindowFromDCExtended(hdc);
    if (hwnd) {
        WCHAR szClass[64] = {0};
        GetClassNameW(hwnd, szClass, 64);
        
        // TARGET: The tab bar control
        if (wcscmp(szClass, L"SysTabControl32") == 0) {
            int result = FillSolidRect(hdc, lprc, RGB(0, 0, 0));
            if (result) return result;
        }
    }
    LOGBRUSH info = {};
    COLORREF color = CLR_INVALID;
    ULONG_PTR value = reinterpret_cast<ULONG_PTR>(hbr);
    if (value > 0 && value <= COLOR_MENUBAR + 1) {
        color = real_GetSysColor(static_cast<int>(value - 1));
    } else if (hbr == real_GetStockObject(DC_BRUSH)) {
        color = GetDCBrushColor(hdc);
    } else if (hbr && GetObjectW(hbr, sizeof(info), &info) == sizeof(info) && info.lbStyle == BS_SOLID) {
        color = info.lbColor;
    }
    if (color != CLR_INVALID) {
        COLORREF target = ConvertTaskMgrColor(color, hdc);
        if (target != color) return FillSolidRect(hdc, lprc, target);
    }
    return real_FillRect(hdc, lprc, hbr);
}

COLORREF EnsureReadableText(HDC hdc) {
    if (PreserveBitmapColors(hdc) || !real_SetTextColor) return CLR_INVALID;
    COLORREF color = GetTextColor(hdc);
    if (color == CLR_INVALID) return CLR_INVALID;
    BYTE r = GetRValue(color);
    BYTE g = GetGValue(color);
    BYTE b = GetBValue(color);
    bool darkText = r < 150 && g < 150 && b < 150;
    bool blueText = r < 100 && g < 160 && b > 150 && b > g;
    if (!darkText && !blueText) return CLR_INVALID;
    HWND hwnd = GetWindowFromDCExtended(hdc);
    WCHAR name[64] = {};
    if (hwnd) {
        GetClassNameW(hwnd, name, 64);
        if (wcscmp(name, L"NativeHWNDHost") == 0) return CLR_INVALID;
        if (_wcsicmp(name, TOOLTIPS_CLASSW) == 0) {
            // Never light text on a tip whose box stayed light for some reason.
            RECT box;
            if (GetClipBox(hdc, &box) > NULLREGION) {
                COLORREF pixel = GetPixel(hdc, box.left + 3, box.top + 3);
                if (pixel != CLR_INVALID && IsNearWhite(pixel)) return CLR_INVALID;
            }
        }
    }
    if (!darkText && wcscmp(name, L"SysListView32") != 0 && wcscmp(name, L"DirectUIHWND") != 0) {
        return CLR_INVALID;
    }
    COLORREF target = hwnd && !IsWindowEnabled(hwnd) ? RGB(160, 160, 160) : RGB(240, 240, 240);
    return real_SetTextColor(hdc, target);
}

int WINAPI DrawTextW_Hook(HDC hdc, LPCWSTR text, int count, LPRECT rect, UINT format) {
    COLORREF previous = (format & DT_CALCRECT) ? CLR_INVALID : EnsureReadableText(hdc);
    int result = real_DrawTextW(hdc, text, count, rect, format);
    if (previous != CLR_INVALID) real_SetTextColor(hdc, previous);
    return result;
}

int WINAPI DrawTextExW_Hook(HDC hdc, LPWSTR text, int count, LPRECT rect,
                           UINT format, LPDRAWTEXTPARAMS params) {
    COLORREF previous = (format & DT_CALCRECT) ? CLR_INVALID : EnsureReadableText(hdc);
    int result = real_DrawTextExW(hdc, text, count, rect, format, params);
    if (previous != CLR_INVALID) real_SetTextColor(hdc, previous);
    return result;
}

BOOL WINAPI ExtTextOutW_Hook(HDC hdc, int x, int y, UINT fuOptions, const RECT *lprect, LPCWSTR lpString, UINT cchString, CONST INT *lpDx) {
    if (PreserveBitmapColors(hdc)) return real_ExtTextOutW(hdc, x, y, fuOptions, lprect, lpString, cchString, lpDx);
    if (!real_ExtTextOutW) {
        return ExtTextOutW(hdc, x, y, fuOptions, lprect, lpString, cchString, lpDx);
    }
    
    COLORREF oldText = CLR_INVALID;
    if (lpString && cchString) oldText = EnsureReadableText(hdc);
    COLORREF oldBackground = CLR_INVALID;

    if (fuOptions & ETO_OPAQUE && lprect) {
        COLORREF bkColor = GetBkColor(hdc);
        COLORREF newBkColor = ConvertTaskMgrColor(bkColor, hdc);
        if (newBkColor != bkColor && real_SetBkColor) {
            oldBackground = real_SetBkColor(hdc, newBkColor);
        }
    }
    BOOL result = real_ExtTextOutW(hdc, x, y, fuOptions, lprect, lpString, cchString, lpDx);
    if (oldBackground != CLR_INVALID) real_SetBkColor(hdc, oldBackground);
    if (oldText != CLR_INVALID) real_SetTextColor(hdc, oldText);
    return result;
}

int WINAPI FillRgn_Hook(HDC hdc, HRGN hrgn, HBRUSH hbr) {
    if (PreserveBitmapColors(hdc)) return real_FillRgn(hdc, hrgn, hbr);
    if (!real_FillRgn) {
        return FillRgn(hdc, hrgn, hbr);
    }
    
    if (hbr && real_CreateSolidBrush) {
        LOGBRUSH lb;
        if (GetObject(hbr, sizeof(LOGBRUSH), &lb)) {
            COLORREF newColor = ConvertTaskMgrColor(lb.lbColor, hdc);
            if (newColor != lb.lbColor) {
                HBRUSH hNewBrush = real_CreateSolidBrush(newColor);
                if (hNewBrush) {
                    int result = real_FillRgn(hdc, hrgn, hNewBrush);
                    DeleteObject(hNewBrush);
                    return result;
                }
            }
        }
    }
    return real_FillRgn(hdc, hrgn, hbr);
}

int WINAPI FrameRgn_Hook(HDC hdc, HRGN hrgn, HBRUSH hbr, int w, int h) {
    if (PreserveBitmapColors(hdc)) return real_FrameRgn(hdc, hrgn, hbr, w, h);
    if (!real_FrameRgn) {
        return FrameRgn(hdc, hrgn, hbr, w, h);
    }
    
    if (hbr && real_CreateSolidBrush) {
        LOGBRUSH lb;
        if (GetObject(hbr, sizeof(LOGBRUSH), &lb)) {
            BYTE r = GetRValue(lb.lbColor);
            BYTE g = GetGValue(lb.lbColor);
            BYTE b = GetBValue(lb.lbColor);
            if (r > 200 && g > 200 && b > 200) {
                HBRUSH hDarkBrush = real_CreateSolidBrush(RGB(45, 45, 45));
                if (hDarkBrush) {
                    int result = real_FrameRgn(hdc, hrgn, hDarkBrush, w, h);
                    DeleteObject(hDarkBrush);
                    return result;
                }
            }
        }
    }
    return real_FrameRgn(hdc, hrgn, hbr, w, h);
}

struct DarkMenuData {
    HMENU menu;
    HDC dc;
    DWORD flags;
};

struct DarkMenuItemData {
    DRAWITEMSTRUCT draw;
    DarkMenuData menu;
    int position;
    DWORD itemMetrics[8];
    DWORD popupMetrics[5];
};

using DefWindowProcW_t = LRESULT (WINAPI *)(HWND, UINT, WPARAM, LPARAM);
DefWindowProcW_t real_DefWindowProcW;

LRESULT WINAPI DefWindowProcW_Hook(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCACTIVATE || message == WM_THEMECHANGED || message == WM_SHOWWINDOW) {
        RefreshDarkTitle(hwnd);
    }
    if (message == WM_ERASEBKGND && wParam) {
        // Windows fills the class brush itself here, out of reach of the drawing hooks.
        ULONG_PTR brush = GetClassLongPtrW(hwnd, GCLP_HBRBACKGROUND);
        COLORREF color = CLR_INVALID;
        LOGBRUSH info = {};
        if (brush > 0 && brush <= COLOR_MENUBAR + 1) {
            color = real_GetSysColor(static_cast<int>(brush - 1));
        } else if (brush && GetObjectW(reinterpret_cast<HGDIOBJ>(brush), sizeof(info), &info) == sizeof(info) &&
                   info.lbStyle == BS_SOLID) {
            color = info.lbColor;
        }
        WCHAR root[64] = {};
        RECT client;
        if (color != CLR_INVALID && IsNearWhite(color) && GetClientRect(hwnd, &client) &&
            GetClassNameW(GetAncestor(hwnd, GA_ROOT), root, 64) && wcscmp(root, L"TaskManagerWindow") == 0) {
            HDC dc = reinterpret_cast<HDC>(wParam);
            if (FillSolidRect(dc, &client, GetTargetBgColor(dc))) return 1;
        }
    }
    if ((message == 0x0091 || message == 0x0092) && lParam) {
        WCHAR name[64] = {};
        GetClassNameW(hwnd, name, 64);
        if (wcscmp(name, L"TaskManagerWindow") == 0) {
            if (message == 0x0091) {
                const DarkMenuData *menu = reinterpret_cast<const DarkMenuData *>(lParam);
                MENUBARINFO info = {};
                info.cbSize = sizeof(info);
                RECT windowRect;
                if (menu->dc && GetMenuBarInfo(hwnd, OBJID_MENU, 0, &info) &&
                    GetWindowRect(hwnd, &windowRect)) {
                    OffsetRect(&info.rcBar, -windowRect.left, -windowRect.top);
                    if (FillSolidRect(menu->dc, &info.rcBar, RGB(15, 15, 15))) return 0;
                }
            } else {
                const DarkMenuItemData *item = reinterpret_cast<const DarkMenuItemData *>(lParam);
                MENUITEMINFOW info = {};
                info.cbSize = sizeof(info);
                info.fMask = MIIM_STRING | MIIM_FTYPE;
                if (item->menu.dc && GetMenuItemInfoW(item->menu.menu, item->position, TRUE, &info) &&
                    !(info.fType & (MFT_OWNERDRAW | MFT_BITMAP | MFT_SEPARATOR))) {
                    std::vector<WCHAR> text(info.cch + 1);
                    info.dwTypeData = text.data();
                    info.cch = static_cast<UINT>(text.size());
                    if (GetMenuItemInfoW(item->menu.menu, item->position, TRUE, &info)) {
                        HDC dc = item->menu.dc;
                        int saved = SaveDC(dc);
                        if (saved) {
                            bool hot = (item->draw.itemState & (ODS_HOTLIGHT | ODS_SELECTED)) != 0;
                            bool disabled = (item->draw.itemState & (ODS_DISABLED | ODS_GRAYED)) != 0;
                            if (FillSolidRect(dc, &item->draw.rcItem,
                                              hot ? RGB(50, 50, 50) : RGB(15, 15, 15))) {
                                if (real_SetTextColor) real_SetTextColor(dc, disabled ? RGB(160, 160, 160) : RGB(240, 240, 240));
                                SetBkMode(dc, TRANSPARENT);
                                UINT format = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
                                if (item->draw.itemState & ODS_NOACCEL) format |= DT_HIDEPREFIX;
                                RECT rect = item->draw.rcItem;
                                real_DrawTextW(dc, text.data(), static_cast<int>(info.cch), &rect, format);
                                RestoreDC(dc, saved);
                                return 0;
                            }
                            RestoreDC(dc, saved);
                        }
                    }
                }
            }
        }
    }
    return real_DefWindowProcW(hwnd, message, wParam, lParam);
}

decltype(&DefDlgProcW) real_DefDlgProcW;
LRESULT WINAPI DefDlgProcW_Hook(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    LRESULT result = real_DefDlgProcW(hwnd, message, wParam, lParam);
    if (message == WM_INITDIALOG || message == WM_THEMECHANGED) RefreshDarkTitle(hwnd);
    if (message == WM_CTLCOLORSTATIC || message == WM_CTLCOLORBTN ||
        message == WM_CTLCOLOREDIT || message == WM_CTLCOLORLISTBOX || message == WM_CTLCOLORDLG) {
        HDC dc = reinterpret_cast<HDC>(wParam);
        HBRUSH brush = reinterpret_cast<HBRUSH>(real_GetStockObject(DC_BRUSH));
        if (dc && brush) {
            HWND control = reinterpret_cast<HWND>(lParam);
            bool disabled = control && !IsWindowEnabled(control);
            real_SetTextColor(dc, disabled ? RGB(160, 160, 160) : RGB(240, 240, 240));
            real_SetBkColor(dc, RGB(15, 15, 15));
            real_SetDCBrushColor(dc, RGB(15, 15, 15));
            if (message == WM_CTLCOLORSTATIC || message == WM_CTLCOLORBTN) SetBkMode(dc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(brush);
        }
    }
    return result;
}

decltype(&ShowWindow) real_ShowWindow;
BOOL WINAPI ShowWindow_Hook(HWND hwnd, int command) {
    RefreshDarkTitle(hwnd);
    return real_ShowWindow(hwnd, command);
}

decltype(&DrawIcon) real_DrawIcon;
BOOL WINAPI DrawIcon_Hook(HDC dc, int x, int y, HICON icon) {
    IconDrawingScope scope;
    return real_DrawIcon(dc, x, y, icon);
}

decltype(&DrawIconEx) real_DrawIconEx;
BOOL WINAPI DrawIconEx_Hook(HDC dc, int x, int y, HICON icon, int width, int height, UINT step, HBRUSH brush, UINT flags) {
    IconDrawingScope scope;
    return real_DrawIconEx(dc, x, y, icon, width, height, step, brush, flags);
}

decltype(&ImageList_Draw) real_ImageList_Draw;
BOOL WINAPI ImageList_Draw_Hook(HIMAGELIST list, int index, HDC dc, int x, int y, UINT flags) {
    IconDrawingScope scope;
    return real_ImageList_Draw(list, index, dc, x, y, flags);
}

decltype(&ImageList_DrawEx) real_ImageList_DrawEx;
BOOL WINAPI ImageList_DrawEx_Hook(HIMAGELIST list, int index, HDC dc, int x, int y, int width, int height, COLORREF background, COLORREF foreground, UINT flags) {
    IconDrawingScope scope;
    return real_ImageList_DrawEx(list, index, dc, x, y, width, height, background, foreground, flags);
}

decltype(&ImageList_DrawIndirect) real_ImageList_DrawIndirect;
BOOL WINAPI ImageList_DrawIndirect_Hook(IMAGELISTDRAWPARAMS *params) {
    IconDrawingScope scope;
    return real_ImageList_DrawIndirect(params);
}

using GdipGetBrushType_t = int (WINAPI *)(void *, int *);
using GdipGetSolidFillColor_t = int (WINAPI *)(void *, DWORD *);
using GdipCreateSolidFill_t = int (WINAPI *)(DWORD, void **);
using GdipDeleteBrush_t = int (WINAPI *)(void *);
using GdipFillRectangle_t = int (WINAPI *)(void *, void *, float, float, float, float);
using GdipFillRectangleI_t = int (WINAPI *)(void *, void *, int, int, int, int);
using GdipGraphicsClear_t = int (WINAPI *)(void *, DWORD);
struct GdipRectF { float x, y, width, height; };
using GdipGetVisibleClipBounds_t = int (WINAPI *)(void *, GdipRectF *);
GdipGetBrushType_t g_GetBrushType;
GdipGetSolidFillColor_t g_GetSolidFillColor;
GdipCreateSolidFill_t g_CreateSolidFill;
GdipDeleteBrush_t g_DeleteGdipBrush;
GdipGetVisibleClipBounds_t g_GetVisibleClipBounds;
GdipFillRectangle_t real_GdipFillRectangle;
GdipFillRectangleI_t real_GdipFillRectangleI;
GdipGraphicsClear_t real_GdipGraphicsClear;

bool IsOpaqueWhiteArgb(DWORD color) {
    return (color >> 24) == 255 && IsNearWhite(RGB((color >> 16) & 255,
                                                 (color >> 8) & 255, color & 255));
}

class DarkGdipFill {
    void *replacement = nullptr;
public:
    DarkGdipFill(void *brush, float width, float height) {
        if (g_iconDrawingDepth || !brush || !IsBackgroundRectangle(width, height)) return;
        int type = -1;
        DWORD color = 0;
        if (g_GetBrushType(brush, &type) != 0 || type != 0 ||
            g_GetSolidFillColor(brush, &color) != 0 || !IsOpaqueWhiteArgb(color)) return;
        if (g_CreateSolidFill(0xFF0F0F0F, &replacement) != 0) replacement = nullptr;
    }
    ~DarkGdipFill() { if (replacement) g_DeleteGdipBrush(replacement); }
    void *Get(void *original) const { return replacement ? replacement : original; }
    DarkGdipFill(const DarkGdipFill &) = delete;
    DarkGdipFill &operator=(const DarkGdipFill &) = delete;
};

int WINAPI GdipFillRectangle_Hook(void *graphics, void *brush, float x, float y, float width, float height) {
    DarkGdipFill fill(brush, width, height);
    return real_GdipFillRectangle(graphics, fill.Get(brush), x, y, width, height);
}

int WINAPI GdipFillRectangleI_Hook(void *graphics, void *brush, int x, int y, int width, int height) {
    DarkGdipFill fill(brush, static_cast<float>(width), static_cast<float>(height));
    return real_GdipFillRectangleI(graphics, fill.Get(brush), x, y, width, height);
}

int WINAPI GdipGraphicsClear_Hook(void *graphics, DWORD color) {
    if (!g_iconDrawingDepth && IsOpaqueWhiteArgb(color)) {
        GdipRectF bounds = {};
        if (g_GetVisibleClipBounds(graphics, &bounds) == 0 && IsBackgroundRectangle(bounds.width, bounds.height)) {
            color = 0xFF0F0F0F;
        }
    }
    return real_GdipGraphicsClear(graphics, color);
}

// --- DirectUI -------------------------------------------------------------------------------
// Task Manager asks the theme for the highlight and the chevron of a row, but with the dark
// theme applied those requests draw nothing. Draw them here, from the elements themselves.
using DuiPaint_t = void (*)(void *, HDC, const RECT *, const RECT *, RECT *, RECT *);
using DuiPaintBackground_t = void (*)(void *, HDC, void *, const RECT *, const RECT *, const RECT *, const RECT *);
using DuiFill_t = void (*)(void *, HDC, unsigned long, int, int, int, int, bool);
DuiPaint_t real_DuiPaint;
DuiPaintBackground_t real_DuiPaintBackground;
DuiFill_t real_DuiFill;

struct {
    ATOM (*GetID)(void *);
    void *(*GetParent)(void *);
    void *(*FindDescendent)(void *, ATOM);
    LPCWSTR (*GetClass)(void *, void **);
    const SIZE *(*GetExtent)(void *, void **);
    const POINT *(*GetLocation)(void *, void **);
    void (*Release)(void *);
    bool (*GetSelected)(void *);
    bool (*GetMouseWithin)(void *);
    bool (*GetMouseFocused)(void *);
    bool (*GetEnabled)(void *);
    const BYTE *(*GetFill)(void *);
    bool ready;
} g_dui;

bool DuiHasClass(void *element, LPCWSTR expected) {
    void *value = nullptr;
    LPCWSTR name = g_dui.GetClass(element, &value);
    bool same = name && wcscmp(name, expected) == 0;
    if (value) g_dui.Release(value);
    return same;
}

SIZE DuiExtent(void *element) {
    void *value = nullptr;
    const SIZE *size = g_dui.GetExtent(element, &value);
    SIZE result = size ? *size : SIZE{};
    if (value) g_dui.Release(value);
    return result;
}

LONG DuiTop(void *element) {
    void *value = nullptr;
    const POINT *point = g_dui.GetLocation(element, &value);
    LONG result = point ? point->y : 0;
    if (value) g_dui.Release(value);
    return result;
}

// The row that belongs to this very element. An expanded group also contains the rows of its
// child processes, which must not be mistaken for its own.
void *DuiOwnRow(void *element) {
    ATOM id = FindAtomW(L"TmViewRow");
    void *row = id ? g_dui.FindDescendent(element, id) : nullptr;
    return row && row != element && g_dui.GetParent(row) == element ? row : nullptr;
}

void DuiPaintHighlight(void *element, HDC dc, const RECT *bounds, const RECT *clip) {
    RECT area = *bounds;
    bool hot;
    if (void *row = DuiOwnRow(element)) {
        area.top += DuiTop(row);
        area.bottom = (std::min)(area.bottom, area.top + DuiExtent(row).cy);
        hot = g_dui.GetMouseWithin(row) || g_dui.GetMouseFocused(element);
    } else if (DuiHasClass(element, L"dashSidebarActionButton")) {
        hot = g_dui.GetMouseWithin(element);
    } else {
        return;
    }
    bool selected = g_dui.GetSelected(element);
    if (!hot && !selected) return;
    if (clip && !IntersectRect(&area, &area, clip)) return;
    if (area.bottom <= area.top || area.right <= area.left) return;
    int state = hot ? (selected ? TREIS_HOTSELECTED : TREIS_HOT) : TREIS_SELECTED;
    DrawDarkTreeItem(dc, state, &area);
    static std::atomic<int> logged{0};
    if (logged < 6 && logged++ < 6) Wh_Log(L"Highlight: state %d, %dx%d", state, (int)(area.right - area.left), (int)(area.bottom - area.top));
}

void DuiPaintChevron(void *element, HDC dc, const RECT *bounds, const RECT *clip, const DuiPaintState &paint) {
    static std::atomic<int> themed{0}, plain{0}, logged{0};
    // Walk up to the element that owns the row, to see whether the group is open.
    void *owner = nullptr, *row = nullptr;
    void *current = g_dui.GetParent(element);
    for (int depth = 0; current && depth < 5; ++depth) {
        row = DuiOwnRow(current);
        if (row) { owner = current; break; }
        void *parent = g_dui.GetParent(current);
        if (parent == current) break;
        current = parent;
    }
    int ownerHeight = owner ? DuiExtent(owner).cy : 0;
    int rowHeight = row ? DuiExtent(row).cy : 0;
    bool known = paint.glyphState || paint.background;
    if (logged < 12 && logged++ < 12) {
        Wh_Log(L"Chevron: glyph state %d, background %d, enabled %d, %dx%d, row %d of %d", paint.glyphState,
               paint.background, g_dui.GetEnabled(element), (int)(bounds->right - bounds->left),
               (int)(bounds->bottom - bounds->top), rowHeight, ownerHeight);
    }
    if (known) ++themed; else ++plain;
    if (!g_drawChevrons.load(std::memory_order_relaxed)) return;
    if (!known) {
        // A row without children normally has no image background. Only if no row at all has
        // one is that no longer a usable sign; then go by the kind of row.
        if (themed || plain < 8 || !owner || !g_dui.GetEnabled(element) ||
            !DuiHasClass(owner, L"TmParentViewItemSelectorClass")) return;
    }
    int state = paint.glyphState;
    if (!state) state = rowHeight > 0 && ownerHeight * 2 > rowHeight * 3 ? GLPS_OPENED : GLPS_CLOSED;
    ThemeClipScope scope(dc, clip);
    if (!scope.Ready(clip)) return;
    if (DrawExpansionChevron(dc, bounds, state)) RememberChevron(dc, bounds, state);
}

void DuiPaint_Hook(void *element, HDC dc, const RECT *bounds, const RECT *clip, RECT *skipBorder, RECT *skipContent) {
    ATOM id = g_dui.GetID(element);
    DuiPaintState paint;
    paint.element = element;
    paint.chevron = id && id == FindAtomW(L"ViewExpandoButtonImage");
    DuiPaintState *previous = t_duiPaint;
    t_duiPaint = &paint;
    real_DuiPaint(element, dc, bounds, clip, skipBorder, skipContent);
    t_duiPaint = previous;
    if (!dc || !bounds) return;
    if (paint.chevron) DuiPaintChevron(element, dc, bounds, clip, paint);
    else DuiPaintHighlight(element, dc, bounds, clip);  // Its children are painted afterwards.
}

// A see-through heat map color of a hovered or selected row, as a grey that keeps its strength.
bool IsHeatColor(COLORREF color, int minimum) {
    int r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
    return r >= minimum && r >= g && g > b && r - b >= 8 && g * 100 >= r * 70;
}

void DuiFill_Hook(void *element, HDC dc, unsigned long color, int left, int top, int right, int bottom, bool alpha) {
    COLORREF rgb = color & 0xFFFFFF;
    if (alpha && (color >> 24) != 0 && (color >> 24) != 255 && IsHeatColor(rgb, 200)) {
        int grey = (std::min)(130, GetRValue(ConvertTaskMgrColor(rgb, dc)) + 35);
        color = (color & 0xFF000000) | RGB(grey, grey, grey);
    }
    real_DuiFill(element, dc, color, left, top, right, bottom, alpha);
}

void DuiPaintBackground_Hook(void *element, HDC dc, void *value, const RECT *bounds,
                             const RECT *clip, const RECT *exclude, const RECT *target) {
    real_DuiPaintBackground(element, dc, value, bounds, clip, exclude, target);
    if (!dc || !bounds || g_iconDrawingDepth) return;
    if (t_duiPaint && t_duiPaint->element == element) {
        // Value type 9 is a fill; its first byte is 0 for a plain color and set for a theme part.
        if (t_duiPaint->chevron && value && g_dui.GetFill &&
            (static_cast<int>(*static_cast<const DWORD *>(value) << 26) >> 26) == 9) {
            const BYTE *fill = g_dui.GetFill(value);
            t_duiPaint->background = fill && *fill != 0;
        }
    } else if (g_dui.ready) {
        DuiPaintHighlight(element, dc, bounds, clip);
    }
    // Sample a visible spot: the middle can be outside the part being repainted.
    RECT visible;
    if (GetClipBox(dc, &visible) <= NULLREGION || !IntersectRect(&visible, &visible, bounds) ||
        (clip && !IntersectRect(&visible, &visible, clip))) return;
    LONG width = bounds->right - bounds->left;
    LONG height = bounds->bottom - bounds->top;
    // The bar between the Performance sidebar and the charts: a long piece and two short ends.
    if (width >= 5 && width <= 24 && height >= 24 && height >= width * 2) {
        DarkenLightArea(dc, &visible, RGB(30, 30, 30));
        return;
    }
    // Heat map cells that were blended some other way than through Element::_Fill.
    if (g_dui.ready && width >= 24 && height >= 12) {
        void *parent = g_dui.GetParent(element);
        ATOM id = FindAtomW(L"TmViewRow");
        if (parent && id && g_dui.GetID(parent) == id) {
            COLORREF pixel = GetPixel(dc, (visible.left + visible.right) / 2, (visible.top + visible.bottom) / 2);
            if (pixel != CLR_INVALID && IsHeatColor(pixel, 45)) {
                int grey = 52 + (std::min)(24, (GetRValue(pixel) - GetBValue(pixel)) / 3);
                FillSolidRect(dc, &visible, RGB(grey, grey, grey));
            }
        }
    }
}

template <class T>
bool DuiExport(HMODULE module, const char *name, T &function) {
    function = reinterpret_cast<T>(reinterpret_cast<void *>(GetProcAddress(module, name)));
    if (!function) Wh_Log(L"dui70 export not found: %S", name);
    return function != nullptr;
}

void InitDirectUIHooks() {
    HMODULE module = GetModuleHandleW(L"dui70.dll");
    if (!module) module = LoadLibraryExW(L"dui70.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return;
    bool ready = DuiExport(module, "?GetID@Element@DirectUI@@QEAAGXZ", g_dui.GetID);
    ready &= DuiExport(module, "?GetParent@Element@DirectUI@@QEAAPEAV12@XZ", g_dui.GetParent);
    ready &= DuiExport(module, "?FindDescendent@Element@DirectUI@@QEAAPEAV12@G@Z", g_dui.FindDescendent);
    ready &= DuiExport(module, "?GetClass@Element@DirectUI@@QEAAPEBGPEAPEAVValue@2@@Z", g_dui.GetClass);
    ready &= DuiExport(module, "?GetExtent@Element@DirectUI@@QEAAPEBUtagSIZE@@PEAPEAVValue@2@@Z", g_dui.GetExtent);
    ready &= DuiExport(module, "?GetLocation@Element@DirectUI@@QEAAPEBUtagPOINT@@PEAPEAVValue@2@@Z", g_dui.GetLocation);
    ready &= DuiExport(module, "?Release@Value@DirectUI@@QEAAXXZ", g_dui.Release);
    ready &= DuiExport(module, "?GetSelected@Element@DirectUI@@QEAA_NXZ", g_dui.GetSelected);
    ready &= DuiExport(module, "?GetMouseWithin@Element@DirectUI@@QEAA_NXZ", g_dui.GetMouseWithin);
    ready &= DuiExport(module, "?GetMouseFocused@Element@DirectUI@@QEAA_NXZ", g_dui.GetMouseFocused);
    ready &= DuiExport(module, "?GetEnabled@Element@DirectUI@@QEAA_NXZ", g_dui.GetEnabled);
    DuiExport(module, "?GetFill@Value@DirectUI@@QEAAPEBUFill@2@XZ", g_dui.GetFill);
    g_dui.ready = ready;

    void *paint, *background, *fill;
    if (DuiExport(module, "?PaintBackground@Element@DirectUI@@QEAAXPEAUHDC__@@PEAVValue@2@AEBUtagRECT@@222@Z", background))
        Wh_SetFunctionHook(background, reinterpret_cast<void *>(DuiPaintBackground_Hook), reinterpret_cast<void **>(&real_DuiPaintBackground));
    if (DuiExport(module, "?_Fill@Element@DirectUI@@IEAAXPEAUHDC__@@KHHHH_N@Z", fill))
        Wh_SetFunctionHook(fill, reinterpret_cast<void *>(DuiFill_Hook), reinterpret_cast<void **>(&real_DuiFill));
    if (ready && DuiExport(module, "?Paint@Element@DirectUI@@UEAAXPEAUHDC__@@PEBUtagRECT@@1PEAU4@2@Z", paint))
        Wh_SetFunctionHook(paint, reinterpret_cast<void *>(DuiPaint_Hook), reinterpret_cast<void **>(&real_DuiPaint));
    Wh_Log(L"DirectUI drawing: %s", ready ? L"ready" : L"incomplete");
}

void InitGdipHooks() {
    HMODULE module = GetModuleHandleW(L"gdiplus.dll");
    if (!module) module = LoadLibraryW(L"gdiplus.dll");
    if (!module) return;
    g_GetBrushType = reinterpret_cast<GdipGetBrushType_t>(GetProcAddress(module, "GdipGetBrushType"));
    g_GetSolidFillColor = reinterpret_cast<GdipGetSolidFillColor_t>(GetProcAddress(module, "GdipGetSolidFillColor"));
    g_CreateSolidFill = reinterpret_cast<GdipCreateSolidFill_t>(GetProcAddress(module, "GdipCreateSolidFill"));
    g_DeleteGdipBrush = reinterpret_cast<GdipDeleteBrush_t>(GetProcAddress(module, "GdipDeleteBrush"));
    g_GetVisibleClipBounds = reinterpret_cast<GdipGetVisibleClipBounds_t>(GetProcAddress(module, "GdipGetVisibleClipBounds"));
    if (!g_GetBrushType || !g_GetSolidFillColor || !g_CreateSolidFill || !g_DeleteGdipBrush) return;
    FARPROC fill = GetProcAddress(module, "GdipFillRectangle");
    FARPROC fillI = GetProcAddress(module, "GdipFillRectangleI");
    FARPROC clear = GetProcAddress(module, "GdipGraphicsClear");
    if (fill) Wh_SetFunctionHook(reinterpret_cast<void *>(fill), reinterpret_cast<void *>(GdipFillRectangle_Hook), reinterpret_cast<void **>(&real_GdipFillRectangle));
    if (fillI) Wh_SetFunctionHook(reinterpret_cast<void *>(fillI), reinterpret_cast<void *>(GdipFillRectangleI_Hook), reinterpret_cast<void **>(&real_GdipFillRectangleI));
    if (clear && g_GetVisibleClipBounds) Wh_SetFunctionHook(reinterpret_cast<void *>(clear), reinterpret_cast<void *>(GdipGraphicsClear_Hook), reinterpret_cast<void **>(&real_GdipGraphicsClear));
}

void InitDarkMode() {
    HMODULE hUxTheme = GetModuleHandleW(L"uxtheme.dll");
    if (hUxTheme) {
        SetPreferredAppMode = (pfnSetPreferredAppMode)GetProcAddress(hUxTheme, MAKEINTRESOURCEA(135));
        if (SetPreferredAppMode) SetPreferredAppMode(ForceDark);

        AllowDarkModeForWindow = (pfnAllowDarkModeForWindow)GetProcAddress(hUxTheme, MAKEINTRESOURCEA(133));
        
        FlushMenuThemes = (pfnFlushMenuThemes)GetProcAddress(hUxTheme, MAKEINTRESOURCEA(136));
        if (FlushMenuThemes) FlushMenuThemes();

        g_GetThemeClass = (GetThemeClass_t)GetProcAddress(hUxTheme, MAKEINTRESOURCEA(74));
    }
}

// --- Freeze report ---------------------------------------------------------------------------
// A small thread checks every two seconds that the window still answers. If it does not, the
// thread notes where every thread of Task Manager is waiting. While another thread is paused
// it only copies raw memory into fixed buffers, so the check itself cannot get stuck.
std::atomic<bool> g_hangReports{true};
HANDLE g_watchStop = NULL;
HANDLE g_watchThread = NULL;

struct ReportModule { BYTE *base; char name[48]; };
struct Report {
    HANDLE file;
    ReportModule modules[128];
    int moduleCount;
    ULONG_PTR stack[6144];
};
Report g_report;

void ReportLine(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (length <= 0) return;
    DWORD written;
    WriteFile(g_report.file, text, (std::min)(length, static_cast<int>(sizeof(text)) - 1), &written, NULL);
}

// Module base of a code address, or null when the address is not code of a loaded module.
BYTE *CodeModule(ULONG_PTR address, const char **name) {
    MEMORY_BASIC_INFORMATION info;
    if (address < 0x10000 || !VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof(info)) ||
        info.State != MEM_COMMIT || info.Type != MEM_IMAGE ||
        !(info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return nullptr;
    BYTE *base = static_cast<BYTE *>(info.AllocationBase);
    for (int i = 0; i < g_report.moduleCount; ++i) {
        if (g_report.modules[i].base == base) { *name = g_report.modules[i].name; return base; }
    }
    if (g_report.moduleCount >= 128) { *name = "?"; return base; }
    ReportModule &module = g_report.modules[g_report.moduleCount++];
    module.base = base;
    WCHAR path[MAX_PATH] = {};
    K32GetMappedFileNameW(GetCurrentProcess(), base, path, MAX_PATH);
    LPCWSTR file = wcsrchr(path, L'\\');
    snprintf(module.name, sizeof(module.name), "%ls", file ? file + 1 : L"?");
    *name = module.name;
    return base;
}

bool FollowsCall(ULONG_PTR address) {
    BYTE code[7] = {};
    SIZE_T read;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(address - 7), code, 7, &read)) return false;
    if (code[2] == 0xE8) return true;                               // call rel32
    for (int i : {5, 4, 1, 0}) if (code[i] == 0xFF && ((code[i + 1] >> 3) & 7) == 2) return true;  // call [mem] / reg
    return false;
}

void ReportAddress(ULONG_PTR address) {
    const char *module = "?";
    BYTE *base = CodeModule(address, &module);
    if (!base) return;
    DWORD rva = static_cast<DWORD>(address - reinterpret_cast<ULONG_PTR>(base));
    const char *best = "";
    DWORD bestRva = 0;
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    DWORD table = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
    if (table) {
        auto exports = reinterpret_cast<IMAGE_EXPORT_DIRECTORY *>(base + table);
        auto names = reinterpret_cast<DWORD *>(base + exports->AddressOfNames);
        auto ordinals = reinterpret_cast<WORD *>(base + exports->AddressOfNameOrdinals);
        auto functions = reinterpret_cast<DWORD *>(base + exports->AddressOfFunctions);
        for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
            DWORD start = functions[ordinals[i]];
            if (start <= rva && start > bestRva) { bestRva = start; best = reinterpret_cast<char *>(base + names[i]); }
        }
    }
    if (*best) ReportLine("    %s+0x%lX  (%.90s+0x%lX)\r\n", module, rva, best, rva - bestRva);
    else ReportLine("    %s+0x%lX\r\n", module, rva);
}

void ReportThread(DWORD id, bool window) {
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, id);
    if (!thread) return;
    CONTEXT context = {};
    context.ContextFlags = CONTEXT_CONTROL;
    SIZE_T bytes = 0;
    bool ok = false;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        MEMORY_BASIC_INFORMATION info;
        if (GetThreadContext(thread, &context) &&
            VirtualQuery(reinterpret_cast<void *>(context.Rsp), &info, sizeof(info))) {
            SIZE_T size = static_cast<BYTE *>(info.BaseAddress) + info.RegionSize - reinterpret_cast<BYTE *>(context.Rsp);
            ok = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(context.Rsp), g_report.stack,
                                   (std::min)(size, sizeof(g_report.stack)), &bytes) != FALSE;
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    if (!ok) return;
    ReportLine("  Thread %lu%s\r\n", id, window ? " (window)" : "");
    ReportAddress(context.Rip);
    int left = window ? 70 : 16;
    for (SIZE_T i = 0; i < bytes / sizeof(ULONG_PTR) && left > 0; ++i) {
        const char *name;
        if (CodeModule(g_report.stack[i], &name) && FollowsCall(g_report.stack[i])) {
            ReportAddress(g_report.stack[i]);
            --left;
        }
    }
}

void WriteHangReport(const char *reason, DWORD windowThread, ULONGLONG uptime) {
    WCHAR path[MAX_PATH + 64];
    DWORD length = GetTempPathW(MAX_PATH, path);
    if (!length || length >= MAX_PATH) return;
    SYSTEMTIME now;
    GetLocalTime(&now);
    swprintf(path + length, 64, L"TaskMgr-hang-%04u%02u%02u-%02u%02u%02u-%lu.txt", now.wYear, now.wMonth,
             now.wDay, now.wHour, now.wMinute, now.wSecond, GetCurrentProcessId());
    // CREATE_NEW: never write into something that already exists under this name.
    g_report.file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_report.file == INVALID_HANDLE_VALUE) return;
    g_report.moduleCount = 0;
    ReportLine("Task Manager dark mode 1.14.0\r\nReason: %s\r\nRunning for: %llu ms\r\n", reason, uptime);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry = {};
        entry.dwSize = sizeof(entry);
        int count = 0;
        for (BOOL more = Thread32First(snapshot, &entry); more && count < 64; more = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == GetCurrentThreadId()) continue;
            ReportThread(entry.th32ThreadID, entry.th32ThreadID == windowThread);
            ++count;
        }
        CloseHandle(snapshot);
    }
    CloseHandle(g_report.file);
    Wh_Log(L"Freeze report written: %s", path);
}

DWORD WINAPI WatchThread(void *) {
    ULONGLONG start = GetTickCount64(), closed = 0;
    DWORD windowThread = 0;
    int reports = 0;
    bool frozen = false;
    while (WaitForSingleObject(g_watchStop, 2000) == WAIT_TIMEOUT) {
        if (!g_hangReports || reports >= 3) continue;
        const char *reason = nullptr;
        HWND window = g_mainWindow;
        DWORD pid = 0;
        DWORD thread = window ? GetWindowThreadProcessId(window, &pid) : 0;
        if (!window) {
            if (GetTickCount64() - start > 6000) reason = "started, but no window appeared";
        } else if (!thread || pid != GetCurrentProcessId()) {
            if (!closed) closed = GetTickCount64();
            else if (GetTickCount64() - closed > 3500) reason = "window closed, but Task Manager is still running";
        } else {
            closed = 0;
            windowThread = thread;
            DWORD_PTR answer;
            SetLastError(ERROR_SUCCESS);
            if (!SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_NORMAL, 3000, &answer) &&
                GetLastError() == ERROR_TIMEOUT) reason = "window not responding";
        }
        if (reason && !frozen) {
            WriteHangReport(reason, windowThread, GetTickCount64() - start);
            ++reports;
        }
        frozen = reason != nullptr;
    }
    return 0;
}

void Wh_ModAfterInit() {
    g_watchStop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_watchStop) g_watchThread = CreateThread(NULL, 0, WatchThread, NULL, 0, NULL);
}

void Wh_ModBeforeUninit() {
    if (g_watchStop) SetEvent(g_watchStop);
    if (g_watchThread) {
        WaitForSingleObject(g_watchThread, INFINITE);  // At most one three-second check.
        CloseHandle(g_watchThread);
        g_watchThread = NULL;
    }
    if (g_watchStop) {
        CloseHandle(g_watchStop);
        g_watchStop = NULL;
    }
}

BOOL Wh_ModInit() {
    g_graphStyle.store(ReadGraphStyle(), std::memory_order_relaxed);
    g_drawChevrons.store(Wh_GetIntSetting(L"chevrons") != 0, std::memory_order_relaxed);
    g_hangReports = Wh_GetIntSetting(L"hangReports") != 0;
    InitDarkMode();

    Wh_SetFunctionHook((void*)GetSysColor, (void*)GetSysColor_Hook, (void**)&real_GetSysColor);
    Wh_SetFunctionHook((void*)GetSysColorBrush, (void*)GetSysColorBrush_Hook, (void**)&real_GetSysColorBrush);
    Wh_SetFunctionHook((void*)Rectangle, (void*)Rectangle_Hook, (void**)&real_Rectangle);
    Wh_SetFunctionHook((void*)PatBlt, (void*)PatBlt_Hook, (void**)&real_PatBlt);
    Wh_SetFunctionHook((void*)BitBlt, (void*)BitBlt_Hook, (void**)&real_BitBlt);
    Wh_SetFunctionHook((void*)StretchBlt, (void*)StretchBlt_Hook, (void**)&real_StretchBlt);
    Wh_SetFunctionHook((void*)CloseThemeData, (void*)CloseThemeData_Hook, (void**)&real_CloseThemeData);
    Wh_SetFunctionHook((void*)OpenThemeData, (void*)OpenThemeData_Hook, (void**)&real_OpenThemeData);
    Wh_SetFunctionHook((void*)DrawThemeBackground, (void*)DrawThemeBackground_Hook, (void**)&real_DrawThemeBackground);
    Wh_SetFunctionHook((void*)CreateWindowExW, (void*)CreateWindowExW_Hook, (void**)&real_CreateWindowExW);

    Wh_SetFunctionHook((void*)SetDCPenColor, (void*)SetDCPenColor_Hook, (void**)&real_SetDCPenColor);
    Wh_SetFunctionHook((void*)CreatePen, (void*)CreatePen_Hook, (void**)&real_CreatePen);
    Wh_SetFunctionHook((void*)CreatePenIndirect, (void*)CreatePenIndirect_Hook, (void**)&real_CreatePenIndirect);
    
    Wh_SetFunctionHook((void*)CreateCompatibleDC, (void*)CreateCompatibleDC_Hook, (void**)&real_CreateCompatibleDC);
    Wh_SetFunctionHook((void*)DeleteDC, (void*)DeleteDC_Hook, (void**)&real_DeleteDC);

    HMODULE hDwmApi = GetModuleHandleW(L"dwmapi.dll");
    if (!hDwmApi) hDwmApi = LoadLibraryW(L"dwmapi.dll");
    if (hDwmApi) {
        Wh_SetFunctionHook((void*)GetProcAddress(hDwmApi, "DwmSetWindowAttribute"), (void*)DwmSetWindowAttribute_Hook, (void**)&real_DwmSetWindowAttribute);
    }

    HMODULE hUxThemeInit = GetModuleHandleW(L"uxtheme.dll");
    if (!hUxThemeInit) hUxThemeInit = LoadLibraryW(L"uxtheme.dll");
    if (hUxThemeInit) {
        FARPROC openEx = GetProcAddress(hUxThemeInit, "OpenThemeDataEx");
        FARPROC openDpi = GetProcAddress(hUxThemeInit, "OpenThemeDataForDpi");
        FARPROC drawEx = GetProcAddress(hUxThemeInit, "DrawThemeBackgroundEx");
        if (openEx) Wh_SetFunctionHook((void*)openEx, (void*)OpenThemeDataEx_Hook, (void**)&real_OpenThemeDataEx);
        if (openDpi) Wh_SetFunctionHook((void*)openDpi, (void*)OpenThemeDataForDpi_Hook, (void**)&real_OpenThemeDataForDpi);
        if (drawEx) Wh_SetFunctionHook((void*)drawEx, (void*)DrawThemeBackgroundEx_Hook, (void**)&real_DrawThemeBackgroundEx);
        Wh_SetFunctionHook((void*)GetProcAddress(hUxThemeInit, "SetWindowTheme"), (void*)SetWindowTheme_Hook, (void**)&real_SetWindowTheme);
    }

    HMODULE hMsImg32 = GetModuleHandleW(L"msimg32.dll");
    if (!hMsImg32) hMsImg32 = LoadLibraryW(L"msimg32.dll");
    
    FARPROC pGradientFill = NULL;
    if (hMsImg32) pGradientFill = GetProcAddress(hMsImg32, "GradientFill");
    if (!pGradientFill) {
        HMODULE hGdi32 = GetModuleHandleW(L"gdi32.dll");
        if (hGdi32) pGradientFill = GetProcAddress(hGdi32, "GradientFill");
    }
    
    if (pGradientFill) {
        Wh_SetFunctionHook((void*)pGradientFill, (void*)GradientFill_Hook, (void**)&real_GradientFill);
    }

    Wh_SetFunctionHook((void*)DefDlgProcW, (void*)DefDlgProcW_Hook, (void**)&real_DefDlgProcW);
    Wh_SetFunctionHook((void*)ShowWindow, (void*)ShowWindow_Hook, (void**)&real_ShowWindow);
    Wh_SetFunctionHook((void*)DrawIcon, (void*)DrawIcon_Hook, (void**)&real_DrawIcon);
    Wh_SetFunctionHook((void*)DrawIconEx, (void*)DrawIconEx_Hook, (void**)&real_DrawIconEx);
    Wh_SetFunctionHook((void*)ImageList_Draw, (void*)ImageList_Draw_Hook, (void**)&real_ImageList_Draw);
    Wh_SetFunctionHook((void*)ImageList_DrawEx, (void*)ImageList_DrawEx_Hook, (void**)&real_ImageList_DrawEx);
    Wh_SetFunctionHook((void*)ImageList_DrawIndirect, (void*)ImageList_DrawIndirect_Hook, (void**)&real_ImageList_DrawIndirect);
    Wh_SetFunctionHook((void*)DefWindowProcW, (void*)DefWindowProcW_Hook, (void**)&real_DefWindowProcW);
    Wh_SetFunctionHook((void*)DrawTextW, (void*)DrawTextW_Hook, (void**)&real_DrawTextW);
    Wh_SetFunctionHook((void*)DrawTextExW, (void*)DrawTextExW_Hook, (void**)&real_DrawTextExW);
    Wh_SetFunctionHook((void*)FillRect, (void*)FillRect_Hook, (void**)&real_FillRect);
    Wh_SetFunctionHook((void*)ExtTextOutW, (void*)ExtTextOutW_Hook, (void**)&real_ExtTextOutW);
    Wh_SetFunctionHook((void*)FillRgn, (void*)FillRgn_Hook, (void**)&real_FillRgn);
    Wh_SetFunctionHook((void*)FrameRgn, (void*)FrameRgn_Hook, (void**)&real_FrameRgn);

    Wh_SetFunctionHook((void*)BeginPaint, (void*)BeginPaint_Hook, (void**)&real_BeginPaint);
    Wh_SetFunctionHook((void*)EndPaint, (void*)EndPaint_Hook, (void**)&real_EndPaint);

    InitGdipHooks();
    InitDirectUIHooks();
    EnumWindows(EnumWindowsProc, 0);
    return TRUE;
}

void Wh_ModSettingsChanged() {
    g_hangReports = Wh_GetIntSetting(L"hangReports") != 0;
    bool chevrons = Wh_GetIntSetting(L"chevrons") != 0;
    GraphStyle style = ReadGraphStyle();
    bool changed = g_graphStyle.exchange(style, std::memory_order_relaxed) != style;
    if (g_drawChevrons.exchange(chevrons, std::memory_order_relaxed) != chevrons || changed) {
        EnumWindows(EnumWindowsProc, 0);
    }
}

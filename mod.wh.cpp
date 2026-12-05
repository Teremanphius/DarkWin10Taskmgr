// ==WindhawkMod==
// @id           taskmgr-dark-mode-native
// @name         Task Manager Native Dark Mode Fix
// @description  Dark theme for classic Task Manager, with highlighted tabs, white process chevrons, and optional dark performance charts.
// @version      1.9.23
// @author       Me
// @include      taskmgr.exe
// @architecture x86-64
// @compilerOptions -luxtheme -lgdi32 -luser32 -lcomctl32 -ldwmapi -lmsimg32 -lole32 -lcrypt32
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
#include <string>
#include <objbase.h>
#include <wincrypt.h>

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
    AcquireSRWLockExclusive(&g_ThemeLock);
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
    AcquireSRWLockExclusive(&g_ThemeLock);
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
    AcquireSRWLockShared(&g_ThemeLock);
    for (int i = 0; i < g_ThemeLogCount; ++i) {
        if (g_ThemeLog[i].hTheme == theme) {
            memcpy(name, g_ThemeLog[i].szClass, sizeof(name));
            break;
        }
    }
    ReleaseSRWLockShared(&g_ThemeLock);
    return name;
}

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
    AcquireSRWLockExclusive(&g_DCLock);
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
    AcquireSRWLockExclusive(&g_DCLock);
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
    AcquireSRWLockShared(&g_DCLock);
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

BOOL WINAPI DeleteDC_Hook(HDC hdc) {
    BOOL result = real_DeleteDC(hdc);
    if (result) UnregisterDC(hdc);
    return result;
}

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

// Match the overlay palette so a chart has the same colors on either paint path.
bool DarkenChartPixels(BYTE *pixels, int count, GraphStyle style) {
    int light = 0, peak = 0;
    for (int i = 0; i < count; ++i) {
        const BYTE *p = pixels + i * 4;
        int low = (std::min)({p[0], p[1], p[2]});
        int chroma = (std::max)({p[0], p[1], p[2]}) - low;
        if (chroma <= 12 && low >= 185) ++light;
        peak = (std::max)(peak, chroma);
    }
    // This is the actual frame being presented, so a uniformly light idle chart is valid.
    if (count == 0 || light * 5 < count) return false;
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

bool PaintChartCopy(HDC dst, HDC src, int sx, int sy, int width, int height) {
    GraphStyle style = g_graphStyle.load(std::memory_order_relaxed);
    if (style == GraphStyle::Off || g_iconDrawingDepth || !src || !real_BitBlt ||
        !real_CreateCompatibleDC || !real_DeleteDC || width < 24 || height < 16 ||
        width > 4096 || height > 4096 || width * height > 4000000) return false;
    HWND hwnd = WindowFromDC(dst);
    WCHAR name[32];
    RECT client;
    if (!hwnd || !GetClassNameW(hwnd, name, 32) || wcscmp(name, L"CvChartWindow") != 0 ||
        !GetClientRect(hwnd, &client) || client.right != width || client.bottom != height || !RectVisible(dst, &client) ||
        GetObjectType(src) != OBJ_MEMDC || GetMapMode(src) != MM_TEXT || GetMapMode(dst) != MM_TEXT ||
        GetLayout(src) != 0 || GetLayout(dst) != 0 ||
        GetGraphicsMode(src) != GM_COMPATIBLE || GetGraphicsMode(dst) != GM_COMPATIBLE) return false;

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
            GdiFlush() && DarkenChartPixels(static_cast<BYTE *>(bits), width * height, style)) {
            painted = real_BitBlt(dst, 0, 0, width, height, buffer, 0, 0, SRCCOPY) != FALSE;
        }
        SelectObject(buffer, previous);
    }
    if (bitmap) DeleteObject(bitmap);
    real_DeleteDC(buffer);
    return painted;
}

BOOL WINAPI BitBlt_Hook(HDC hdc, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop) {
    if (rop == SRCCOPY && x == 0 && y == 0 && PaintChartCopy(hdc, hdcSrc, x1, y1, cx, cy)) return TRUE;
    if (rop == WHITENESS && !PreserveBitmapColors(hdc) && GetWindowFromDCExtended(hdc)) {
        return PaintDarkPattern(hdc, x, y, cx, cy, GetTargetBgColor(hdc));
    }
    return real_BitBlt(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop);
}

BOOL WINAPI StretchBlt_Hook(HDC hdcDest, int xDest, int yDest, int wDest, int hDest,
                          HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop) {
    if (rop == SRCCOPY && xDest == 0 && yDest == 0 && wSrc == wDest && hSrc == hDest &&
        PaintChartCopy(hdcDest, hdcSrc, xSrc, ySrc, wDest, hDest)) return TRUE;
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

BOOL DrawExpansionChevron(HDC dc, const RECT *rect, int direction) {
    if (!rect || !direction || !real_CreatePen) return FALSE;
    int width = rect->right - rect->left;
    int height = rect->bottom - rect->top;
    int size = width < height ? width : height;
    if (size < 5) return FALSE;
    int radius = size / 4;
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

using DrawThemeBackgroundEx_t = HRESULT (WINAPI *)(HTHEME, HDC, int, int, const RECT *, const DTBGOPTS *);
DrawThemeBackgroundEx_t real_DrawThemeBackgroundEx;
HRESULT WINAPI DrawThemeBackgroundEx_Hook(HTHEME theme, HDC dc, int part, int state,
                                         const RECT *rect, const DTBGOPTS *options) {
    if (rect && (!options || (options->dwSize == sizeof(DTBGOPTS) && !(options->dwFlags & ~DTBG_CLIPRECT)))) {
        LPCWSTR cls = GetThemeClassName(theme);
        bool tab = IsThemeClass(cls, L"Tab");
        int direction = g_drawChevrons.load(std::memory_order_relaxed) ? ExpansionGlyphDirection(cls, part, state) : 0;
        if (tab || direction) {
            const RECT *clipRect = options && (options->dwFlags & DTBG_CLIPRECT) ? &options->rcClip : nullptr;
            ThemeClipScope clip(dc, clipRect);
            if (clip.Ready(clipRect) &&
                (tab ? DrawDarkTab(dc, part, state, rect) : DrawExpansionChevron(dc, rect, direction))) return S_OK;
        }
    }
    return real_DrawThemeBackgroundEx(theme, dc, part, state, rect, options);
}

HRESULT WINAPI DrawThemeBackground_Hook(HTHEME hTheme, HDC hdc, int iPartId, int iStateId, const RECT *pRect, const RECT *pClipRect) {
    if (!real_DrawThemeBackground) {
        return DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    }
    
    if (!pRect) return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    ThemeClipScope clip(hdc, pClipRect);
    if (!clip.Ready(pClipRect)) return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);

    LPCWSTR cls = hTheme ? GetThemeClassName(hTheme) : NULL;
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

    if (cls && wcscmp(cls, L"TreeView") == 0) {
        // 1. Always let the original theme engine run FIRST.
        // This keeps the internal graphics buffers synchronized and prevents drawing from being discarded.
        HRESULT hr = real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);

        // 2. Part 1 = TVP_TREEITEM (The standard row background)
        if (iPartId == 1) {
            FillSolidRect(hdc, pRect, RGB(15, 15, 15));
        }
        else {
            // For any other sub-parts (like control boundaries), paint it dark safely
            FillSolidRect(hdc, pRect, RGB(15, 15, 15));
        }

        return hr;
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

HWND WINAPI CreateWindowExW_Hook(DWORD dwExStyle, LPCWSTR lpszClassName, LPCWSTR lpszWindowName, DWORD dwStyle, int x, int y, int nWidth, int nHeight, HWND hwndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam) {
    HWND hwnd = real_CreateWindowExW ? real_CreateWindowExW(dwExStyle, lpszClassName, lpszWindowName, dwStyle, x, y, nWidth, nHeight, hwndParent, hMenu, hInstance, lpParam) : 
                                     CreateWindowExW(dwExStyle, lpszClassName, lpszWindowName, dwStyle, x, y, nWidth, nHeight, hwndParent, hMenu, hInstance, lpParam);
    
    if (hwnd) {
        DWORD pid;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == GetCurrentProcessId()) {
            WCHAR szClass[64] = {0};
            GetClassNameW(hwnd, szClass, 64);
            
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
    }
}

BOOL Wh_ModInit() {
    g_graphStyle.store(ReadGraphStyle(), std::memory_order_relaxed);
    g_drawChevrons.store(Wh_GetIntSetting(L"chevrons") != 0, std::memory_order_relaxed);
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

    InitGdipHooks();
    EnumWindows(EnumWindowsProc, 0);
    return TRUE;
}
static const char kOverlayWorkerSource[] = R"WHOVERLAY(using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.Drawing.Drawing2D;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Automation;
using System.Windows.Forms;

namespace TaskManagerOverlay {
    internal static class Native {
        [StructLayout(LayoutKind.Sequential)] internal struct Rect { public int L,T,R,B; public Rectangle Value { get { return Rectangle.FromLTRB(L,T,R,B); } } }
        [StructLayout(LayoutKind.Sequential)] internal struct Point { public int X,Y; }
        [StructLayout(LayoutKind.Sequential)] internal struct GuiInfo { public uint Size,Flags; public IntPtr Active,Focus,Capture,MenuOwner,MoveSize,Caret; public Rect CaretRect; }
        [DllImport("user32.dll")] internal static extern bool GetGUIThreadInfo(uint thread, ref GuiInfo info);
        internal static bool MenuOpen(IntPtr hwnd) {
            uint pid;
            uint thread = GetWindowThreadProcessId(hwnd, out pid);
            GuiInfo info = new GuiInfo();
            info.Size = (uint)Marshal.SizeOf(typeof(GuiInfo));
            return thread != 0 && GetGUIThreadInfo(thread, ref info) && (info.Flags & 28) != 0;
        }
        internal delegate bool EnumProc(IntPtr hwnd, IntPtr data);
        [DllImport("user32.dll")] internal static extern bool EnumWindows(EnumProc callback, IntPtr data);
        internal delegate void WinEventProc(IntPtr hook, uint kind, IntPtr hwnd, int objectId,
            int childId, uint threadId, uint time);
        [DllImport("user32.dll")] internal static extern IntPtr SetWinEventHook(uint first, uint last,
            IntPtr module, WinEventProc callback, uint process, uint thread, uint flags);
        [DllImport("user32.dll")] internal static extern bool UnhookWinEvent(IntPtr hook);
        [DllImport("user32.dll")] internal static extern bool IsChild(IntPtr parent, IntPtr child);
        [DllImport("user32.dll")] internal static extern IntPtr GetWindow(IntPtr hwnd, uint command);
        [DllImport("user32.dll", EntryPoint="GetWindowLongW")] internal static extern int GetWindowLong(IntPtr hwnd, int index);
        [DllImport("user32.dll")] internal static extern bool SetWindowPos(IntPtr hwnd, IntPtr after,
            int x, int y, int width, int height, uint flags);
        [DllImport("user32.dll")] internal static extern IntPtr GetForegroundWindow();
        [DllImport("user32.dll")] internal static extern bool IsWindowVisible(IntPtr hwnd);
        [DllImport("user32.dll")] internal static extern bool IsWindow(IntPtr hwnd);
        [DllImport("user32.dll")] internal static extern bool IsIconic(IntPtr hwnd);
        [DllImport("user32.dll")] internal static extern bool IsWindowEnabled(IntPtr hwnd);
        [DllImport("user32.dll")] internal static extern IntPtr WindowFromPoint(Point point);
        [DllImport("oleacc.dll")] internal static extern int AccessibleObjectFromPoint(Point point,
            [MarshalAs(UnmanagedType.Interface)] out Accessibility.IAccessible accessible,
            [MarshalAs(UnmanagedType.Struct)] out object child);
        [DllImport("oleacc.dll")] internal static extern int AccessibleObjectFromWindow(IntPtr hwnd,
            uint objectId, ref Guid iid, [MarshalAs(UnmanagedType.Interface)] out Accessibility.IAccessible accessible);
        [DllImport("user32.dll")] internal static extern bool ScreenToClient(IntPtr hwnd, ref Point point);
        [DllImport("user32.dll")] internal static extern IntPtr ChildWindowFromPointEx(IntPtr hwnd, Point point, uint flags);
        [DllImport("user32.dll")] internal static extern bool GetWindowRect(IntPtr hwnd, out Rect rect);
        [DllImport("user32.dll")] internal static extern bool GetClientRect(IntPtr hwnd, out Rect rect);
        [DllImport("user32.dll")] internal static extern bool ClientToScreen(IntPtr hwnd, ref Point point);
        [DllImport("user32.dll", CharSet=CharSet.Unicode)] internal static extern int GetClassName(IntPtr hwnd, StringBuilder name, int count);
        [DllImport("user32.dll")] internal static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
        [DllImport("user32.dll")] internal static extern bool EnumChildWindows(IntPtr parent, EnumProc callback, IntPtr data);
        [DllImport("user32.dll")] internal static extern bool PrintWindow(IntPtr hwnd, IntPtr dc, uint flags);
        [DllImport("user32.dll")] internal static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
        [DllImport("user32.dll")] internal static extern bool SetProcessDPIAware();
        internal static void Dpi() { try { SetThreadDpiAwarenessContext(new IntPtr(-4)); } catch (EntryPointNotFoundException) { SetProcessDPIAware(); } }
        internal static string Class(IntPtr hwnd) { StringBuilder s=new StringBuilder(128); GetClassName(hwnd,s,s.Capacity); return s.ToString(); }
        internal static Rectangle Client(IntPtr hwnd) { Rect r; Point p=new Point(); if(!GetClientRect(hwnd,out r)||!ClientToScreen(hwnd,ref p))return Rectangle.Empty; return new Rectangle(p.X,p.Y,r.R-r.L,r.B-r.T); }
    }
    internal sealed class Arrow { internal Rectangle Bounds; internal bool Expanded; }
    internal sealed class Chart { internal IntPtr Handle; internal Rectangle Bounds; internal string Key; }
    internal sealed class Frame : IDisposable { internal Chart Chart; internal Bitmap Image; public void Dispose(){if(Image!=null){Image.Dispose();Image=null;}} }
    internal sealed class Snapshot : IDisposable {
        internal IntPtr Owner; internal Rectangle OwnerBounds; internal long Time;
        internal int LayoutVersion; internal bool ChartPage;
        internal List<Arrow> Arrows=new List<Arrow>(); internal List<Chart> Charts=new List<Chart>();
        internal List<Frame> Frames;
        public void Dispose(){if(Frames!=null){foreach(Frame f in Frames)f.Dispose();Frames=null;}}
    }
    internal static class Palette {
        internal static bool Convert(byte[] pixels, int length, bool monochrome, int width) {
            int light = 0, detail = 0, peak = 0;
            for (int i = 0; i < length; i += 4) {
                int b = pixels[i], g = pixels[i+1], r = pixels[i+2];
                // Some thumbnails leave their one-pixel frame to the parent window.
                // Preserve it with the overlay's transparency key, but reject gaps in the plot.
                if (r == 255 && g == 0 && b == 255) {
                    int column = (i / 4) % width;
                    if (i < width * 4 || i >= length - width * 4 || column == 0 || column == width - 1) continue;
                    return false;
                }
                int low = Math.Min(r, Math.Min(g, b));
                int chroma = Math.Max(r, Math.Max(g, b)) - low;
                if (low >= 185 && chroma <= 12) ++light;
                if (chroma >= 16 || low <= 160) ++detail;
                if (chroma > peak) peak = chroma;
            }
            // A neutral grid is enough for an idle chart. Reject a blank PrintWindow result.
            if (detail < 4 || light * 5 < length / 4) return false;
            for (int i = 0; i < length; i += 4) {
                int b = pixels[i], g = pixels[i+1], r = pixels[i+2];
                if (r == 255 && g == 0 && b == 255) { pixels[i+3] = 255; continue; }
                int lum = (r + g + b) / 3;
                int low = Math.Min(r, Math.Min(g, b));
                int chroma = Math.Max(r, Math.Max(g, b)) - low;
                if (monochrome) {
                    int gray = chroma > 12 ? (chroma * 255 + peak / 2) / peak :
                        (lum >= 185 ? 0 : Math.Min(48, Math.Max(0, (227-lum) * 48 / 177)));
                    pixels[i] = pixels[i+1] = pixels[i+2] = (byte)gray;
                } else {
                    int baseTone = 15 + Math.Max(0, 205 - lum) * 40 / 205;
                    if (chroma <= 3) {
                        pixels[i] = pixels[i+1] = pixels[i+2] = (byte)baseTone;
                    } else {
                        baseTone += Math.Min(24, chroma / 4);
                        int span = Math.Min(245 - baseTone, (3 * chroma + 1) / 2);
                        pixels[i]   = (byte)(baseTone + ((b-low) * span + chroma/2) / chroma);
                        pixels[i+1] = (byte)(baseTone + ((g-low) * span + chroma/2) / chroma);
                        pixels[i+2] = (byte)(baseTone + ((r-low) * span + chroma/2) / chroma);
                    }
                }
                pixels[i+3] = 255;
            }
            return true;
        }
        internal static Bitmap Capture(Chart chart, bool monochrome, ref byte[] buffer) {
            int w=chart.Bounds.Width,h=chart.Bounds.Height;
            if(w<24||h<16||w>4096||h>4096||(long)w*h>4000000)return null;
            Bitmap image=new Bitmap(w,h,PixelFormat.Format32bppArgb);
            try {
                bool captured;
                using(Graphics g=Graphics.FromImage(image)) {
                    g.Clear(Color.Magenta);IntPtr dc=g.GetHdc();
                    try{captured=Native.PrintWindow(chart.Handle,dc,1);}finally{g.ReleaseHdc(dc);}
                }
                if(!captured){image.Dispose();return null;}
                BitmapData data=image.LockBits(new Rectangle(0,0,w,h),ImageLockMode.ReadWrite,PixelFormat.Format32bppArgb);
                bool valid=false;
                try{
                    if (data.Stride == w * 4) {
                        int length = w * h * 4;
                        if (buffer == null || buffer.Length < length) buffer = new byte[length];
                        Marshal.Copy(data.Scan0, buffer, 0, length);
                        valid = Convert(buffer, length, monochrome, w);
                        if (valid) Marshal.Copy(buffer, 0, data.Scan0, length);
                    }
                }finally{image.UnlockBits(data);}
                if(!valid){image.Dispose();return null;}return image;
            }catch{image.Dispose();return null;}
        }
    }
    internal class Layer : Form {
        internal Bitmap Picture; internal long PictureTime;
        protected readonly IntPtr ownerWindow;
        internal Layer(IntPtr owner) {
            ownerWindow = owner;
            AutoScaleMode=AutoScaleMode.None;FormBorderStyle=FormBorderStyle.None;ShowInTaskbar=false;
            StartPosition=FormStartPosition.Manual;BackColor=Color.Magenta;TransparencyKey=Color.Magenta;
            SetStyle(ControlStyles.UserPaint|ControlStyles.AllPaintingInWmPaint|ControlStyles.OptimizedDoubleBuffer|ControlStyles.ResizeRedraw,true);
        }
        protected override bool ShowWithoutActivation { get {return true;} }
        protected override CreateParams CreateParams {get {CreateParams p=base.CreateParams;p.Parent=ownerWindow;p.ExStyle|=0x00080000|0x00000020|0x08000000|0x00000080;return p;} }
        protected override void WndProc(ref Message m) {if(m.Msg==0x0084){m.Result=new IntPtr(-1);return;}if(m.Msg==0x0021){m.Result=new IntPtr(3);return;}base.WndProc(ref m);}
        internal void SetPicture(Bitmap image){Bitmap old=Picture;Picture=image;if(old!=null)old.Dispose();Invalidate();}
        protected override void OnPaint(PaintEventArgs e){
            if(Picture!=null)e.Graphics.DrawImageUnscaled(Picture,0,0);
        }
        protected override void Dispose(bool disposing){if(disposing&&Picture!=null){Picture.Dispose();Picture=null;}base.Dispose(disposing);}
    }
    internal sealed class ChevronStrip : Layer {
        List<Arrow> rows;
        Rectangle area;
        internal ChevronStrip(IntPtr owner) : base(owner) {}
        internal void Conceal() {
            if (IsHandleCreated && Native.IsWindowVisible(Handle))
                Native.SetWindowPos(Handle, IntPtr.Zero, 0, 0, 0, 0, 0x97); // Hide, no move/size/order/activation.
        }
        bool SameRows(List<Arrow> next) {
            if (rows == null || rows.Count != next.Count) return false;
            for (int i = 0; i < next.Count; ++i)
                if (rows[i].Bounds != next[i].Bounds || rows[i].Expanded != next[i].Expanded) return false;
            return true;
        }
        internal void Present(List<Arrow> next) {
            if (next.Count == 0) { Conceal(); return; }
            bool changed = !SameRows(next);
            if (changed) {
                rows = next;
                area = rows[0].Bounds;
                for (int i = 1; i < rows.Count; ++i) area = Rectangle.Union(area, rows[i].Bounds);
            }
            IntPtr window = Handle;
            if (Native.IsWindowVisible(window) && !changed) return;
            // Insert directly above the owner, including when another application has focus.
            IntPtr previous = Native.GetWindow(ownerWindow, 3); // GW_HWNDPREV
            uint flags = 0x0250; // SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW
            if (previous == window) flags |= 0x0004; // SWP_NOZORDER
            else if (previous != IntPtr.Zero && (Native.GetWindowLong(previous, -20) & 8) != 0 &&
                     (Native.GetWindowLong(ownerWindow, -20) & 8) == 0)
                previous = IntPtr.Zero; // Top of the owner's non-topmost band.
            if (Native.SetWindowPos(window, previous, area.X, area.Y, area.Width, area.Height, flags)) {
                Invalidate();
                Update();
            }
        }
        protected override void OnPaint(PaintEventArgs e) {
            if (rows == null) return;
            e.Graphics.SmoothingMode = SmoothingMode.None;
            using (Pen pen = new Pen(Color.White)) {
                foreach (Arrow arrow in rows) {
                    Rectangle r = arrow.Bounds;
                    float x = r.Left - area.Left + r.Width / 2f, y = r.Top - area.Top + r.Height / 2f;
                    float d = Math.Max(2, Math.Min(r.Width, r.Height) * 0.19f);
                    pen.Width = r.Height >= 40 ? 2f : 1.5f;
                    if (arrow.Expanded) {
                        e.Graphics.DrawLine(pen, x-d, y-d/2, x, y+d/2);
                        e.Graphics.DrawLine(pen, x, y+d/2, x+d, y-d/2);
                    } else {
                        e.Graphics.DrawLine(pen, x-d/2, y-d, x+d/2, y);
                        e.Graphics.DrawLine(pen, x+d/2, y, x-d/2, y+d);
                    }
                }
            }
        }
    }
    internal sealed class Controller : ApplicationContext {
        readonly object gate=new object(); Snapshot pending; volatile bool stop;
        readonly bool graphs, arrows, monochrome;
        readonly Thread worker; readonly System.Windows.Forms.Timer timer;
        readonly Dictionary<string,Layer> layers=new Dictionary<string,Layer>();
        readonly AutoResetEvent wake = new AutoResetEvent(false);
        readonly WindowsFormsSynchronizationContext ui = new WindowsFormsSynchronizationContext();
        readonly List<IntPtr> eventHooks = new List<IntPtr>();
        readonly Native.WinEventProc onWindowEvent;
        ChevronStrip strip;
        bool posted;
        int layoutVersion;
        Snapshot current; IntPtr owner; long lastCapture; bool showing;
        internal Controller(bool showChevrons, bool showGraphs, bool monochromeGraphs){
            arrows=showChevrons;graphs=showGraphs;monochrome=monochromeGraphs;
            onWindowEvent = WindowEvent; // Keep the delegate rooted for each native registration.
            if (arrows) {
                Watch(0x0003, 0x0003); // Foreground
                Watch(0x000B, 0x000B); // Move/size end
                Watch(0x0013, 0x0013); // Scroll end
                Watch(0x0017, 0x0017); // Minimize end
                Watch(0x8001, 0x8004); // Destroy, show, hide and reorder
                Watch(0x800A, 0x800B); // State and location changes
                Watch(0x8015, 0x8015); // Client content scrolled
            }
            timer=new System.Windows.Forms.Timer{Interval=100};timer.Tick+=Tick;timer.Start();
            worker=new Thread(ScanLoop){IsBackground=true,Name="Task Manager UI Automation"};worker.SetApartmentState(ApartmentState.MTA);worker.Start();
        }
        static long Now {get{return Stopwatch.GetTimestamp()*1000/Stopwatch.Frequency;}}
        void Watch(uint first, uint last) {
            IntPtr hook = Native.SetWinEventHook(first, last, IntPtr.Zero, onWindowEvent,
                (uint)Program.TargetPid, 0, 0); // WINEVENT_OUTOFCONTEXT, Task Manager only.
            if (hook != IntPtr.Zero) eventHooks.Add(hook);
        }
        void WindowEvent(IntPtr hook, uint kind, IntPtr hwnd, int objectId,
                         int childId, uint threadId, uint eventTime) {
            if (stop || hwnd == IntPtr.Zero) return;
            IntPtr main = current == null ? IntPtr.Zero : current.Owner;
            if (kind == 0x8001 && hwnd == main && objectId == 0 && childId == 0) {
                HideAll();
                wake.Set();
                return;
            }
            if (main != IntPtr.Zero && Native.IsWindow(main) && hwnd != main && !Native.IsChild(main, hwnd)) return;
            if (current != null && current.ChartPage && kind >= 0x800A) return;
            if (kind >= 0x8000 && objectId != 0 && objectId != -4 && objectId != -5 && objectId != -6)
                return;
            bool geometryChanged = (kind >= 0x8001 && kind <= 0x8004) || kind == 0x0013 ||
                kind == 0x8015 || (kind == 0x800B && (hwnd == main || childId != 0));
            if (geometryChanged) {
                Interlocked.Increment(ref layoutVersion);
                if (strip != null) strip.Conceal();
            }
            wake.Set();
        }
        void Deliver(object unused) {
            lock (gate) { posted = false; if (stop || pending == null) return; }
            Tick(null, EventArgs.Empty);
        }
        static Rectangle Box(System.Windows.Rect r){
            if(r.IsEmpty||double.IsInfinity(r.X)||double.IsInfinity(r.Y)||double.IsNaN(r.X)||double.IsNaN(r.Y)||r.Width<=0||r.Height<=0||r.Width>30000||r.Height>30000)return Rectangle.Empty;
            return Rectangle.FromLTRB((int)Math.Round(r.Left),(int)Math.Round(r.Top),(int)Math.Round(r.Right),(int)Math.Round(r.Bottom));
        }
        static bool IsTaskManager(IntPtr h) {
            uint pid;
            return h != IntPtr.Zero && Native.GetWindowThreadProcessId(h, out pid) != 0 &&
                pid == (uint)Program.TargetPid && Native.Class(h) == "TaskManagerWindow";
        }
        static IntPtr FindOwner() {
            IntPtr found = Native.GetForegroundWindow();
            if (IsTaskManager(found)) return found;
            found = IntPtr.Zero;
            Native.EnumWindows(delegate(IntPtr window, IntPtr unused) {
                if (!IsTaskManager(window) || !Native.IsWindowVisible(window)) return true;
                found = window;
                return Native.IsIconic(window);
            }, IntPtr.Zero);
            return found;
        }
        void ScanLoop(){
            Native.Dpi();
            byte[] captureBuffer = null;
            IntPtr h = IntPtr.Zero;
            try {
                while (!stop) {
                    Snapshot next=new Snapshot();
                    long started = Now;
                    next.LayoutVersion = Volatile.Read(ref layoutVersion);
                    try{
                        if (!IsTaskManager(h) || !Native.IsWindowVisible(h)) h = FindOwner();
                        Native.Rect window;
                        if (h != IntPtr.Zero && Native.IsWindowVisible(h) && !Native.IsIconic(h) &&
                            Native.GetWindowRect(h, out window)) {
                            next.Owner=h;next.OwnerBounds=window.Value;Rectangle client=Native.Client(h);
                            bool chartPage = false;
                            Native.EnumChildWindows(h, delegate(IntPtr child, IntPtr unused) {
                                if (!Native.IsWindowVisible(child) || Native.Class(child) != "CvChartWindow") return true;
                                Rectangle bounds = Native.Client(child);
                                if (bounds.Width <= 0 || bounds.Height <= 0 || !client.Contains(bounds)) return true;
                                chartPage = true;
                                if (!graphs) return false;
                                next.Charts.Add(new Chart { Handle=child, Bounds=bounds, Key="g:"+child.ToInt64() });
                                return true;
                            }, IntPtr.Zero);
                            next.ChartPage = chartPage;
                            if (arrows && !chartPage && Native.IsWindowEnabled(h) && !Native.MenuOpen(h))
                                ReadArrows(h, client, next.Arrows);
                            if (next.Charts.Count != 0 && (lastCapture == 0 || Now - lastCapture >= 1000)) {
                                lastCapture = Now;
                                next.Frames = new List<Frame>();
                                foreach (Chart chart in next.Charts) {
                                    if (stop || Native.IsIconic(h)) break;
                                    Bitmap image = Palette.Capture(chart, monochrome, ref captureBuffer);
                                    next.Frames.Add(new Frame { Chart=chart, Image=image });
                                }
                            }
                        }
                    }catch {next.Dispose();next=new Snapshot();}
                    if (next.Charts.Count == 0) { captureBuffer = null; lastCapture = 0; }
                    next.Time=Now;
                    int idle = next.ChartPage ? (Native.GetForegroundWindow() == h ? 500 : 1000) :
                        (next.Owner == IntPtr.Zero ? 300 : 750);
                    bool post;
                    lock(gate){
                        if(stop){next.Dispose();return;}
                        if(pending!=null)pending.Dispose();
                        pending=next;
                        post = !next.ChartPage && !posted;
                        if (post) posted = true;
                    }
                    if (post) {
                        try { ui.Post(Deliver, null); }
                        catch (InvalidOperationException) {
                            lock (gate) { posted = false; if (stop) return; }
                        }
                    }
                    if (wake.WaitOne(idle)) {
                        // Coalesce bursts from one expand/scroll operation.
                        long delay = started + 90 - Now;
                        if (delay > 0) Thread.Sleep((int)delay);
                    }
                }
            } finally {
                lock (gate) { wake.Dispose(); }
            }
        }
        static readonly Condition Selector = new OrCondition(
            new PropertyCondition(AutomationElement.ClassNameProperty, "TmViewItemSelector"),
            new PropertyCondition(AutomationElement.AutomationIdProperty, "TmViewItemSelector"));
        static readonly Condition ProcessRow = new OrCondition(
            new PropertyCondition(AutomationElement.ClassNameProperty, "TmViewRow"),
            new PropertyCondition(AutomationElement.AutomationIdProperty, "TmViewRow"));
        static readonly Condition RowTypes = new OrCondition(
            new PropertyCondition(AutomationElement.ControlTypeProperty, ControlType.DataItem),
            new PropertyCondition(AutomationElement.ControlTypeProperty, ControlType.ListItem),
            new PropertyCondition(AutomationElement.ControlTypeProperty, ControlType.TreeItem));
        static readonly Condition Candidates = new OrCondition(Selector, ProcessRow, RowTypes,
            new PropertyCondition(AutomationElement.ClassNameProperty, "TmViewItem"),
            new AndCondition(new PropertyCondition(AutomationElement.ControlTypeProperty, ControlType.Custom),
                new PropertyCondition(AutomationElement.IsExpandCollapsePatternAvailableProperty, true)));

        static bool Expansion(AutomationElement item, out bool expanded) {
            expanded = false;
            object pattern;
            if (item == null || !item.TryGetCurrentPattern(ExpandCollapsePattern.Pattern, out pattern))
                return false;
            ExpandCollapseState state = ((ExpandCollapsePattern)pattern).Current.ExpandCollapseState;
            expanded = state == ExpandCollapseState.Expanded;
            return expanded || state == ExpandCollapseState.Collapsed;
        }

        static bool HasGroupCount(string name) {
            if (String.IsNullOrEmpty(name)) return false;
            for (int i = 0; i + 2 < name.Length; ++i) {
                if (name[i] != '(' || !Char.IsDigit(name[i + 1])) continue;
                int end = i + 2;
                while (end < name.Length && Char.IsDigit(name[end])) ++end;
                if (end < name.Length && name[end] == ')') return true;
            }
            return false;
        }

        static bool LegacyExpansion(IntPtr owner, Rectangle row, out bool expanded) {
            expanded = false;
            // Ask the accessible object under the process name for its real state.
            // A name ending in a count is only a reason to probe, never proof of a group.
            Native.Point point = new Native.Point {
                X = row.Left + Math.Min(row.Width / 2, row.Height * 2),
                Y = row.Top + row.Height / 2
            };
            uint pid;
            IntPtr hit = Native.WindowFromPoint(point);
            Accessibility.IAccessible node;
            object child;
            if (hit != IntPtr.Zero && Native.GetWindowThreadProcessId(hit, out pid) != 0 &&
                pid == (uint)Program.TargetPid && (hit == owner || Native.IsChild(owner, hit))) {
                if (Native.AccessibleObjectFromPoint(point, out node, out child) < 0 || node == null) return false;
            } else {
                // Query the Task Manager client itself when another window covers the name cell.
                IntPtr host = owner;
                for (int i = 0; i < 12; ++i) {
                    Native.Point local = point;
                    if (!Native.ScreenToClient(host, ref local)) return false;
                    IntPtr next = Native.ChildWindowFromPointEx(host, local, 7);
                    if (next == IntPtr.Zero || next == host) break;
                    host = next;
                }
                if (Native.GetWindowThreadProcessId(host, out pid) == 0 || pid != (uint)Program.TargetPid)
                    return false;
                Guid iid = typeof(Accessibility.IAccessible).GUID;
                if (Native.AccessibleObjectFromWindow(host, 0xFFFFFFFCu, ref iid, out node) < 0 || node == null)
                    return false;
                child = 0;
                for (int i = 0; i < 8; ++i) {
                    object found = node.accHitTest(point.X, point.Y);
                    if (found is int) { child = found; break; }
                    Accessibility.IAccessible inner = found as Accessibility.IAccessible;
                    if (inner == null || Object.ReferenceEquals(inner, node)) break;
                    node = inner;
                }
            }
            for (int depth = 0; node != null && depth < 4; ++depth) {
                object stateValue = node.get_accState(child);
                if (stateValue is int) {
                    AccessibleStates flags = (AccessibleStates)(int)stateValue;
                    AccessibleStates direction = flags & (AccessibleStates.Expanded | AccessibleStates.Collapsed);
                    if (direction == AccessibleStates.Expanded || direction == AccessibleStates.Collapsed) {
                        int x, y, w, h;
                        node.accLocation(out x, out y, out w, out h, child);
                        if (w > 0 && h > 0 && Math.Abs(y - row.Top) <= row.Height / 2 &&
                            Math.Abs(h - row.Height) <= row.Height / 2) {
                            expanded = direction == AccessibleStates.Expanded;
                            return true;
                        }
                    }
                }
                // A simple MSAA child has its parent and siblings on the same COM object.
                if (child is int && (int)child != 0) child = 0;
                else { node = node.accParent as Accessibility.IAccessible; child = 0; }
            }
            return false;
        }

        static Rectangle Gutter(Rectangle item, Rectangle row, Rectangle client) {
            if (row.Width < 20 || row.Height < 10 || row.Height > 120) return Rectangle.Empty;
            int width = row.Left - item.Left;
            bool separate = !item.IsEmpty && width >= 6 && width <= Math.Min(96, row.Height * 2);
            int left = separate ? item.Left : row.Left;
            if (!separate) width = Math.Max(10, Math.Min(48, row.Height * 2 / 3));
            Rectangle gutter = new Rectangle(left, row.Top, width, row.Height);
            return client.Contains(gutter) ? gutter : Rectangle.Empty;
        }

        sealed class RowInfo {
            internal AutomationElement Element;
            internal Rectangle Bounds;
            internal bool Selector, Header, Counted;
            internal ExpandCollapseState? State;
        }

        static RowInfo AtTop(Dictionary<int,RowInfo> rows, Rectangle bounds) {
            for (int d = 0; d <= 3; ++d) {
                RowInfo found;
                if ((rows.TryGetValue(bounds.Top + d, out found) ||
                     rows.TryGetValue(bounds.Top - d, out found)) &&
                    found.Bounds.Left < bounds.Right && bounds.Left < found.Bounds.Right) return found;
            }
            return null;
        }

        static List<RowInfo> ReadRowInfo(IntPtr hwnd) {
            CacheRequest request = new CacheRequest();
            request.Add(AutomationElement.IsOffscreenProperty);
            request.Add(AutomationElement.ClassNameProperty);
            request.Add(AutomationElement.AutomationIdProperty);
            request.Add(AutomationElement.BoundingRectangleProperty);
            request.Add(AutomationElement.NameProperty);
            request.Add(ExpandCollapsePattern.ExpandCollapseStateProperty);
            AutomationElement root = AutomationElement.FromHandle(hwnd);
            AutomationElementCollection items;
            using (request.Activate()) { items = root.FindAll(TreeScope.Descendants, Candidates); }
            List<RowInfo> rows = new List<RowInfo>();
            foreach (AutomationElement item in items) {
                AutomationElement.AutomationElementInformation info = item.Cached;
                if (info.IsOffscreen) continue;
                Rectangle bounds = Box(info.BoundingRectangle);
                if (bounds.Width < 20 || bounds.Height < 10) continue;
                object value = item.GetCachedPropertyValue(ExpandCollapsePattern.ExpandCollapseStateProperty, true);
                if (value is int) value = (ExpandCollapseState)(int)value;
                rows.Add(new RowInfo {
                    Element=item, Bounds=bounds, Counted=HasGroupCount(info.Name),
                    Selector=info.ClassName == "TmViewItemSelector" || info.AutomationId == "TmViewItemSelector" ||
                             info.ClassName == "TmViewItem",
                    Header=info.ClassName == "TmViewRow" || info.AutomationId == "TmViewRow",
                    State=value is ExpandCollapseState ? (ExpandCollapseState?)value : null
                });
            }
            return rows;
        }

        static void ReadArrows(IntPtr hwnd, Rectangle client, List<Arrow> output) {
            List<RowInfo> rows = ReadRowInfo(hwnd);
            Dictionary<int,RowInfo> headers = new Dictionary<int,RowInfo>();
            Dictionary<int,RowInfo> selectors = new Dictionary<int,RowInfo>();
            foreach (RowInfo row in rows) {
                RowInfo previous;
                if (row.Selector) {
                    if (!selectors.TryGetValue(row.Bounds.Top, out previous) || (row.Counted && !previous.Counted))
                        selectors[row.Bounds.Top] = row;
                } else if (row.Bounds.Height <= 120 &&
                    (!headers.TryGetValue(row.Bounds.Top, out previous) ||
                     (row.Header && !previous.Header) || (row.Header == previous.Header && row.Counted && !previous.Counted))) {
                    headers[row.Bounds.Top] = row;
                }
            }

            HashSet<int> seen = new HashSet<int>();
            foreach (RowInfo candidate in rows) {
                if (output.Count >= 128) break;
                bool ownGroupState = candidate.State == ExpandCollapseState.Expanded ||
                                     candidate.State == ExpandCollapseState.Collapsed;
                if (!candidate.Counted && !(candidate.Selector && ownGroupState)) continue;
                RowInfo selector = candidate.Selector ? candidate : AtTop(selectors, candidate.Bounds);
                RowInfo header = candidate.Selector ? AtTop(headers, candidate.Bounds) : candidate;
                bool counted = candidate.Counted || (header != null && header.Counted);
                // A provider can omit the count from its accessible name. In that case
                // require a separate header gutter and confirm the header with MSAA below.
                if (!counted && (header == null || header.Bounds.Left - candidate.Bounds.Left < 6 ||
                    header.State == ExpandCollapseState.LeafNode)) continue;
                Rectangle detail = header == null ? candidate.Bounds : header.Bounds;
                if (header == null && candidate.State == ExpandCollapseState.Expanded) {
                    // Some providers expose the group's whole subtree as one bounding box.
                    // End its header at the first child, even for a two-row group.
                    int bottom = detail.Bottom;
                    foreach (RowInfo row in rows) {
                        if (row.Bounds.Top >= detail.Top + 10 && row.Bounds.Top < bottom &&
                            row.Bounds.Left >= detail.Left && row.Bounds.Left < detail.Right)
                            bottom = row.Bounds.Top;
                    }
                    detail.Height = bottom - detail.Top;
                }
                Rectangle gutter = Gutter(selector == null ? detail : selector.Bounds, detail, client);
                if (gutter.IsEmpty) continue;
                int center = gutter.Top + gutter.Height / 2;
                if (seen.Contains(center)) continue;

                ExpandCollapseState? state = selector == null ? null : selector.State;
                if (state != ExpandCollapseState.Collapsed && state != ExpandCollapseState.Expanded)
                    state = header == null ? candidate.State : header.State;
                bool expanded = state == ExpandCollapseState.Expanded;
                if (!counted || (!expanded && state != ExpandCollapseState.Collapsed)) {
                    try {
                        if ((!counted || !Expansion(candidate.Element, out expanded)) &&
                            !LegacyExpansion(hwnd, detail, out expanded)) continue;
                    } catch (ElementNotAvailableException) { continue; }
                      catch (COMException) { continue; }
                      catch (InvalidOperationException) { continue; }
                      catch (NotSupportedException) { continue; }
                      catch (ArgumentException) { continue; }
                }
                seen.Add(center);
                output.Add(new Arrow { Bounds=gutter, Expanded=expanded });
            }
        }
        void ClearLayers(){
            if (strip != null) { strip.Dispose(); strip = null; }
            foreach (Layer l in layers.Values) l.Dispose();
            layers.Clear();
            owner = IntPtr.Zero;
        }
        void HideAll(){
            if (strip != null) strip.Conceal();
            foreach (Layer l in layers.Values) l.Hide();
        }
        Layer Get(string key){Layer l;if(!layers.TryGetValue(key,out l)){l=new Layer(owner);layers.Add(key,l);}return l;}
        void ApplySnapshot(){
            if(owner!=current.Owner){ClearLayers();owner=current.Owner;}
            if (current.Arrows.Count != 0 && current.LayoutVersion == Volatile.Read(ref layoutVersion)) {
                if (strip == null) strip = new ChevronStrip(owner);
                strip.Present(current.Arrows);
            } else if (strip != null) strip.Conceal();
            HashSet<string> used=new HashSet<string>();
            foreach (Chart chart in current.Charts) used.Add(chart.Key);
            if (current.Frames != null) {
                foreach (Frame frame in current.Frames) {
                    Layer layer;
                    if (frame.Image == null) {
                        if (layers.TryGetValue(frame.Chart.Key, out layer) && layer.Picture != null) {
                            layer.Hide();
                            layer.SetPicture(null);
                        }
                        continue;
                    }
                    layer = Get(frame.Chart.Key);
                    if (layer.Bounds != frame.Chart.Bounds) layer.Bounds = frame.Chart.Bounds;
                    // The first thumbnail may have been captured several charts before the last.
                    // Start the display watchdog when the complete batch becomes available.
                    layer.PictureTime = current.Time;
                    layer.SetPicture(frame.Image);
                    frame.Image = null; // Layer owns the bitmap until replacement or removal.
                }
                current.Frames = null;
            }
            List<string> remove=new List<string>();foreach(string key in layers.Keys)if(!used.Contains(key))remove.Add(key);
            foreach(string key in remove){layers[key].Dispose();layers.Remove(key);}
        }
        void Tick(object sender, EventArgs e) {
            Snapshot next;
            lock (gate) { next = pending; pending = null; }
            if (next != null) {
                if (current != null) current.Dispose();
                current = next;
            }
            long now = Now;
            IntPtr active = Native.GetForegroundWindow();
            uint activePid;
            Native.Rect rect;
            if (current == null || current.Owner == IntPtr.Zero ||
                now - current.Time > (current.Charts.Count == 0 ? 1500 : 5000) ||
                (active != current.Owner && Native.GetWindowThreadProcessId(active, out activePid) != 0 &&
                 activePid == (uint)Program.TargetPid) ||
                !Native.IsWindowVisible(current.Owner) || Native.IsIconic(current.Owner) ||
                !Native.IsWindowEnabled(current.Owner) || Native.MenuOpen(current.Owner) ||
                !Native.GetWindowRect(current.Owner, out rect) || rect.Value != current.OwnerBounds) {
                if (showing) HideAll();
                showing = false;
                if (current != null && current.Owner == IntPtr.Zero && owner != IntPtr.Zero) ClearLayers();
                return;
            }
            bool foreground = active == current.Owner;
            if (next != null || !showing) { ApplySnapshot(); showing = true; }
            foreach (Chart chart in current.Charts) {
                Layer layer;
                if (!layers.TryGetValue(chart.Key, out layer)) continue;
                bool visible = layer.Picture != null && now - layer.PictureTime < 5000 &&
                    layer.Bounds == chart.Bounds && Native.IsWindowVisible(chart.Handle) &&
                    Native.Client(chart.Handle) == chart.Bounds;
                // A visible owned window follows Task Manager in Z order on Alt-Tab.
                // Showing a new popup while another application is active could raise it.
                if (layer.Visible && !visible) layer.Hide();
                else if (!layer.Visible && visible && foreground) layer.Show();
            }
        }
        protected override void ExitThreadCore(){
            if (stop) return;
            foreach (IntPtr hook in eventHooks) Native.UnhookWinEvent(hook);
            eventHooks.Clear();
            lock (gate) {
                stop = true;
                wake.Set();
                if (pending != null) { pending.Dispose(); pending = null; }
            }
            timer.Stop();
            timer.Dispose();
            ClearLayers();
            if(current!=null){current.Dispose();current=null;}
            ui.Dispose();
            base.ExitThreadCore();
        }
    }
    public static class Program {
        internal static int TargetPid;
        public static void Run(int targetPid, bool showChevrons, bool showGraphs, bool monochromeGraphs){
            TargetPid=targetPid;
            if(Thread.CurrentThread.GetApartmentState()!=ApartmentState.STA)throw new InvalidOperationException("Start Windows PowerShell with -STA.");
            if(IntPtr.Size!=8)throw new InvalidOperationException("Use 64-bit Windows PowerShell.");
            using (Mutex instance = new Mutex(false, "Local\\TaskManagerDarkOverlay-Windhawk-" + targetPid)) {
                bool acquired;
                try { acquired = instance.WaitOne(2000); }
                catch (AbandonedMutexException) { acquired = true; }
                if (!acquired) return;
                try { Native.Dpi(); Application.EnableVisualStyles(); Application.Run(new Controller(showChevrons,showGraphs,monochromeGraphs)); }
                finally { instance.ReleaseMutex(); }
            }
        }
    }
}
)WHOVERLAY";

static SRWLOCK g_overlayWorkerLock = SRWLOCK_INIT;
static HANDLE g_overlayJob = NULL;
static HANDLE g_overlaySourceFile = INVALID_HANDLE_VALUE;

void StopOverlayWorkerLocked() {
    if (g_overlayJob) {
        // The helper belongs to this kill-on-close job. Its exit is independent of Task Manager's UI.
        CloseHandle(g_overlayJob);
        g_overlayJob = NULL;
    }
    if (g_overlaySourceFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_overlaySourceFile);
        g_overlaySourceFile = INVALID_HANDLE_VALUE;
    }
}

std::wstring OverlayPowerShellLiteral(const std::wstring &value) {
    std::wstring result = L"'";
    for (wchar_t c : value) {
        result += c;
        if (c == L'\'') result += L'\'';
    }
    result += L"'";
    return result;
}

bool StartOverlayWorkerLocked() {
    bool chevrons = g_drawChevrons.load(std::memory_order_relaxed);
    GraphStyle style = g_graphStyle.load(std::memory_order_relaxed);
    bool graphs = style != GraphStyle::Off;
    if (!chevrons && !graphs) return true;
    bool monochrome = style == GraphStyle::Monochrome;

    wchar_t directory[MAX_PATH];
    DWORD length = GetTempPathW(MAX_PATH, directory);
    if (!length || length >= MAX_PATH) return false;
    GUID guid;
    if (FAILED(CoCreateGuid(&guid))) return false;
    wchar_t uniqueName[40];
    if (!StringFromGUID2(guid, uniqueName, 40)) return false;
    std::wstring sourcePath = std::wstring(directory) + L"Windhawk-TaskMgr-" + uniqueName + L".cs";
    g_overlaySourceFile = CreateFileW(sourcePath.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (g_overlaySourceFile == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    DWORD sourceSize = static_cast<DWORD>(sizeof(kOverlayWorkerSource) - 1);
    if (!WriteFile(g_overlaySourceFile, kOverlayWorkerSource, sourceSize, &written, NULL) || written != sourceSize) return false;
    if (!FlushFileBuffers(g_overlaySourceFile)) return false;

    wchar_t systemPath[MAX_PATH];
    UINT systemLength = GetSystemDirectoryW(systemPath, MAX_PATH);
    if (!systemLength || systemLength >= MAX_PATH) return false;
    std::wstring executable = std::wstring(systemPath) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring command =
        L"$ErrorActionPreference='Stop';"
        L"Add-Type -AssemblyName System.Windows.Forms,System.Drawing,UIAutomationClient,UIAutomationTypes,WindowsBase,Accessibility;"
        L"$f=[IO.File]::Open(" + OverlayPowerShellLiteral(sourcePath) +
        L",[IO.FileMode]::Open,[IO.FileAccess]::Read,([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete));"
        L"try{$r=[IO.StreamReader]::new($f,[Text.Encoding]::UTF8);try{$s=$r.ReadToEnd()}finally{$r.Dispose()}}finally{$f.Dispose()};"
        L"$refs=@([System.Windows.Forms.Form].Assembly.Location,[System.Drawing.Bitmap].Assembly.Location,[Accessibility.IAccessible].Assembly.Location,"
        L"[System.Windows.Automation.AutomationElement].Assembly.Location,[System.Windows.Automation.ExpandCollapseState].Assembly.Location,"
        L"[System.Windows.Rect].Assembly.Location,[System.Uri].Assembly.Location,[System.Linq.Enumerable].Assembly.Location)|Select-Object -Unique;"
        L"Add-Type -TypeDefinition $s -Language CSharp -ReferencedAssemblies $refs;"
        L"[TaskManagerOverlay.Program]::Run(" + std::to_wstring(GetCurrentProcessId()) +
        (chevrons ? L",$true" : L",$false") + (graphs ? L",$true" : L",$false") +
        (monochrome ? L",$true)" : L",$false)");
    DWORD encodedLength = 0;
    DWORD commandBytes = static_cast<DWORD>(command.size() * sizeof(wchar_t));
    if (!CryptBinaryToStringW(reinterpret_cast<const BYTE *>(command.data()), commandBytes,
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &encodedLength)) return false;
    std::vector<wchar_t> encoded(encodedLength);
    if (!CryptBinaryToStringW(reinterpret_cast<const BYTE *>(command.data()), commandBytes,
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded.data(), &encodedLength)) return false;
    std::wstring arguments = L"\"" + executable +
        L"\" -NoLogo -NoProfile -NonInteractive -STA -WindowStyle Hidden -EncodedCommand " + encoded.data();
    if (arguments.size() >= 32767) return false;
    std::vector<wchar_t> mutableArguments(arguments.begin(), arguments.end());
    mutableArguments.push_back(L'\0');

    g_overlayJob = CreateJobObjectW(NULL, NULL);
    if (!g_overlayJob) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(g_overlayJob, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return false;
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(executable.c_str(), mutableArguments.data(), NULL, NULL, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, systemPath, &startup, &process)) return false;
    if (!AssignProcessToJobObject(g_overlayJob, process.hProcess)) {
        DWORD error = GetLastError();
        TerminateProcess(process.hProcess, error ? error : 1);
        CloseHandle(process.hProcess);
        CloseHandle(process.hThread);
        SetLastError(error);
        return false;
    }
    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        DWORD error = GetLastError();
        CloseHandle(process.hProcess);
        CloseHandle(process.hThread);
        SetLastError(error);
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    Wh_Log(L"Overlay worker started for Task Manager PID %lu", GetCurrentProcessId());
    return true;
}

void RestartOverlayWorker() {
    AcquireSRWLockExclusive(&g_overlayWorkerLock);
    StopOverlayWorkerLocked();
    if (!StartOverlayWorkerLocked()) {
        DWORD error = GetLastError();
        StopOverlayWorkerLocked();
        Wh_Log(L"Could not start the overlay worker (error %lu); base dark mode remains active", error);
    }
    ReleaseSRWLockExclusive(&g_overlayWorkerLock);
}

void Wh_ModAfterInit() {
    RestartOverlayWorker();
}

void Wh_ModSettingsChanged() {
    bool chevrons = Wh_GetIntSetting(L"chevrons") != 0;
    GraphStyle style = ReadGraphStyle();
    bool changed = g_graphStyle.exchange(style, std::memory_order_relaxed) != style;
    if (g_drawChevrons.exchange(chevrons, std::memory_order_relaxed) != chevrons || changed) {
        EnumWindows(EnumWindowsProc, 0);
        RestartOverlayWorker();
    }
}

void Wh_ModBeforeUninit() {
    AcquireSRWLockExclusive(&g_overlayWorkerLock);
    StopOverlayWorkerLocked();
    ReleaseSRWLockExclusive(&g_overlayWorkerLock);
}

void Wh_ModUninit() {
    AcquireSRWLockExclusive(&g_overlayWorkerLock);
    StopOverlayWorkerLocked();
    ReleaseSRWLockExclusive(&g_overlayWorkerLock);
}

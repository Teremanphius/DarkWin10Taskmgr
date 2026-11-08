// ==WindhawkMod==
// @id           taskmgr-dark-mode-native
// @name         Task Manager Native Dark Mode Fix
// @description  Forces Task Manager into a native dark theme with perfect white chevrons, white tab text, dark title bars, dark top menu bars, and pitch black performance graphs.
// @version      1.9.18
// @author       Me
// @include      taskmgr.exe
// @compilerOptions -luxtheme -lgdi32 -luser32 -lcomctl32 -ldwmapi -lmsimg32
// ==/WindhawkMod==

#include <windows.h>
#include <uxtheme.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

typedef void (WINAPI *pfnSetPreferredAppMode)(int mode);
typedef BOOL (WINAPI *pfnAllowDarkModeForWindow)(HWND hwnd, BOOL bAllow);
typedef void (WINAPI *pfnFlushMenuThemes)();

enum AppMode { Default, AllowDark, ForceDark, ForceLight, Max };

pfnSetPreferredAppMode SetPreferredAppMode = NULL;
pfnAllowDarkModeForWindow AllowDarkModeForWindow = NULL;
pfnFlushMenuThemes FlushMenuThemes = NULL;

thread_local unsigned g_iconDrawingDepth = 0;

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
    if (!PreserveBitmapColors(hdc) && GetWindowFromDCExtended(hdc)) {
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

BOOL WINAPI BitBlt_Hook(HDC hdc, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop) {
    if (rop == WHITENESS && !PreserveBitmapColors(hdc) && GetWindowFromDCExtended(hdc)) {
        return PaintDarkPattern(hdc, x, y, cx, cy, GetTargetBgColor(hdc));
    }
    return real_BitBlt(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop);
}

BOOL WINAPI StretchBlt_Hook(HDC hdcDest, int xDest, int yDest, int wDest, int hDest,
                          HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop) {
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
    if (!PreserveBitmapColors(dc) &&
        IsBackgroundRectangle(static_cast<float>(right) - left, static_cast<float>(bottom) - top)) {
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

HTHEME WINAPI OpenThemeData_Hook(HWND hwnd, LPCWSTR pszClassList) {
    HTHEME hTheme = real_OpenThemeData ? real_OpenThemeData(hwnd, pszClassList) : OpenThemeData(hwnd, pszClassList);
    if (hTheme && pszClassList) RegisterTheme(hTheme, pszClassList);
    return hTheme;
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

HRESULT WINAPI DrawThemeBackground_Hook(HTHEME hTheme, HDC hdc, int iPartId, int iStateId, const RECT *pRect, const RECT *pClipRect) {
    if (!real_DrawThemeBackground) {
        return DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    }
    
    if (!pRect) return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);
    ThemeClipScope clip(hdc, pClipRect);
    if (!clip.Ready(pClipRect)) return real_DrawThemeBackground(hTheme, hdc, iPartId, iStateId, pRect, pClipRect);

    LPCWSTR cls = hTheme ? GetThemeClassName(hTheme) : NULL;
    
    HWND hwnd = WindowFromDC(hdc);
    WCHAR szClass[64] = {0};
    if (hwnd) {
        GetClassNameW(hwnd, szClass, 64);
        

    }

    // Check if this is a standard menu class string
    BOOL isMenu = (cls && (wcscmp(cls, L"Menu") == 0 || wcsstr(cls, L"Menu") != NULL));
    
    if (wcscmp(szClass, L"TaskManagerWindow") == 0 && (iPartId == 7 || iPartId == 8)) {
        isMenu = TRUE;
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
        else if (iPartId == 2 || iPartId == 4) {
            // Clear out the arrow bounding box with your dark background color first
            FillSolidRect(hdc, pRect, RGB(15, 15, 15));

            // Create high-visibility bright white/light-gray drawing objects
            COLORREF arrowColor = (iPartId == 4) ? RGB(255, 255, 255) : RGB(210, 210, 210);
            HPEN hPen = real_CreatePen ? real_CreatePen(PS_SOLID, 1, arrowColor) : NULL;
            HBRUSH hBrush = real_CreateSolidBrush ? real_CreateSolidBrush(arrowColor) : NULL;
            if (!hPen || !hBrush) {
                if (hPen) DeleteObject(hPen);
                if (hBrush) DeleteObject(hBrush);
                return hr;
            }
            
            HGDIOBJ hOldPen = SelectObject(hdc, hPen);
            HGDIOBJ hOldBrush = SelectObject(hdc, hBrush);

            // Calculate the exact center of the system-provided glyph rectangle
            int cx = pRect->left + (pRect->right - pRect->left) / 2;
            int cy = pRect->top + (pRect->bottom - pRect->top) / 2;

            // State 1 & 3 = Closed/Collapsed (Draw a solid right-facing triangle: >)
            if (iStateId == 1 || iStateId == 3) {
                POINT pts[3];
                pts[0] = { cx - 2, cy - 4 };
                pts[1] = { cx + 3, cy };
                pts[2] = { cx - 2, cy + 4 };
                Polygon(hdc, pts, 3);
            }
            // State 2 & 4 = Open/Expanded (Draw a solid down-facing triangle: v)
            else if (iStateId == 2 || iStateId == 4) {
                POINT pts[3];
                pts[0] = { cx - 4, cy - 2 };
                pts[1] = { cx + 4, cy - 2 };
                pts[2] = { cx, cy + 3 };
                Polygon(hdc, pts, 3);
            }

            // Clean up resources immediately to prevent GDI memory leaks
            SelectObject(hdc, hOldPen);
            SelectObject(hdc, hOldBrush);
            DeleteObject(hPen);
            DeleteObject(hBrush);
        }
        else {
            // For any other sub-parts (like control boundaries), paint it dark safely
            FillSolidRect(hdc, pRect, RGB(15, 15, 15));
        }

        return hr;
    }

    if (cls && wcscmp(cls, L"Tab") == 0) {
        FillSolidRect(hdc, pRect, RGB(20, 20, 20));
        return S_OK;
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
        RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE | RDW_ALLCHILDREN);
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

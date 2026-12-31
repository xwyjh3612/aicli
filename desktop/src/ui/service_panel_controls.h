#pragma once
#include "ui/overlay_scrollbar.h"
#include "ui/theme.h"
#include <windows.h>
namespace aicli::ui {
// Native EDIT with a parent-painted rounded frame; supports real multiline
// text.
void StyleServicePanelEdit(HWND edit, const ThemePalette &palette,
                           const wchar_t *placeholder = L"");
OverlayScrollMetrics ServicePanelScrollMetrics(HWND control, bool list = false);
void BindServicePanelScrollbar(HWND control, OverlayScrollbar &scrollbar,
                               const ThemePalette &palette, bool list = false);
void PaintServicePanelEdit(HWND edit, HDC dc, const ThemePalette &palette);
// Rounded owner-drawn buttons with buffered hover frames.
void StyleServicePanelButton(HWND button);
void PaintServicePanelButton(const DRAWITEMSTRUCT &item,
                             const ThemePalette &palette, HFONT font,
                             bool primary = false, bool danger = false,
                             bool active = false, bool sidebar = false);
} // namespace aicli::ui

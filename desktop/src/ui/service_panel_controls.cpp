#include "ui/service_panel_controls.h"
#include "ui/drawing_utils.h"
#include <algorithm>
#include <commctrl.h>
#include <string>
namespace aicli::ui {
namespace {
constexpr UINT_PTR kEdit = 0xA1C91, kButton = 0xA1C92;
constexpr UINT_PTR kScroll = 0xA1C93;
constexpr wchar_t kHover[] = L"AiCli.ServicePanel.Hover";
struct EditStyle {
  ThemePalette palette;
  std::wstring placeholder;
};
void InvalidateFrame(HWND edit) {
  auto parent = GetParent(edit);
  RECT rect{};
  GetWindowRect(edit, &rect);
  MapWindowPoints(HWND_DESKTOP, parent, reinterpret_cast<POINT *>(&rect), 2);
  InflateRect(&rect, 3, 3);
  InvalidateRect(parent, &rect, FALSE);
}
LRESULT CALLBACK EditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR,
                          DWORD_PTR data) {
  auto style = reinterpret_cast<EditStyle *>(data);
  if (m == WM_NCDESTROY) {
    auto result = DefSubclassProc(h, m, w, l);
    delete style;
    return result;
  }
  if ((m == WM_PAINT || m == WM_PRINTCLIENT) && GetWindowTextLengthW(h) == 0 &&
      !style->placeholder.empty()) {
    auto result = DefSubclassProc(h, m, w, l);
    HDC dc = m == WM_PRINTCLIENT ? reinterpret_cast<HDC>(w) : GetDC(h);
    RECT rect{};
    SendMessageW(h, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&rect));
    auto old = SelectObject(
        dc, reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, style->palette.muted);
    DrawTextW(dc, style->placeholder.c_str(), -1, &rect,
              DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, old);
    if (m != WM_PRINTCLIENT)
      ReleaseDC(h, dc);
    return result;
  }
  if (m == WM_SETFOCUS || m == WM_KILLFOCUS) {
    auto result = DefSubclassProc(h, m, w, l);
    InvalidateFrame(h);
    return result;
  }
  if (m == WM_SIZE || m == WM_SETFONT || m == WM_SETTEXT) {
    auto result = DefSubclassProc(h, m, w, l);
    RECT rect{};
    GetClientRect(h, &rect);
    const int inset = MulDiv(12, GetDpiForWindow(h), 96);
    InflateRect(&rect, -inset, -MulDiv(7, GetDpiForWindow(h), 96));
    rect.right -= MulDiv(4, GetDpiForWindow(h), 96);
    SendMessageW(h, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&rect));
    return result;
  }
  return DefSubclassProc(h, m, w, l);
}
LRESULT CALLBACK ScrollProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR,
                            DWORD_PTR data) {
  auto scrollbar = reinterpret_cast<OverlayScrollbar *>(data);
  auto result = DefSubclassProc(h, m, w, l);
  if (m == WM_NCDESTROY)
    scrollbar->Detach();
  else if (m == WM_SIZE)
    scrollbar->Layout();
  else if (m == WM_SETTEXT || m == WM_MOUSEWHEEL || m == WM_VSCROLL ||
           m == WM_KEYDOWN || m == EM_LINESCROLL || m == EM_SCROLLCARET ||
           m == LB_SETTOPINDEX || m == LB_ADDSTRING || m == LB_RESETCONTENT)
    scrollbar->Sync();
  return result;
}
LRESULT CALLBACK ButtonProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR,
                            DWORD_PTR) {
  // The owner draws the whole button into a buffer, including its corners.
  // A separate system erase before WM_DRAWITEM exposes a blank frame.
  if (m == WM_ERASEBKGND)
    return 1;
  if (m == WM_MOUSEMOVE) {
    if (!GetPropW(h, kHover)) {
      SetPropW(h, kHover, reinterpret_cast<HANDLE>(1));
      InvalidateRect(h, nullptr, FALSE);
    }
    TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, h, 0};
    TrackMouseEvent(&track);
  } else if (m == WM_MOUSELEAVE) {
    if (RemovePropW(h, kHover))
      InvalidateRect(h, nullptr, FALSE);
  } else if (m == WM_NCDESTROY) {
    RemovePropW(h, kHover);
  }
  return DefSubclassProc(h, m, w, l);
}
} // namespace
void StyleServicePanelEdit(HWND edit, const ThemePalette &palette,
                           const wchar_t *placeholder) {
  auto style = new EditStyle{palette, placeholder};
  if (!SetWindowSubclass(edit, EditProc, kEdit,
                         reinterpret_cast<DWORD_PTR>(style)))
    delete style;
}
OverlayScrollMetrics ServicePanelScrollMetrics(HWND h, bool list) {
  RECT rect{};
  GetClientRect(h, &rect);
  if (list) {
    const int row =
        std::max(1, static_cast<int>(SendMessageW(h, LB_GETITEMHEIGHT, 0, 0)));
    return {std::max(0, static_cast<int>(SendMessageW(h, LB_GETCOUNT, 0, 0))),
            std::max(1, static_cast<int>(rect.bottom) / row),
            static_cast<int>(SendMessageW(h, LB_GETTOPINDEX, 0, 0))};
  }
  SendMessageW(h, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&rect));
  auto dc = GetDC(h);
  auto old = SelectObject(
      dc, reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0)));
  TEXTMETRICW metrics{};
  GetTextMetricsW(dc, &metrics);
  SelectObject(dc, old);
  ReleaseDC(h, dc);
  return {static_cast<int>(SendMessageW(h, EM_GETLINECOUNT, 0, 0)),
          std::max(1, static_cast<int>(rect.bottom - rect.top) /
                          std::max(1, static_cast<int>(metrics.tmHeight))),
          static_cast<int>(SendMessageW(h, EM_GETFIRSTVISIBLELINE, 0, 0))};
}
void BindServicePanelScrollbar(HWND control, OverlayScrollbar &scrollbar,
                               const ThemePalette &palette, bool list) {
  scrollbar.Attach(
      control,
      [control, list] { return ServicePanelScrollMetrics(control, list); },
      [control, list](int position) {
        if (list)
          SendMessageW(control, LB_SETTOPINDEX, position, 0);
        else
          SendMessageW(control, EM_LINESCROLL, 0,
                       position -
                           SendMessageW(control, EM_GETFIRSTVISIBLELINE, 0, 0));
      });
  scrollbar.SetTheme(palette, list ? palette.surface : palette.field);
  SetWindowSubclass(control, ScrollProc, kScroll,
                    reinterpret_cast<DWORD_PTR>(&scrollbar));
}
void PaintServicePanelEdit(HWND edit, HDC dc, const ThemePalette &p) {
  if (!IsWindowVisible(edit))
    return;
  RECT r{};
  GetWindowRect(edit, &r);
  MapWindowPoints(HWND_DESKTOP, GetParent(edit), reinterpret_cast<POINT *>(&r),
                  2);
  InflateRect(&r, 2, 2);
  DrawSmoothRoundedRect(dc, r, 6.0f * GetDpiForWindow(edit) / 96, p.field,
                        GetFocus() == edit ? p.accent : p.border, 1);
}
void StyleServicePanelButton(HWND button) {
  SetWindowSubclass(button, ButtonProc, kButton, 0);
}
void PaintServicePanelButton(const DRAWITEMSTRUCT &item, const ThemePalette &p,
                             HFONT font, bool primary, bool danger, bool active,
                             bool sidebar) {
  BufferedWindowPaint buffer(item.hDC, item.rcItem, item.rcItem);
  auto dc = buffer.dc();
  auto background = CreateSolidBrush(sidebar ? p.surface : p.panel);
  FillRect(dc, &item.rcItem, background);
  DeleteObject(background);
  const bool disabled = (item.itemState & ODS_DISABLED) != 0,
             down = (item.itemState & ODS_SELECTED) != 0;
  const bool hovered = GetPropW(item.hwndItem, kHover) != nullptr;
  COLORREF fill = primary ? p.accent_strong : active ? p.selection : p.surface;
  if (hovered || down)
    fill = primary ? p.accent : down ? p.pressed : p.hover;
  if (disabled)
    fill = p.surface;
  RECT rect = item.rcItem;
  InflateRect(&rect, -1, -1);
  DrawSmoothRoundedRect(dc, rect, 7.0f * GetDpiForWindow(item.hwndItem) / 96,
                        fill, fill, 0);
  SetBkMode(dc, TRANSPARENT);
  SelectObject(dc, font);
  SetTextColor(dc, disabled  ? p.muted
                   : primary ? RGB(255, 255, 255)
                   : danger  ? p.danger
                   : active  ? p.accent
                             : p.text);
  wchar_t text[256]{};
  GetWindowTextW(item.hwndItem, text, 256);
  DrawTextW(dc, text, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
    InflateRect(&rect, -4, -4);
    DrawFocusRect(dc, &rect);
  }
}
} // namespace aicli::ui

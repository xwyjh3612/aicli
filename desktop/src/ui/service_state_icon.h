#pragma once
#include "ui/drawing_utils.h"
#include <string_view>
namespace aicli::ui {
enum class ServiceStateIcon { Start, Loading, Restart };
inline ServiceStateIcon ServiceIconForState(std::string_view state,
                                            bool pending, bool restarting) {
  if (pending || restarting || state == "starting" || state == "stopping")
    return ServiceStateIcon::Loading;
  return state == "running" || state == "unready" || state == "stop_failed"
             ? ServiceStateIcon::Restart
             : ServiceStateIcon::Start;
}
inline void DrawServiceStateIcon(HDC dc, RECT bounds, ServiceStateIcon icon,
                                 COLORREF color, float angle) {
  Gdiplus::Graphics graphics(dc);
  graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  const float size = static_cast<float>(bounds.bottom - bounds.top) * .54f;
  const float x = (bounds.left + bounds.right - size) / 2.f,
              y = (bounds.top + bounds.bottom - size) / 2.f;
  Gdiplus::SolidBrush brush(SmoothColor(color));
  if (icon == ServiceStateIcon::Start) {
    Gdiplus::PointF triangle[]{{x + size * .25f, y + size * .12f},
                               {x + size * .83f, y + size * .5f},
                               {x + size * .25f, y + size * .88f}};
    graphics.FillPolygon(&brush, triangle, 3);
    return;
  }
  Gdiplus::Pen pen(SmoothColor(color), size * .11f);
  pen.SetStartCap(Gdiplus::LineCapRound);
  pen.SetEndCap(Gdiplus::LineCapRound);
  const float inset = size * .14f, diameter = size - inset * 2;
  if (icon == ServiceStateIcon::Loading) {
    Gdiplus::Pen track(SmoothColor(color, 55), size * .11f);
    graphics.DrawEllipse(&track, x + inset, y + inset, diameter, diameter);
    graphics.DrawArc(&pen, x + inset, y + inset, diameter, diameter, angle,
                     100.f);
  } else {
    graphics.DrawArc(&pen, x + inset, y + inset, diameter, diameter, -60.f,
                     300.f);
    Gdiplus::PointF arrow[]{{x + size * .32f, y + size * .18f},
                            {x + size * .09f, y + size * .19f},
                            {x + size * .21f, y + size * .37f}};
    graphics.FillPolygon(&brush, arrow, 3);
  }
}
} // namespace aicli::ui

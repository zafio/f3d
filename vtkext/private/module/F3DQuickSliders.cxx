#include "F3DQuickSliders.h"

#include <vtkOpenGLRenderWindow.h>

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <sstream>

namespace
{
enum class SliderMode
{
  NONE = 0,
  LINE_WIDTH,
  COLORS
};

std::string FormatFloat(float v)
{
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(3) << v;
  return oss.str();
}

std::string FormatGrayColorCommand(const char* optionName, float v)
{
  const float c = std::clamp(v, 0.0f, 1.0f);
  const std::string s = FormatFloat(c);
  return std::string("set ") + optionName + " " + s + "," + s + "," + s;
}

void DrawGraySwatch(float v, float size)
{
  const float c = std::clamp(v, 0.0f, 1.0f);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const ImVec2 pMax(p.x + size, p.y + size);
  dl->AddRectFilled(p, pMax, ImGui::GetColorU32(ImVec4(c, c, c, 1.0f)), 3.0f);
  dl->AddRect(p, pMax, ImGui::GetColorU32(ImVec4(0.65f, 0.65f, 0.65f, 0.85f)), 3.0f, 0, 1.0f);
  ImGui::Dummy(ImVec2(size, size));
}
}

struct F3DQuickSliders::Internals
{
  SliderMode Mode = SliderMode::NONE;

  float LineWidth = 1.0f;
  float BackgroundValue = 0.2f;
  float EdgeColorValue = 0.0f;

  bool DraggingLineWidth = false;
  bool DraggingBackground = false;
  bool DraggingEdgeColor = false;
};

//----------------------------------------------------------------------------
F3DQuickSliders::F3DQuickSliders()
  : Pimpl(std::make_unique<Internals>())
{
}

//----------------------------------------------------------------------------
F3DQuickSliders::~F3DQuickSliders() = default;

//----------------------------------------------------------------------------
void F3DQuickSliders::ToggleLineWidth()
{
  this->Pimpl->Mode =
    (this->Pimpl->Mode == SliderMode::LINE_WIDTH) ? SliderMode::NONE : SliderMode::LINE_WIDTH;
}

//----------------------------------------------------------------------------
void F3DQuickSliders::ToggleColors()
{
  this->Pimpl->Mode =
    (this->Pimpl->Mode == SliderMode::COLORS) ? SliderMode::NONE : SliderMode::COLORS;
}

//----------------------------------------------------------------------------
void F3DQuickSliders::SetValues(double lineWidth, double backgroundValue, double edgeColorValue)
{
  if (!this->Pimpl->DraggingLineWidth)
  {
    this->Pimpl->LineWidth = std::clamp(static_cast<float>(lineWidth), 0.0f, 10.0f);
  }
  if (!this->Pimpl->DraggingBackground)
  {
    this->Pimpl->BackgroundValue = std::clamp(static_cast<float>(backgroundValue), 0.0f, 1.0f);
  }
  if (!this->Pimpl->DraggingEdgeColor)
  {
    this->Pimpl->EdgeColorValue = std::clamp(static_cast<float>(edgeColorValue), 0.0f, 1.0f);
  }
}

//----------------------------------------------------------------------------
bool F3DQuickSliders::IsOpen() const
{
  return this->Pimpl->Mode != SliderMode::NONE;
}

//----------------------------------------------------------------------------
std::string F3DQuickSliders::Render(vtkOpenGLRenderWindow* renWin, const double backdropColor[3],
  double backdropOpacity, double fontScale, float leftOccupiedWidth, float rightOccupiedWidth)
{
  std::string queuedCommand;

  if (this->Pimpl->Mode == SliderMode::NONE || !renWin || renWin->GetOffScreenRendering())
  {
    this->Pimpl->DraggingLineWidth = false;
    this->Pimpl->DraggingBackground = false;
    this->Pimpl->DraggingEdgeColor = false;
    return queuedCommand;
  }

  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  if (!viewport || viewport->WorkSize.x < 180.0f || viewport->WorkSize.y < 120.0f)
  {
    return queuedCommand;
  }

  const float scale = std::max(0.75f, static_cast<float>(fontScale));
  const float availW =
    std::max(220.0f, viewport->WorkSize.x - leftOccupiedWidth - rightOccupiedWidth - 24.0f);
  const float desiredW = (this->Pimpl->Mode == SliderMode::LINE_WIDTH) ? 380.0f * scale
                                                                       : 430.0f * scale;
  const float winW = std::min(desiredW, availW);
  const float winX =
    leftOccupiedWidth + std::max(12.0f, (viewport->WorkSize.x - leftOccupiedWidth - rightOccupiedWidth - winW) * 0.5f);
  const float bottomMargin = 28.0f * scale;

  ImGui::SetNextWindowPos(
    ImVec2(winX, viewport->WorkSize.y - bottomMargin), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
  ImGui::SetNextWindowSize(ImVec2(winW, 0.0f), ImGuiCond_Always);

  const float bgAlpha = std::clamp(static_cast<float>(backdropOpacity) + 0.12f, 0.78f, 0.96f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg,
    ImVec4(static_cast<float>(backdropColor[0]), static_cast<float>(backdropColor[1]),
      static_cast<float>(backdropColor[2]), bgAlpha));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.45f, 0.62f, 0.85f, 0.70f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.2f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 10.0f * scale));

  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;

  if (ImGui::Begin("##F3DQuickSliders", nullptr, flags))
  {
    const float closeBtnW = 24.0f * scale;
    const float resetBtnW = 48.0f * scale;

    if (this->Pimpl->Mode == SliderMode::LINE_WIDTH)
    {
      ImGui::TextUnformatted("Line Width (Ctrl+E)");
      ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - closeBtnW);
      if (ImGui::SmallButton("X##CloseLineWidth"))
      {
        this->Pimpl->Mode = SliderMode::NONE;
      }

      ImGui::Spacing();
      const float sliderW = std::max(80.0f, ImGui::GetContentRegionAvail().x - resetBtnW - 8.0f);
      ImGui::SetNextItemWidth(sliderW);
      if (ImGui::SliderFloat("##LineWidthSlider", &this->Pimpl->LineWidth, 0.0f, 10.0f, "%.2f px"))
      {
        queuedCommand = "set render.line_width " + FormatFloat(this->Pimpl->LineWidth);
      }
      this->Pimpl->DraggingLineWidth = ImGui::IsItemActive();

      ImGui::SameLine();
      if (ImGui::Button("Reset##LineWidth", ImVec2(resetBtnW, 0.0f)))
      {
        this->Pimpl->LineWidth = 1.0f;
        queuedCommand = "set render.line_width 1.0";
      }
      this->Pimpl->DraggingBackground = false;
      this->Pimpl->DraggingEdgeColor = false;
    }
    else if (this->Pimpl->Mode == SliderMode::COLORS)
    {
      ImGui::TextUnformatted("Background & Edge Color (Ctrl+B)");
      ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - closeBtnW);
      if (ImGui::SmallButton("X##CloseColors"))
      {
        this->Pimpl->Mode = SliderMode::NONE;
      }

      ImGui::Spacing();
      const float labelW = 84.0f * scale;
      const float swatchSz = ImGui::GetFrameHeight();
      const float sliderW =
        std::max(80.0f, ImGui::GetContentRegionAvail().x - labelW - swatchSz - resetBtnW - 24.0f);

      // Row 1: Background Value (Black -> White)
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted("Background");
      ImGui::SameLine(labelW);
      DrawGraySwatch(this->Pimpl->BackgroundValue, swatchSz);
      ImGui::SameLine();
      ImGui::SetNextItemWidth(sliderW);
      if (ImGui::SliderFloat(
            "##BgValueSlider", &this->Pimpl->BackgroundValue, 0.0f, 1.0f, "%.2f"))
      {
        queuedCommand = FormatGrayColorCommand("render.background.color", this->Pimpl->BackgroundValue);
      }
      this->Pimpl->DraggingBackground = ImGui::IsItemActive();
      ImGui::SameLine();
      if (ImGui::Button("Reset##Bg", ImVec2(resetBtnW, 0.0f)))
      {
        this->Pimpl->BackgroundValue = 0.2f;
        queuedCommand = FormatGrayColorCommand("render.background.color", 0.2f);
      }

      // Row 2: Edge Color (Black -> White)
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted("Edge Color");
      ImGui::SameLine(labelW);
      DrawGraySwatch(this->Pimpl->EdgeColorValue, swatchSz);
      ImGui::SameLine();
      ImGui::SetNextItemWidth(sliderW);
      if (ImGui::SliderFloat(
            "##EdgeColorSlider", &this->Pimpl->EdgeColorValue, 0.0f, 1.0f, "%.2f"))
      {
        queuedCommand = FormatGrayColorCommand("render.edge_color", this->Pimpl->EdgeColorValue);
      }
      this->Pimpl->DraggingEdgeColor = ImGui::IsItemActive();
      ImGui::SameLine();
      if (ImGui::Button("Reset##Edge", ImVec2(resetBtnW, 0.0f)))
      {
        this->Pimpl->EdgeColorValue = 0.0f;
        queuedCommand = FormatGrayColorCommand("render.edge_color", 0.0f);
      }

      this->Pimpl->DraggingLineWidth = false;
    }
  }
  ImGui::End();

  ImGui::PopStyleVar(3);
  ImGui::PopStyleColor(2);

  return queuedCommand;
}

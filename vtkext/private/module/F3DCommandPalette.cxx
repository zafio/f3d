#include "F3DCommandPalette.h"

#include "F3DStyle.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace
{
std::string ToLowerAscii(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(),
    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

bool MatchesAllTokens(const std::string& haystackLower, const std::vector<std::string>& tokens)
{
  for (const std::string& tok : tokens)
  {
    if (!tok.empty() && haystackLower.find(tok) == std::string::npos)
    {
      return false;
    }
  }
  return true;
}

std::vector<std::string> SplitLowerTokens(const std::string& query)
{
  std::vector<std::string> out;
  std::istringstream iss(ToLowerAscii(query));
  std::string tok;
  while (iss >> tok)
  {
    out.push_back(std::move(tok));
  }
  return out;
}

struct KeyMapEntry
{
  ImGuiKey Key;
  const char* F3DName;
};

std::string CapturePressedHotkey()
{
  static constexpr KeyMapEntry kKeys[] = {
    { ImGuiKey_A, "A" }, { ImGuiKey_B, "B" }, { ImGuiKey_C, "C" }, { ImGuiKey_D, "D" },
    { ImGuiKey_E, "E" }, { ImGuiKey_F, "F" }, { ImGuiKey_G, "G" }, { ImGuiKey_H, "H" },
    { ImGuiKey_I, "I" }, { ImGuiKey_J, "J" }, { ImGuiKey_K, "K" }, { ImGuiKey_L, "L" },
    { ImGuiKey_M, "M" }, { ImGuiKey_N, "N" }, { ImGuiKey_O, "O" }, { ImGuiKey_P, "P" },
    { ImGuiKey_Q, "Q" }, { ImGuiKey_R, "R" }, { ImGuiKey_S, "S" }, { ImGuiKey_T, "T" },
    { ImGuiKey_U, "U" }, { ImGuiKey_V, "V" }, { ImGuiKey_W, "W" }, { ImGuiKey_X, "X" },
    { ImGuiKey_Y, "Y" }, { ImGuiKey_Z, "Z" },
    { ImGuiKey_0, "0" }, { ImGuiKey_1, "1" }, { ImGuiKey_2, "2" }, { ImGuiKey_3, "3" },
    { ImGuiKey_4, "4" }, { ImGuiKey_5, "5" }, { ImGuiKey_6, "6" }, { ImGuiKey_7, "7" },
    { ImGuiKey_8, "8" }, { ImGuiKey_9, "9" },
    { ImGuiKey_F1, "F1" }, { ImGuiKey_F2, "F2" }, { ImGuiKey_F3, "F3" }, { ImGuiKey_F4, "F4" },
    { ImGuiKey_F5, "F5" }, { ImGuiKey_F6, "F6" }, { ImGuiKey_F7, "F7" }, { ImGuiKey_F8, "F8" },
    { ImGuiKey_F9, "F9" }, { ImGuiKey_F10, "F10" }, { ImGuiKey_F11, "F11" },
    { ImGuiKey_F12, "F12" },
    { ImGuiKey_Space, "Space" }, { ImGuiKey_Enter, "Return" }, { ImGuiKey_Tab, "Tab" },
    { ImGuiKey_Delete, "Delete" }, { ImGuiKey_Backspace, "BackSpace" },
    { ImGuiKey_Insert, "Insert" }, { ImGuiKey_Home, "Home" }, { ImGuiKey_End, "End" },
    { ImGuiKey_PageUp, "Prior" }, { ImGuiKey_PageDown, "Next" },
    { ImGuiKey_UpArrow, "Up" }, { ImGuiKey_DownArrow, "Down" },
    { ImGuiKey_LeftArrow, "Left" }, { ImGuiKey_RightArrow, "Right" },
    { ImGuiKey_Minus, "Minus" }, { ImGuiKey_Equal, "Equal" },
    { ImGuiKey_LeftBracket, "Bracketleft" }, { ImGuiKey_RightBracket, "Bracketright" },
    { ImGuiKey_Semicolon, "Semicolon" }, { ImGuiKey_Apostrophe, "Apostrophe" },
    { ImGuiKey_Comma, "Comma" }, { ImGuiKey_Period, "Period" },
    { ImGuiKey_Slash, "Slash" }, { ImGuiKey_Backslash, "Backslash" },
    { ImGuiKey_GraveAccent, "Grave" },
    { ImGuiKey_Keypad0, "KP_0" }, { ImGuiKey_Keypad1, "KP_1" }, { ImGuiKey_Keypad2, "KP_2" },
    { ImGuiKey_Keypad3, "KP_3" }, { ImGuiKey_Keypad4, "KP_4" }, { ImGuiKey_Keypad5, "KP_5" },
    { ImGuiKey_Keypad6, "KP_6" }, { ImGuiKey_Keypad7, "KP_7" }, { ImGuiKey_Keypad8, "KP_8" },
    { ImGuiKey_Keypad9, "KP_9" },
  };

  const ImGuiIO& io = ImGui::GetIO();
  for (const auto& entry : kKeys)
  {
    if (ImGui::IsKeyPressed(entry.Key, false))
    {
      std::string prefix;
      if (io.KeyCtrl && io.KeyShift)
      {
        prefix = "Ctrl+Shift+";
      }
      else if (io.KeyCtrl)
      {
        prefix = "Ctrl+";
      }
      else if (io.KeyShift)
      {
        prefix = "Shift+";
      }
      return prefix + entry.F3DName;
    }
  }
  return {};
}
}

struct F3DCommandPalette::Internals
{
  bool Open = false;
  bool FocusSearchNextFrame = false;
  bool FocusCustomCmdNextFrame = false;
  bool CapturingKey = false;
  std::string CaptureTargetCommand;
  std::string StatusMessage;
  std::array<char, 256> SearchInput = {};
  std::array<char, 512> CustomCmdInput = {};
  std::vector<vtkF3DUIActor::CommandPaletteEntry> Entries;
};

//----------------------------------------------------------------------------
F3DCommandPalette::F3DCommandPalette()
  : Pimpl(std::make_unique<Internals>())
{
}

//----------------------------------------------------------------------------
F3DCommandPalette::~F3DCommandPalette() = default;

//----------------------------------------------------------------------------
void F3DCommandPalette::SetEntries(
  const std::vector<vtkF3DUIActor::CommandPaletteEntry>& entries)
{
  this->Pimpl->Entries = entries;
}

//----------------------------------------------------------------------------
bool F3DCommandPalette::IsOpen() const
{
  return this->Pimpl->Open;
}

//----------------------------------------------------------------------------
std::string F3DCommandPalette::Render(
  const double backdropColor[3], double backdropOpacity, double fontScale)
{
  std::string queuedCommand;
  const ImGuiIO& io = ImGui::GetIO();

  // Ctrl+H toggles the central Command Palette & Hotkey editor
  if (!this->Pimpl->CapturingKey && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_H, false))
  {
    this->Pimpl->Open = !this->Pimpl->Open;
    if (this->Pimpl->Open)
    {
      this->Pimpl->FocusSearchNextFrame = true;
      this->Pimpl->StatusMessage.clear();
    }
    else
    {
      this->Pimpl->CapturingKey = false;
      this->Pimpl->CaptureTargetCommand.clear();
    }
  }

  if (!this->Pimpl->Open)
  {
    return queuedCommand;
  }

  // Capture all keyboard input while open so Esc and captured hotkeys don't leak to VTK
  ImGui::SetNextFrameWantCaptureKeyboard(true);

  if (this->Pimpl->CapturingKey)
  {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
      this->Pimpl->CapturingKey = false;
      this->Pimpl->CaptureTargetCommand.clear();
      this->Pimpl->StatusMessage = "Hotkey capture cancelled.";
    }
    else
    {
      const std::string captured = CapturePressedHotkey();
      if (!captured.empty())
      {
        if (captured == "Ctrl+H")
        {
          this->Pimpl->StatusMessage = "Ctrl+H is reserved for the Command Palette.";
        }
        else if (!this->Pimpl->CaptureTargetCommand.empty())
        {
          queuedCommand = "bind " + captured + " " + this->Pimpl->CaptureTargetCommand;
          this->Pimpl->StatusMessage =
            "Bound " + captured + " -> " + this->Pimpl->CaptureTargetCommand;
        }
        this->Pimpl->CapturingKey = false;
        this->Pimpl->CaptureTargetCommand.clear();
      }
    }
  }
  else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
  {
    this->Pimpl->Open = false;
    return queuedCommand;
  }

  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  if (!viewport || viewport->WorkSize.x < 160.f || viewport->WorkSize.y < 160.f)
  {
    return queuedCommand;
  }

  // Dimmed full-viewport backdrop behind the central panel
  ImDrawList* bgDraw = ImGui::GetBackgroundDrawList();
  if (bgDraw)
  {
    bgDraw->AddRectFilled(
      viewport->WorkPos,
      ImVec2(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y),
      IM_COL32(0, 0, 0, 125));
  }

  const float scale = static_cast<float>(fontScale);
  const float winW = std::min(780.f * scale, viewport->WorkSize.x - 48.f);
  const float winH = std::min(540.f * scale, viewport->WorkSize.y - 48.f);
  const ImVec2 center = viewport->GetWorkCenter();
  ImGui::SetNextWindowPos(
    ImVec2(center.x - winW * 0.5f, center.y - winH * 0.5f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);

  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.f, 12.f));
  ImGui::PushStyleColor(ImGuiCol_WindowBg,
    ImVec4(static_cast<float>(backdropColor[0]), static_cast<float>(backdropColor[1]),
      static_cast<float>(backdropColor[2]), static_cast<float>(std::max(backdropOpacity, 0.94))));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.38f, 0.42f, 0.52f, 0.85f));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.15f, 0.16f, 0.20f, 0.95f));
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.22f, 0.24f, 0.30f, 0.95f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.32f, 0.36f, 0.46f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, F3DStyle::imgui::GetHighlightColor());

  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

  if (ImGui::Begin("Command Palette & Hotkeys##F3D", nullptr, flags))
  {
    // Header row
    ImGui::TextUnformatted("Command Palette & Hotkeys (Ctrl+H)");
    ImGui::SameLine();
    const float closeW = ImGui::CalcTextSize("Close (Esc)").x + ImGui::GetStyle().FramePadding.x * 2.f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - closeW);
    if (ImGui::Button("Close (Esc)"))
    {
      this->Pimpl->Open = false;
      this->Pimpl->CapturingKey = false;
      this->Pimpl->CaptureTargetCommand.clear();
    }

    // Search box
    ImGui::SetNextItemWidth(-1.f);
    if (this->Pimpl->FocusSearchNextFrame)
    {
      ImGui::SetKeyboardFocusHere();
      this->Pimpl->FocusSearchNextFrame = false;
    }
    ImGui::InputTextWithHint("##CmdSearch",
      "Search all commands, options, descriptions, or hotkeys...",
      this->Pimpl->SearchInput.data(), this->Pimpl->SearchInput.size());

    if (this->Pimpl->CapturingKey)
    {
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.82f, 0.32f, 1.0f));
      ImGui::Text("Press any key combo to bind to \"%s\" (Esc to cancel)...",
        this->Pimpl->CaptureTargetCommand.c_str());
      ImGui::PopStyleColor();
    }
    else if (!this->Pimpl->StatusMessage.empty())
    {
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.88f, 0.62f, 1.0f));
      ImGui::TextUnformatted(this->Pimpl->StatusMessage.c_str());
      ImGui::PopStyleColor();
    }
    else
    {
      ImGui::TextDisabled(
        "Click Run to execute, Bind to assign a hotkey, or edit custom commands below.");
    }

    ImGui::Separator();

    // Scrollable commands table
    const float bottomReserve = ImGui::GetFrameHeightWithSpacing() * 2.3f + 10.f;
    const auto tokens = SplitLowerTokens(this->Pimpl->SearchInput.data());

    const ImGuiTableFlags tableFlags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
      ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##CommandsTable", 4, tableFlags, ImVec2(0.f, -bottomReserve)))
    {
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableSetupColumn("Command", ImGuiTableColumnFlags_WidthStretch, 0.34f);
      ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 0.34f);
      ImGui::TableSetupColumn("Hotkey", ImGuiTableColumnFlags_WidthFixed, 108.f * scale);
      ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 134.f * scale);
      ImGui::TableHeadersRow();

      for (size_t i = 0; i < this->Pimpl->Entries.size(); ++i)
      {
        const auto& e = this->Pimpl->Entries[i];
        if (!tokens.empty())
        {
          const std::string haystack =
            ToLowerAscii(e.Command + " " + e.Usage + " " + e.Description + " " + e.Group + " " +
              e.CurrentBind);
          if (!MatchesAllTokens(haystack, tokens))
          {
            continue;
          }
        }

        ImGui::TableNextRow();
        ImGui::PushID(static_cast<int>(i));

        // Col 0: Command + Group
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(e.Command.c_str());
        if (!e.Group.empty())
        {
          ImGui::SameLine();
          ImGui::TextDisabled("[%s]", e.Group.c_str());
        }
        if (ImGui::IsItemHovered() && !e.Usage.empty())
        {
          ImGui::SetTooltip("Usage: %s", e.Usage.c_str());
        }

        // Col 1: Description
        ImGui::TableSetColumnIndex(1);
        const std::string& desc = !e.Description.empty() ? e.Description : e.Usage;
        ImGui::TextWrapped("%s", desc.c_str());

        // Col 2: Current hotkey
        ImGui::TableSetColumnIndex(2);
        if (!e.CurrentBind.empty())
        {
          ImGui::TextUnformatted(e.CurrentBind.c_str());
        }
        else
        {
          ImGui::TextDisabled("-");
        }

        // Col 3: Run / Bind / Unbind
        ImGui::TableSetColumnIndex(3);
        if (ImGui::SmallButton("Run"))
        {
          if (e.HasArgsPlaceholder)
          {
            std::snprintf(this->Pimpl->CustomCmdInput.data(), this->Pimpl->CustomCmdInput.size(),
              "%s ", e.Command.c_str());
            this->Pimpl->FocusCustomCmdNextFrame = true;
            this->Pimpl->StatusMessage = "Enter arguments below and press Run or Bind.";
          }
          else
          {
            queuedCommand = e.Command;
            this->Pimpl->Open = false;
          }
        }
        ImGui::SameLine();
        const bool isRowCapturing =
          this->Pimpl->CapturingKey && this->Pimpl->CaptureTargetCommand == e.Command;
        if (ImGui::SmallButton(isRowCapturing ? "Key..." : "Bind"))
        {
          if (e.HasArgsPlaceholder)
          {
            std::snprintf(this->Pimpl->CustomCmdInput.data(), this->Pimpl->CustomCmdInput.size(),
              "%s ", e.Command.c_str());
            this->Pimpl->FocusCustomCmdNextFrame = true;
            this->Pimpl->StatusMessage = "Add arguments below, then click Bind Key.";
          }
          else
          {
            this->Pimpl->CapturingKey = true;
            this->Pimpl->CaptureTargetCommand = e.Command;
            this->Pimpl->StatusMessage.clear();
          }
        }
        if (!e.CurrentBind.empty())
        {
          ImGui::SameLine();
          if (ImGui::SmallButton("X"))
          {
            queuedCommand = "unbind " + e.CurrentBind;
            this->Pimpl->StatusMessage = "Removed hotkey " + e.CurrentBind;
          }
          if (ImGui::IsItemHovered())
          {
            ImGui::SetTooltip("Remove hotkey %s", e.CurrentBind.c_str());
          }
        }

        ImGui::PopID();
      }

      ImGui::EndTable();
    }

    // Bottom custom command + hotkey bar
    ImGui::Separator();
    ImGui::TextDisabled("Custom Command & Hotkey:");
    const float btnRunW = ImGui::CalcTextSize("Run").x + ImGui::GetStyle().FramePadding.x * 2.f;
    const float btnBindW =
      ImGui::CalcTextSize("Bind Key").x + ImGui::GetStyle().FramePadding.x * 2.f;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(std::max(100.f, ImGui::GetContentRegionAvail().x - btnRunW - btnBindW - spacing * 2.f));
    if (this->Pimpl->FocusCustomCmdNextFrame)
    {
      ImGui::SetKeyboardFocusHere();
      this->Pimpl->FocusCustomCmdNextFrame = false;
    }
    const bool submitted = ImGui::InputTextWithHint("##CustomCmd",
      "e.g. toggle render.show_edges  or  set render.background.color 0.1,0.1,0.1",
      this->Pimpl->CustomCmdInput.data(), this->Pimpl->CustomCmdInput.size(),
      ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Run##Custom") || submitted)
    {
      const std::string cmd(this->Pimpl->CustomCmdInput.data());
      if (!cmd.empty())
      {
        queuedCommand = cmd;
        this->Pimpl->Open = false;
      }
    }
    ImGui::SameLine();
    if (ImGui::Button("Bind Key##Custom"))
    {
      const std::string cmd(this->Pimpl->CustomCmdInput.data());
      if (!cmd.empty())
      {
        this->Pimpl->CapturingKey = true;
        this->Pimpl->CaptureTargetCommand = cmd;
        this->Pimpl->StatusMessage.clear();
      }
      else
      {
        this->Pimpl->StatusMessage = "Type a command first, then click Bind Key.";
      }
    }
  }
  ImGui::End();

  ImGui::PopStyleColor(6);
  ImGui::PopStyleVar(2);

  return queuedCommand;
}

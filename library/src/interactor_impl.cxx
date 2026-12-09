#include "interactor_impl.h"

#include "animation_impl.h"
#include "engine.h"
#include "log.h"
#include "scene_impl.h"
#include "statefile.h"
#include "utils.h"
#include "window_impl.h"

#include "F3DBlenderBridge.h"
#include "vtkF3DConsoleOutputWindow.h"

#if F3D_MODULE_UI
#include "vtkF3DImguiConsole.h"
#endif

#include "vtkF3DInteractorEventRecorder.h"
#include "vtkF3DInteractorStyle.h"
#include "vtkF3DRenderer.h"
#include "vtkF3DUIActor.h"
#include "vtkF3DUIObserver.h"
#include "vtkF3DUserEvents.h"

#include <vtkCallbackCommand.h>
#include <vtkCellPicker.h>
#include <vtkGenericRenderWindowInteractor.h>
#include <vtkMath.h>
#include <vtkMatrix3x3.h>
#include <vtkNew.h>
#include <vtkPicker.h>
#include <vtkPointPicker.h>
#include <vtkRenderWindow.h>
#include <vtkRenderWindowInteractor.h>
#include <vtkRendererCollection.h>
#include <vtkStringArray.h>
#include <vtkVersion.h>
#include <vtksys/SystemTools.hxx>

#ifdef F3D_MODULE_OPENXR
#include <vtkOpenXRRenderWindow.h>
#include <vtkOpenXRRenderWindowInteractor.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifdef ERROR
#undef ERROR
#endif
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#ifdef DELETE
#undef DELETE
#endif
#include <mutex>
#include <unordered_map>
#endif
#include <numeric>
#include <regex>
#include <vector>

#include "camera.h"

namespace fs = std::filesystem;

namespace
{
fs::path GetCustomHotkeysFilePath()
{
  fs::path base;
  std::string val;
#ifdef _WIN32
  if (vtksys::SystemTools::GetEnv("LOCALAPPDATA", val) && !val.empty())
  {
    base = fs::path(val) / "f3d";
  }
#else
  if (vtksys::SystemTools::GetEnv("XDG_CONFIG_HOME", val) && !val.empty())
  {
    base = fs::path(val) / "f3d";
  }
  else if (vtksys::SystemTools::GetEnv("HOME", val) && !val.empty())
  {
    base = fs::path(val) / ".config" / "f3d";
  }
#endif
  if (base.empty())
  {
    std::error_code ec;
    base = fs::temp_directory_path(ec) / "f3d_config";
  }
  return base / "custom_hotkeys.txt";
}

fs::path GetPinnedHDRIsFilePath()
{
  return GetCustomHotkeysFilePath().parent_path() / "pinned_hdris.txt";
}

std::string NormalizeHdriKey(const std::string& pathStr)
{
  std::string out = pathStr;
  for (char& c : out)
  {
    if (c == '\\')
    {
      c = '/';
    }
#ifdef _WIN32
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  }
  while (out.size() > 1 && out.back() == '/')
  {
    out.pop_back();
  }
  return out;
}

fs::path HdriPathFromUtf8(const std::string& utf8)
{
  return fs::path(std::u8string_view(
    reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string HdriPathToUtf8(const fs::path& p)
{
  const auto u8 = p.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::vector<std::string> LoadPinnedHDRIsFile()
{
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;
  std::ifstream in(GetPinnedHDRIsFilePath());
  if (!in.is_open())
  {
    return out;
  }
  std::string line;
  while (std::getline(in, line))
  {
    if (!line.empty() && line.back() == '\r')
    {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#')
    {
      continue;
    }
    std::error_code ec;
    if (!fs::is_regular_file(HdriPathFromUtf8(line), ec))
    {
      continue;
    }
    const std::string key = NormalizeHdriKey(line);
    if (seen.insert(key).second)
    {
      out.push_back(line);
    }
  }
  return out;
}

void SavePinnedHDRIsFile(const std::vector<std::string>& paths)
{
  const fs::path p = GetPinnedHDRIsFilePath();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream out(p, std::ios::trunc);
  if (!out.is_open())
  {
    return;
  }
  out << "# F3D pinned HDRIs (managed by File Browser pin button)\n";
  for (const std::string& item : paths)
  {
    out << item << "\n";
  }
}

// Maps formatted bind string -> command string (empty command string means explicitly unbound)
std::map<std::string, std::string> LoadCustomHotkeysFile()
{
  std::map<std::string, std::string> entries;
  std::ifstream in(GetCustomHotkeysFilePath());
  if (!in.is_open())
  {
    return entries;
  }
  std::string line;
  while (std::getline(in, line))
  {
    if (!line.empty() && line.back() == '\r')
    {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#')
    {
      continue;
    }
    const size_t t1 = line.find('\t');
    if (t1 == std::string::npos)
    {
      continue;
    }
    const std::string kind = line.substr(0, t1);
    const std::string rest = line.substr(t1 + 1);
    if (kind == "unbind" && !rest.empty())
    {
      entries[rest] = "";
    }
    else if (kind == "bind")
    {
      const size_t t2 = rest.find('\t');
      if (t2 != std::string::npos)
      {
        const std::string key = rest.substr(0, t2);
        const std::string cmd = rest.substr(t2 + 1);
        if (!key.empty() && !cmd.empty())
        {
          entries[key] = cmd;
        }
      }
    }
  }
  return entries;
}

void SaveCustomHotkeysFile(const std::map<std::string, std::string>& entries)
{
  const fs::path p = GetCustomHotkeysFilePath();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream out(p, std::ios::trunc);
  if (!out.is_open())
  {
    return;
  }
  out << "# F3D custom hotkeys (managed by Ctrl+H Command Palette)\n";
  for (const auto& [key, cmd] : entries)
  {
    if (cmd.empty())
    {
      out << "unbind\t" << key << "\n";
    }
    else
    {
      out << "bind\t" << key << "\t" << cmd << "\n";
    }
  }
}

std::string JoinCommandTokens(const std::vector<std::string>& args, size_t startIdx)
{
  std::string joined;
  for (size_t i = startIdx; i < args.size(); ++i)
  {
    if (i > startIdx)
    {
      joined.push_back(' ');
    }
    const bool needsQuotes = (args[i].find(' ') != std::string::npos) ||
      (args[i].find('\t') != std::string::npos) || args[i].empty();
    if (needsQuotes)
    {
      joined.push_back('"');
      for (char c : args[i])
      {
        if (c == '\\' || c == '"')
        {
          joined.push_back('\\');
        }
        joined.push_back(c);
      }
      joined.push_back('"');
    }
    else
    {
      joined += args[i];
    }
  }
  return joined;
}
}

namespace f3d::detail
{
using mod_t = interaction_bind_t::ModifierKeys;

#ifdef _WIN32
namespace
{
std::mutex gWin32AltHookMutex;
std::unordered_map<HWND, WNDPROC> gWin32OrigWndProcs;

bool IsSystemReservedAltKey(WPARAM vk)
{
  return vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU || vk == VK_F4 || vk == VK_TAB ||
    vk == VK_SPACE || vk == VK_ESCAPE || vk == VK_F10;
}

LRESULT CALLBACK F3DAltKeyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  WNDPROC origProc = nullptr;
  {
    std::lock_guard<std::mutex> lock(gWin32AltHookMutex);
    auto it = gWin32OrigWndProcs.find(hwnd);
    if (it != gWin32OrigWndProcs.end())
    {
      origProc = it->second;
    }
  }
  if (!origProc)
  {
    return DefWindowProcW(hwnd, msg, wParam, lParam);
  }

  if (msg == WM_NCDESTROY)
  {
    {
      std::lock_guard<std::mutex> lock(gWin32AltHookMutex);
      gWin32OrigWndProcs.erase(hwnd);
    }
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
    return CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
  }

  // Forward Alt+<key> (such as Alt+E) to VTK's WM_KEYDOWN/WM_KEYUP handler so Alt hotkeys work
  // reliably on Windows without triggering a system menu beep.
  if (msg == WM_SYSKEYDOWN && !IsSystemReservedAltKey(wParam))
  {
    return CallWindowProcW(origProc, hwnd, WM_KEYDOWN, wParam, lParam);
  }
  if (msg == WM_SYSKEYUP && !IsSystemReservedAltKey(wParam))
  {
    return CallWindowProcW(origProc, hwnd, WM_KEYUP, wParam, lParam);
  }
  if (msg == WM_SYSCHAR && wParam != VK_SPACE)
  {
    return 0;
  }

  return CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
}

void EnsureWin32AltKeyHook(vtkRenderWindow* renWin)
{
  if (!renWin)
  {
    return;
  }
  HWND hwnd = static_cast<HWND>(renWin->GetGenericWindowId());
  if (!hwnd || !IsWindow(hwnd))
  {
    return;
  }
  std::lock_guard<std::mutex> lock(gWin32AltHookMutex);
  if (gWin32OrigWndProcs.find(hwnd) != gWin32OrigWndProcs.end())
  {
    return;
  }
  LONG_PTR current = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
  if (current == reinterpret_cast<LONG_PTR>(F3DAltKeyWndProc))
  {
    return;
  }
  WNDPROC orig = reinterpret_cast<WNDPROC>(
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(F3DAltKeyWndProc)));
  if (orig)
  {
    gWin32OrigWndProcs[hwnd] = orig;
  }
}
}
#endif

class interactor_impl::internals
{
public:
  struct BindingCommands
  {
    std::vector<std::string> CommandVector;
    documentation_callback_t DocumentationCallback;
    BindingType Type = BindingType::OTHER;
    bool Notify = false;
    bool Repeat = false;
  };

  struct CommandCallbacks
  {
    std::function<void(const std::vector<std::string>&)> Callback;
    std::optional<command_documentation_t> Documentation;
    std::function<std::vector<std::string>(const std::vector<std::string>&)> CompletionCallback;
  };

  internals(options& options, window_impl& window, scene_impl& scene, animation_impl& anim,
    interactor_impl& inter)
    : Options(options)
    , Window(window)
    , Scene(scene)
    , Anim(anim)
    , Interactor(inter)
  {
    const window::Type type = window.getType();
    if (type == window::Type::XR)
    {
#ifdef F3D_MODULE_OPENXR
      this->VTKInteractor = vtkSmartPointer<vtkOpenXRRenderWindowInteractor>::New();
#endif
    }
    else if (type == window::Type::GLX || type == window::Type::WGL ||
      type == window::Type::COCOA || type == window::Type::WASM)
    {
      this->VTKInteractor = vtkSmartPointer<vtkRenderWindowInteractor>::New();
    }
    else
    {
      this->VTKInteractor = vtkSmartPointer<vtkGenericRenderWindowInteractor>::New();
    }

#ifdef __EMSCRIPTEN__
    vtkRenderWindowInteractor::InteractorManagesTheEventLoop = false;
#endif
    this->VTKInteractor->SetRenderWindow(this->Window.GetRenderWindow());
    this->VTKInteractor->SetInteractorStyle(this->Style);
    this->VTKInteractor->Initialize();
#ifdef _WIN32
    EnsureWin32AltKeyHook(this->Window.GetRenderWindow());
#endif

    // Some implementation (e.g. macOS) in VTK set the window name during initialization
    // so we need to set the name right after initialization
    this->Window.setWindowName("f3d");

    this->UIObserver->InstallObservers(this->VTKInteractor);

    // observe UI event to trigger commands
    vtkNew<vtkCallbackCommand> commandCallback;
    commandCallback->SetClientData(this);
    commandCallback->SetCallback(OnUIEvent);
    vtkOutputWindow::GetInstance()->AddObserver(vtkF3DUserEvents::TriggerEvent, commandCallback);
    vtkOutputWindow::GetInstance()->AddObserver(vtkF3DUserEvents::ShowEvent, commandCallback);
    vtkOutputWindow::GetInstance()->AddObserver(vtkF3DUserEvents::HideEvent, commandCallback);
    this->VTKInteractor->AddObserver(vtkF3DUserEvents::SceneHierarchyChangedEvent, commandCallback);

    // Disable standard interactor behavior with timer event
    // in order to be able to interact while animating
    this->VTKInteractor->RemoveObservers(vtkCommand::TimerEvent);

    vtkNew<vtkCallbackCommand> keyPressCallback;
    keyPressCallback->SetClientData(this);
    keyPressCallback->SetCallback(OnKeyPress);
    this->Style->AddObserver(vtkF3DUserEvents::KeyPressEvent, keyPressCallback);

    vtkNew<vtkCallbackCommand> dropFilesCallback;
    dropFilesCallback->SetClientData(this);
    dropFilesCallback->SetCallback(OnDropFiles);
    this->Style->AddObserver(vtkF3DUserEvents::DropFilesEvent, dropFilesCallback);

    vtkNew<vtkCallbackCommand> middleButtonPressCallback;
    middleButtonPressCallback->SetClientData(this);
    middleButtonPressCallback->SetCallback(OnMiddleButtonPress);
    this->Style->AddObserver(vtkCommand::MiddleButtonPressEvent, middleButtonPressCallback);

    vtkNew<vtkCallbackCommand> middleButtonReleaseCallback;
    middleButtonReleaseCallback->SetClientData(this);
    middleButtonReleaseCallback->SetCallback(OnMiddleButtonRelease);
    this->Style->AddObserver(vtkCommand::MiddleButtonReleaseEvent, middleButtonReleaseCallback);

    this->Recorder = vtkSmartPointer<vtkF3DInteractorEventRecorder>::New();
    this->Recorder->SetInteractor(this->VTKInteractor);
  }

  std::string VerboseLevelToString(log::VerboseLevel level)
  {
    switch (level)
    {
      case log::VerboseLevel::DEBUG:
        return "Debug";
      case log::VerboseLevel::INFO:
        return "Info";
      case log::VerboseLevel::WARN:
        return "Warning";
      case log::VerboseLevel::ERROR:
        return "Error";
      case log::VerboseLevel::QUIET:
        return "Quiet";
      default:
        return "Info";
    }
  }

  //----------------------------------------------------------------------------
  // Method defined to normalize the Z axis so all models are treated temporarily
  // as Z-up axis models.
  void ToEnvironmentSpace(vtkMatrix3x3* transform)
  {
    vtkRenderer* renderer =
      this->VTKInteractor->GetRenderWindow()->GetRenderers()->GetFirstRenderer();
    const double* up = renderer->GetEnvironmentUp();
    const double* right = renderer->GetEnvironmentRight();
    double fwd[3];
    vtkMath::Cross(right, up, fwd);
    const double m[9] = {
      right[0], right[1], right[2], //
      fwd[0], fwd[1], fwd[2],       //
      up[0], up[1], up[2],          //
    };
    transform->DeepCopy(m);
  }

  //----------------------------------------------------------------------------
  // Set the view orbit position on the viewport.
  enum class ViewType : std::uint8_t
  {
    VT_FRONT,
    VT_RIGHT,
    VT_TOP,
    VT_BACK,
    VT_BOTTOM,
    VT_LEFT,
    VT_ISOMETRIC
  };

  void SetViewOrbit(ViewType view)
  {
    vtkNew<vtkMatrix3x3> transform;
    this->ToEnvironmentSpace(transform);
    camera& cam = this->Window.getCamera();
    vector3_t up = { 0, 0, 1 };
    point3_t foc = cam.getFocalPoint();
    point3_t axis, newPos;

    switch (view)
    {
      case ViewType::VT_FRONT:
        axis = { 0, +1, 0 };
        break;
      case ViewType::VT_BACK:
        axis = { 0, -1, 0 };
        break;
      case ViewType::VT_RIGHT:
        axis = { +1, 0, 0 };
        break;
      case ViewType::VT_LEFT:
        axis = { -1, 0, 0 };
        break;
      case ViewType::VT_TOP:
        axis = { 0, 0, +1 };
        up = { 0, -1, 0 };
        break;
      case ViewType::VT_BOTTOM:
        axis = { 0, 0, -1 };
        up = { 0, 1, 0 };
        break;
      case ViewType::VT_ISOMETRIC:
        axis = { -1, +1, +1 };
        break;
    }

    transform->MultiplyPoint(up.data(), up.data());
    transform->MultiplyPoint(axis.data(), axis.data());

    newPos[0] = foc[0] + axis[0];
    newPos[1] = foc[1] + axis[1];
    newPos[2] = foc[2] + axis[2];

    /* set camera coordinates back */
    cam.setPosition(newPos);
    cam.setViewUp(up);
    cam.resetToBounds();
  }

  //----------------------------------------------------------------------------
  // Synchronise options from the renderer properties
  static void SynchronizeScivisOptions(f3d::options& opt, vtkF3DRenderer* ren)
  {
    // Synchronize renderer coloring status with scivis options
    switch (ren->GetColoring())
    {
      case vtkF3DRenderer::ColoringMode::MATERIAL:
        opt.model.coloring = "material";
        break;
      case vtkF3DRenderer::ColoringMode::SCIVIS:
        opt.model.coloring = "scivis";
        break;
      case vtkF3DRenderer::ColoringMode::DIRECT:
        opt.model.coloring = "direct";
        break;
    }

    switch (ren->GetDataFieldForColoring())
    {
      case vtkF3DRenderer::DataField::POINTS:
        opt.model.scivis.field = "points";
        break;
      case vtkF3DRenderer::DataField::CELLS:
        opt.model.scivis.field = "cells";
        break;
      case vtkF3DRenderer::DataField::ANY:
        opt.model.scivis.field = "any";
        break;
    }

    opt.model.scivis.array_name = ren->GetArrayNameForColoring();
    opt.model.scivis.component = ren->GetComponentForColoring();
  }

  //----------------------------------------------------------------------------
  static void OnUIEvent(vtkObject*, unsigned long event, void* clientData, void* data)
  {
    internals* self = static_cast<internals*>(clientData);

    if (event == vtkF3DUserEvents::TriggerEvent)
    {
      const char* commandWithArgs = static_cast<const char*>(data);
      self->Interactor.SetCommandBuffer(commandWithArgs);
    }
    else if (event == vtkF3DUserEvents::ShowEvent)
    {
      // Invoked when console badge is clicked
      self->Options.ui.console = true;
    }
    else if (event == vtkF3DUserEvents::HideEvent)
    {
      // Invoked when esc key is pressed while in minimal console or console display, or when
      // something is submitted to minimal console
      self->Options.ui.console = false;
      self->Options.ui.minimal_console = false;
    }
    else if (event == vtkF3DUserEvents::SceneHierarchyChangedEvent)
    {
      // Invoked when a node checkbox is toggled in the scene hierarchy
      self->Window.UpdateActorsVisibility();
    }

    self->RenderRequested = true;
  }

  //----------------------------------------------------------------------------
  static void OnKeyPress(vtkObject*, unsigned long, void* clientData, void*)
  {
    internals* self = static_cast<internals*>(clientData);
    vtkRenderWindowInteractor* rwi = self->Style->GetInteractor();
    std::string interaction = rwi->GetKeySym();
    if (!interaction.empty())
    {
      // Make sure key symbols starts with an upper char (e.g. "space" -> "Space")
      interaction[0] = std::toupper(interaction[0]);
    }

    self->TriggerBinding(interaction, "");
  }

  //----------------------------------------------------------------------------
  static void OnDropFiles(vtkObject*, unsigned long, void* clientData, void* callData)
  {
    internals* self = static_cast<internals*>(clientData);
    vtkStringArray* filesArr = static_cast<vtkStringArray*>(callData);
    const std::regex charsToEscape(R"((["\\]))");
    std::string filesString;
    for (int i = 0; i < filesArr->GetNumberOfTuples(); i++)
    {
      const vtkStdString& filename = filesArr->GetValue(i);
      const std::string escapedFilename = std::regex_replace(filename, charsToEscape, "\\$1");
      if (i > 0)
      {
        filesString.push_back(' ');
      }
      filesString.push_back('"');
      filesString.append(escapedFilename);
      filesString.push_back('"');
    }

    self->TriggerBinding("Drop", filesString);
  }

  //----------------------------------------------------------------------------
  static void OnMiddleButtonPress(vtkObject*, unsigned long, void* clientData, void*)
  {
    internals* self = static_cast<internals*>(clientData);

    self->VTKInteractor->GetEventPosition(self->MiddleButtonDownPosition);

    self->Style->OnMiddleButtonDown();
  }

  //----------------------------------------------------------------------------
  static void OnMiddleButtonRelease(vtkObject*, unsigned long, void* clientData, void*)
  {
    internals* self = static_cast<internals*>(clientData);

    const int* middleButtonUpPosition = self->VTKInteractor->GetEventPosition();

    const int xDelta = middleButtonUpPosition[0] - self->MiddleButtonDownPosition[0];
    const int yDelta = middleButtonUpPosition[1] - self->MiddleButtonDownPosition[1];
    const int sqPosDelta = xDelta * xDelta + yDelta * yDelta;
    if (sqPosDelta < self->DragDistanceTol * self->DragDistanceTol)
    {
      const int x = self->MiddleButtonDownPosition[0];
      const int y = self->MiddleButtonDownPosition[1];
      vtkRenderer* renderer =
        self->VTKInteractor->GetRenderWindow()->GetRenderers()->GetFirstRenderer();

      bool pickSuccessful = false;
      double picked[3];
      if (self->CellPicker->Pick(x, y, 0, renderer))
      {
        self->CellPicker->GetPickPosition(picked);
        pickSuccessful = true;
      }
      else if (self->PointPicker->Pick(x, y, 0, renderer))
      {
        self->PointPicker->GetPickPosition(picked);
        pickSuccessful = true;
      }

      if (pickSuccessful)
      {
        /*     pos.--------------------.foc
         *       /|                   /
         *      / |                  /
         *     .--.-----------------.picked
         * pos1    pos2
         */
        const camera_state_t state = self->Window.getCamera().getState();

        double focV[3];
        vtkMath::Subtract(picked, state.focalPoint.data(), focV); /* foc -> picked */

        double posV[3];
        vtkMath::Subtract(
          picked, state.focalPoint.data(), posV); /* pos -> pos1, parallel to focV */
        if (!self->Style->GetInteractor()->GetShiftKey())
        {
          double v[3];
          vtkMath::Subtract(state.focalPoint.data(), state.position.data(), v); /* pos -> foc */
          vtkMath::ProjectVector(focV, v, v);                                   /* pos2 -> pos1 */
          vtkMath::Subtract(posV, v, posV); /* pos -> pos2, keeps on camera plane */
        }

        const auto interpolateCameraState = [&state, &focV, &posV](double ratio) -> camera_state_t
        {
          return { {
                     state.position[0] + posV[0] * ratio,
                     state.position[1] + posV[1] * ratio,
                     state.position[2] + posV[2] * ratio,
                   },
            {
              state.focalPoint[0] + focV[0] * ratio,
              state.focalPoint[1] + focV[1] * ratio,
              state.focalPoint[2] + focV[2] * ratio,
            },
            state.viewUp, state.viewAngle };
        };

        self->AnimateCameraTransition(interpolateCameraState);

        self->Style->InvokeEvent(vtkCommand::InteractionEvent, nullptr);
      }
    }

    self->Style->OnMiddleButtonUp();
  }

  /**
   * Run a camera transition animation based on a camera state interpolation function.
   * The provided function will be called with an interpolation parameter
   * varying from `0.` for the initial state to `1.` for the final state;
   * it shall return an appropriate linearly interpolated `camera_state_t` for any value in between.
   */
  template<class CameraStateInterpolator>
  void AnimateCameraTransition(CameraStateInterpolator interpolateCameraState)
  {
    window& win = this->Window;
    camera& cam = win.getCamera();
    const int duration = this->TransitionDuration;

    if (duration > 0)
    {
      // TODO implement a way to not queue key presses while the animation is running

      const auto start = std::chrono::high_resolution_clock::now();
      const auto end = start + std::chrono::milliseconds(duration);
      auto now = start;
      while (now < end)
      {
        const double timeDelta =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        const double ratio = (1 - std::cos(vtkMath::Pi() * (timeDelta / duration))) / 2;
        cam.setState(interpolateCameraState(ratio));
        this->Window.render();
        now = std::chrono::high_resolution_clock::now();
      }
    }

    cam.setState(interpolateCameraState(1.)); // ensure final update
    this->Window.render();
  }

  //----------------------------------------------------------------------------
  void AddNotification(
    const std::string& desc, const std::string& value, const std::string& bind, double duration)
  {
    if (this->NotificationCallback)
    {
      if (!this->NotificationCallback(desc, value, bind, duration))
      {
        return;
      }
    }

    vtkF3DRenderer* ren = this->Window.GetRenderer();

    ren->AddNotification(desc, value, bind, duration);
  }

  //----------------------------------------------------------------------------
  void TriggerBinding(const std::string& interaction, const std::string& argsString)
  {
    vtkRenderWindowInteractor* rwi = this->Style->GetInteractor();
    const bool shift = rwi->GetShiftKey() == 1;
    const bool ctrl = rwi->GetControlKey() == 1;
    bool alt = rwi->GetAltKey() == 1;
#ifdef _WIN32
    alt = alt || ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
#endif
    const unsigned char modMask = static_cast<unsigned char>(
      (ctrl ? 0x1 : 0x0) | (shift ? 0x2 : 0x0) | (alt ? 0x4 : 0x0));
    const mod_t mod = static_cast<mod_t>(modMask);

    // Check for an interaction command with modifiers
    const interaction_bind_t bind = { mod, interaction };
    log::debug("Interaction: KeyPress ", bind.format());

    auto commandsIt = this->Bindings.find(bind);
    if (commandsIt == this->Bindings.end())
    {
      // Modifiers version not found, try ANY instead
      commandsIt = this->Bindings.find({ mod_t::ANY, interaction });
    }

    if (commandsIt != this->Bindings.end())
    {
      // Copy by value: triggerCommand may call initBindings() which clears the Bindings map,
      // invalidating any references/iterators into it.
      const BindingCommands binding = commandsIt->second;

#if VTK_VERSION_NUMBER >= VTK_VERSION_CHECK(9, 7, 20260828)
      const bool shouldTriggerBinding = binding.Repeat || rwi->GetRepeatCount() == 0;
#else
      // Old VTK versions on non-Windows platforms hard coded the repeat count to 1
      // Just trigger the binding as there's no reliable way to evaluate repeat count
      const bool shouldTriggerBinding = true;
#endif

      if (shouldTriggerBinding)
      {
        for (const std::string& command : binding.CommandVector)
        {
          std::string commandWithArgs = command;
          if (!argsString.empty())
          {
            commandWithArgs.push_back(' ');
            commandWithArgs.append(argsString);
          }
          try
          {
            // XXX: Ignore the boolean return of triggerCommand,
            // error is already logged by triggerCommand
            this->Interactor.triggerCommand(commandWithArgs);
          }
          catch (const f3d::interactor::command_runtime_exception& ex)
          {
            log::error(
              "Interaction: error running command: \"" + commandWithArgs + "\": " + ex.what());
          }
        }

        if (binding.Notify && binding.DocumentationCallback)
        {
          // trigger notification
          auto [desc, value] = binding.DocumentationCallback();
          this->AddNotification(desc, value, bind.format(), 3.0);
        }
      }
    }

    // Always render after interaction
    this->Window.render();
  }

  //----------------------------------------------------------------------------
  bool StartEventLoop(double deltaTime)
  {
#ifdef _WIN32
    EnsureWin32AltKeyHook(this->Window.GetRenderWindow());
#endif
    if (this->EventLoopObserverId != -1)
    {
      log::info("Interaction: event loop has already been started");
      return false;
    }

    // Trigger a render to ensure Window is ready to be configured
    this->Window.render();

    // Create the timer
    this->EventLoopTimerId = this->VTKInteractor->CreateRepeatingTimer(deltaTime * 1000);

    this->CallbackDeltaTime = deltaTime;

    // Create the callback and add an observer
    vtkNew<vtkCallbackCommand> timerCallback;
    timerCallback->SetCallback(
      [](vtkObject*, unsigned long, void* clientData, void*)
      {
        internals* that = static_cast<internals*>(clientData);
        that->EventLoop(that->CallbackDeltaTime);
      });
    this->EventLoopObserverId =
      this->VTKInteractor->AddObserver(vtkCommand::TimerEvent, timerCallback);
    timerCallback->SetClientData(this);
    return true;
  }

  //----------------------------------------------------------------------------
  bool StopEventLoop()
  {
    if (this->EventLoopObserverId == -1)
    {
      log::info("Interaction: event loop has not been started hence cannot be stopped");
      return false;
    }
    this->VTKInteractor->RemoveObserver(this->EventLoopObserverId);
    this->VTKInteractor->DestroyTimer(this->EventLoopTimerId);
    this->EventLoopUserCallback = nullptr;
    this->EventLoopObserverId = -1;
    this->EventLoopTimerId = 0;
    return true;
  }

  //----------------------------------------------------------------------------
  void EventLoop(double deltaTime)
  {
    if (deltaTime <= 0)
    {
      log::error("Interaction: delta time should be > 0");
      return;
    }
    if (this->StopRequested)
    {
      this->Interactor.stop();
      return;
    }

    if (this->EventLoopUserCallback)
    {
      this->EventLoopUserCallback({ .animationTime = this->Anim.GetCurrentTime() });
    }

    if (this->CommandBuffer.has_value())
    {
      try
      {
        // XXX: Ignore the boolean return of triggerCommand,
        // error is already logged by triggerCommand
        this->Interactor.triggerCommand(this->CommandBuffer.value(), false);
      }
      catch (const f3d::interactor::command_runtime_exception& ex)
      {
        log::error("Interaction: error running command: \"" + this->CommandBuffer.value() +
          "\": " + ex.what());
      }
      this->CommandBuffer.reset();
    }

    this->Anim.SetDeltaTime(deltaTime);
    this->Anim.Tick();

    vtkF3DRenderer* ren = this->Window.GetRenderer();
    ren->SetUIDeltaTime(deltaTime);
    ren->SetTotalTime(ren->GetTotalTime() + deltaTime);

    // Determine if we need a full render or just a UI render
    // At the moment, only TAA requires a full render each frame
    const bool forceRender = this->Options.render.effect.antialiasing.mode == "taa";

    if (this->RenderRequested || forceRender)
    {
      this->Window.render();
      this->RenderRequested = false;
    }
    else
    {
      this->Window.RenderUIOnly();
    }
  }

  //----------------------------------------------------------------------------
  options& Options;
  window_impl& Window;
  scene_impl& Scene;
  animation_impl& Anim;
  interactor_impl& Interactor;

  vtkSmartPointer<vtkRenderWindowInteractor> VTKInteractor;
  vtkNew<vtkF3DInteractorStyle> Style;
  vtkSmartPointer<vtkF3DInteractorEventRecorder> Recorder;
  vtkNew<vtkF3DUIObserver> UIObserver;

  std::map<std::string, CommandCallbacks> Commands;
  std::optional<std::string> CommandBuffer;

  std::map<interaction_bind_t, BindingCommands> Bindings;
  std::multimap<std::string, interaction_bind_t> GroupedBinds;
  std::vector<std::string> OrderedBindGroups;

  std::map<std::string, std::string> AliasMap;

  vtkNew<vtkCellPicker> CellPicker;
  vtkNew<vtkPointPicker> PointPicker;

  int MiddleButtonDownPosition[2] = { 0, 0 };

  int DragDistanceTol = 3;      /* px */
  int TransitionDuration = 100; /* ms */

  std::function<void(interactor_state_t)> EventLoopUserCallback = nullptr;
  unsigned long EventLoopTimerId = 0;
  int EventLoopObserverId = -1;
  std::atomic<bool> RenderRequested = false;
  std::atomic<bool> StopRequested = false;

  double CallbackDeltaTime = 1.0 / 30; /* Default DeltaTime (30fps) */

  std::function<bool(const std::string&, const std::string&, const std::string&, double)>
    NotificationCallback = nullptr;

  // Pinned HDRI group state (persisted in pinned_hdris.txt)
  std::vector<std::string> PinnedHDRIs;
  int CurrentPinnedHDRIIndex = -1;
  bool DefaultHDRICaptured = false;
  std::optional<fs::path> DefaultHDRIFile;
  bool DefaultHDRIAmbient = false;
  std::string DefaultSkybox = "none";

  void CaptureDefaultHDRIIfNeeded()
  {
    if (!this->DefaultHDRICaptured)
    {
      this->DefaultHDRICaptured = true;
      this->DefaultHDRIFile = this->Options.render.hdri.file;
      this->DefaultHDRIAmbient = this->Options.render.hdri.ambient;
      this->DefaultSkybox = this->Options.render.background.skybox;
    }
  }

  void PushHDRIStateToRenderer()
  {
    std::string activePath;
    if (this->Options.render.hdri.file.has_value())
    {
      activePath = HdriPathToUtf8(this->Options.render.hdri.file.value());
    }
    int matchedIdx = -1;
    if (!activePath.empty())
    {
      const std::string activeKey = NormalizeHdriKey(activePath);
      for (size_t i = 0; i < this->PinnedHDRIs.size(); ++i)
      {
        if (NormalizeHdriKey(this->PinnedHDRIs[i]) == activeKey)
        {
          matchedIdx = static_cast<int>(i);
          break;
        }
      }
    }
    this->CurrentPinnedHDRIIndex = matchedIdx;
    if (vtkF3DRenderer* ren = this->Window.GetRenderer())
    {
      ren->SetPinnedHDRIs(this->PinnedHDRIs, this->CurrentPinnedHDRIIndex, activePath);
    }
  }

  void ApplyHDRIFilePath(const std::string& pathUtf8)
  {
    this->CaptureDefaultHDRIIfNeeded();
    const bool hadActiveHdri =
      this->Options.render.hdri.file.has_value() && !this->Options.render.hdri.file->empty();
    this->Options.render.hdri.file = utils::collapsePath(HdriPathFromUtf8(pathUtf8));
    this->Options.render.hdri.ambient = true;
    if (!hadActiveHdri && this->Options.render.background.skybox == "disabled")
    {
      this->Options.render.background.skybox = "enabled";
    }
    this->Window.UpdateDynamicOptions();
    this->Window.render();
  }

  void RevertToDefaultHDRI()
  {
    this->CaptureDefaultHDRIIfNeeded();
    this->Options.render.hdri.file = this->DefaultHDRIFile;
    this->Options.render.hdri.ambient = this->DefaultHDRIAmbient;
    this->Options.render.background.skybox = this->DefaultSkybox;
    this->CurrentPinnedHDRIIndex = -1;
    this->Window.UpdateDynamicOptions();
    this->Window.render();
  }
};

//----------------------------------------------------------------------------
interactor_impl::interactor_impl(
  options& options, window_impl& window, scene_impl& scene, animation_impl& anim)
  : Internals(std::make_unique<interactor_impl::internals>(options, window, scene, anim, *this))
{
  // scene need the interactor
  this->Internals->Scene.SetInteractor(this);
  this->Internals->Window.SetInteractor(this);

  this->Internals->PinnedHDRIs = LoadPinnedHDRIsFile();
  this->initCommands();
  this->initBindings();
#if F3D_MODULE_UI
  vtkF3DImguiConsole* console = vtkF3DImguiConsole::SafeDownCast(vtkOutputWindow::GetInstance());
  assert(console != nullptr);
  console->SetCompletionCallback(
    [this](const std::string& pattern)
    {
      // Create a vector of candidate strings
      std::vector<std::string> candidates;

      // Tokenize the complete command
      std::vector<std::string> tokens;
      try
      {
        tokens = utils::tokenize(pattern);
      }
      catch (const utils::tokenize_exception&)
      {
        log::error("Command: unable to tokenize command:\"", pattern, "\", ignoring");
        return candidates;
      }

      // Recover the action pattern if any
      std::string actionPattern;
      if (!tokens.empty())
      {
        actionPattern = tokens[0];
      }

      bool exact = false;
      for (const auto& [action, callbacks] : this->Internals->Commands)
      {
        if (action.starts_with(actionPattern))
        {
          // Copy all action that start with the pattern
          candidates.emplace_back(action);
          if (action == actionPattern)
          {
            // pattern is the actual action
            exact = true;
          }
        }
        // List is sorted so we can break early
        else if (!candidates.empty())
        {
          break;
        }
      }

      // If exact and the pattern is not exactly the actionPattern
      // then it means that the command currently looks like:
      // `action val` or `action `, so we dispatch completion to the action completer if any
      if (exact && actionPattern != pattern)
      {
        candidates.clear();
        auto complCallback = this->Internals->Commands.at(actionPattern).CompletionCallback;
        if (complCallback)
        {
          // Use the completion callback of the action with its args if any
          std::vector<std::string> argsCandidates =
            complCallback({ tokens.begin() + 1, tokens.end() });
          std::ranges::transform(argsCandidates, std::back_inserter(candidates),
            [&](const auto& argCandidate) { return actionPattern + " " + argCandidate; });
        }
      }
      else if (candidates.size() == 1)
      {
        // Single candidate, add a space separator
        candidates[0] += " ";
      }
      return candidates;
    });
#endif
}

//----------------------------------------------------------------------------
interactor_impl::~interactor_impl()
{
  vtkOutputWindow::GetInstance()->RemoveObservers(vtkF3DUserEvents::TriggerEvent);
  vtkOutputWindow::GetInstance()->RemoveObservers(vtkF3DUserEvents::ShowEvent);
  vtkOutputWindow::GetInstance()->RemoveObservers(vtkF3DUserEvents::HideEvent);
}

//----------------------------------------------------------------------------
interactor& interactor_impl::initCommands()
{
  this->Internals->Commands.clear();

  const auto check_args =
    [&](const std::vector<std::string>& args, size_t expectedSize, std::string_view actionName)
  {
    if (args.size() != expectedSize)
    {
      throw interactor::invalid_args_exception(std::string("Command: ") + std::string(actionName) +
        " is expecting " + std::to_string(expectedSize) + " arguments");
    }
  };

  // Completion method for a vector of names
  auto complNames = [](const std::vector<std::string>& args, const std::vector<std::string>& names,
                      size_t indexToCheck = 0)
  {
    std::vector<std::string> candidates;
    if (args.size() < indexToCheck + 1)
    {
      // No arguments, return all option names
      return names;
    }
    else if (args.size() > indexToCheck + 1)
    {
      // Multi arguments, do not complete
      return candidates;
    }

    // Recover all names that starts with args[indexToCheck]
    std::ranges::copy_if(names, std::back_inserter(candidates),
      [&](const std::string& name) { return name.starts_with(args[indexToCheck]); });

    // Create an arg pattern before the indexToCheck
    std::string argPattern;
    for (std::size_t i = 0; i < indexToCheck; i++)
    {
      argPattern += args[i] + " ";
    }
    // Include it in front of the candidates
    std::ranges::transform(candidates, candidates.begin(),
      [&](const auto& argCandidate) { return argPattern + argCandidate; });

    if (candidates.size() == 1)
    {
      // Single candidate, add a space separator
      candidates[0] += " ";
    }
    return candidates;
  };

  auto complCommandActions = [&](const std::vector<std::string>& args)
  { return complNames(args, this->getCommandActions()); };

  auto complOptionNames = [&](const std::vector<std::string>& args)
  { return complNames(args, this->Internals->Options.getAllNames()); };

  auto complOptionSet = [&](const std::vector<std::string>& args)
  {
    std::vector<std::string> optionNames = this->Internals->Options.getAllNames();
    std::vector<std::string> candidates;
    if (args.size() == 0)
    {
      // No args, return all option names
      return optionNames;
    }
    else if (args.size() == 1)
    {
      // One arg, check if its an option
      if (std::ranges::find(optionNames, args[0]) != optionNames.end())
      {
        // Its an existing option, check if it has an enumeration domain
        if (this->Internals->Options.hasDomain(args[0]) &&
          this->Internals->Options.getDomainStyle(args[0]) == f3d::options::domain_style::ENUM)
        {
          f3d::options::DomainEnum<f3d::option_variant_t> domain =
            this->Internals->Options.getEnumDomain(args[0]);

          // Transform potential values into found option
          // Only string is supported for now
          candidates.resize(domain.enumeration.size());
          std::ranges::transform(domain.enumeration, candidates.begin(),
            [&](const auto& value) { return args[0] + " " + std::get<std::string>(value); });
        }
        else
        {
          // no value completion, return option by itself
          candidates.emplace_back(args[0]);
        }
      }
      else
      {
        // Not an existing option, try completing with option names
        return complNames(args, optionNames);
      }
    }
    else
    {
      // Its an existing option, check if it has an enumeration domain
      if (this->Internals->Options.hasDomain(args[0]) &&
        this->Internals->Options.getDomainStyle(args[0]) == f3d::options::domain_style::ENUM)
      {
        // recover the enumeration, only strings are supported for now
        f3d::options::DomainEnum<f3d::option_variant_t> domain =
          this->Internals->Options.getEnumDomain(args[0]);
        std::vector<std::string> enumeration(domain.enumeration.size());
        std::ranges::transform(domain.enumeration, enumeration.begin(),
          [](const auto& value) { return std::get<std::string>(value); });

        // Complete the option value if possible
        return complNames(args, enumeration, 1);
      }
    }

    if (candidates.size() == 1)
    {
      // Single candidate, add a space separator
      candidates[0] += " ";
    }
    return candidates;
  };

  // Add default callbacks
  this->addCommand(
    "set",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 2, "set");
      this->Internals->Options.setAsString(args[0], args[1]);
    },
    command_documentation_t{ "set option.name values", "set a libf3d option" }, complOptionSet);

  this->addCommand(
    "toggle",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "toggle");
      this->Internals->Options.toggle(args[0]);
    },
    command_documentation_t{ "toggle option.name", "toggle a boolean libf3d option" },
    complOptionNames);

  this->addCommand(
    "reset",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "reset");
      this->Internals->Options.reset(args[0]);
    },
    command_documentation_t{ "reset option.name", "reset a libf3d option to its default values" },
    complOptionNames);

  this->addCommand(
    "clear",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "clear");
#if F3D_MODULE_UI
      vtkF3DImguiConsole* console =
        vtkF3DImguiConsole::SafeDownCast(vtkOutputWindow::GetInstance());
      assert(console != nullptr);
      console->Clear();
#endif
    },
    command_documentation_t{ "clear", "clear console" });

  this->addCommand(
    "increase",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "increase");
      this->Internals->Options.increase(args[0]);
    },
    command_documentation_t{
      "increase option.name", "increase a libf3d option according to its range domain" },
    complOptionNames);

  this->addCommand(
    "decrease",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "decrease");
      this->Internals->Options.decrease(args[0]);
    },
    command_documentation_t{
      "decrease option.name", "decrease a libf3d option according to its range domain" },
    complOptionNames);

  this->addCommand(
    "cycle",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "cycle");
      this->Internals->Options.cycle(args[0]);
    },
    command_documentation_t{
      "cycle option.name", "cycle a libf3d option according to its enumeration domain" },
    complOptionNames);

  this->addCommand(
    "print",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "print");
      log::info(this->Internals->Options.getAsString(args[0]));
    },
    command_documentation_t{ "print option.name", "print the value of an libf3d option" },
    complOptionNames);

  this->addCommand(
    "set_reader_option",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 2, "set_reader_option");
      f3d::engine::setReaderOption(args[0], args[1]);
    },
    command_documentation_t{
      "set_reader_option ReaderName.option_name value", "set a reader option" },
    std::bind(complNames, std::placeholders::_1, f3d::engine::getAllReaderOptionNames()));

  this->addCommand(
    "cycle_animation",
    [&](const std::vector<std::string>&) { this->Internals->Anim.CycleAnimation(); },
    command_documentation_t{
      "cycle_animation", "cycle scene.animation.indices option using model information" });

  const std::vector<std::string> cycleColoringValidArgs = { "mode", "array", "component" };
  this->addCommand(
    "cycle_coloring",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "cycle_coloring");
      const std::string_view type = args[0];
      vtkF3DRenderer* ren = this->Internals->Window.GetRenderer();
      if (type == "mode")
      {
        ren->CycleModeForColoring();
      }
      else if (type == "array")
      {
        ren->CycleArrayForColoring();
      }
      else if (type == "component")
      {
        ren->CycleComponentForColoring();
      }
      else
      {
        throw interactor::invalid_args_exception(std::string("Command: cycle_coloring arg:\"") +
          std::string(type) + "\" is not recognized.");
      }
      this->Internals->SynchronizeScivisOptions(this->Internals->Options, ren);
      this->Internals->Window.PrintColoringDescription(log::VerboseLevel::DEBUG);
    },
    command_documentation_t{
      "cycle_coloring mode/array/component", "cycle scivis options using model information" },
    std::bind(
      complNames, std::placeholders::_1, std::vector<std::string>{ "mode", "array", "component" }));

  this->addCommand(
    "roll_camera",
    [&](const std::vector<std::string>& args)
    {
      if (this->Internals->Options.interactor.style == "2d")
      {
        return;
      }
      check_args(args, 1, "roll_camera");
      this->Internals->Window.getCamera().roll(options::parse<int>(args[0]));
      this->Internals->Style->SetTemporaryUp(
        this->Internals->Window.getCamera().getViewUp().data());
    },
    command_documentation_t{ "roll_camera value", "roll the camera on its side" });

  this->addCommand(
    "zoom_camera",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "zoom_camera");
      this->Internals->Window.getCamera().zoom(options::parse<double>(args[0]));
    },
    command_documentation_t{ "zoom_camera value", "apply zoom to view" });

  this->addCommand(
    "set_camera_look_at",
    [&](const std::vector<std::string>& args)
    {
      if (this->Internals->Options.interactor.style == "2d")
      {
        return;
      }
      check_args(args, 3, "set_camera_look_at");

      this->Internals->Window.getCamera().setPosition(options::parse<point3_t>(args[0]));
      this->Internals->Window.getCamera().setFocalPoint(options::parse<point3_t>(args[1]));
      this->Internals->Window.getCamera().setViewUp(options::parse<direction_t>(args[2]));

      this->Internals->Style->SetTemporaryUp(
        this->Internals->Window.getCamera().getViewUp().data());
    },
    command_documentation_t{ "set_camera_look_at position focal_point up",
      "set camera at given position looking at focal point using provided up direction" });

  this->addCommand(
    "jump_to_frame",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "jump_to_frame");
      const int frame = options::parse<int>(args[0]);
      this->Internals->Anim.SetDeltaTime(this->Internals->CallbackDeltaTime);
      this->Internals->Anim.JumpToFrame(frame, false);
    },
    command_documentation_t{ "jump_to_frame index", "load animation at a specific frame" });

  this->addCommand(
    "jump_to_frame_relative",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "jump_to_frame_relative");
      const int frame = options::parse<int>(args[0]);
      this->Internals->Anim.SetDeltaTime(this->Internals->CallbackDeltaTime);
      this->Internals->Anim.JumpToFrame(frame, true);
    },
    command_documentation_t{
      "jump_to_frame_relative offset", "move animation a number of frames forward or backward" });

  this->addCommand(
    "jump_to_time",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "jump_to_time");
      const double time = options::parse<double>(args[0]);
      this->Internals->Anim.JumpToTime(time, false);
    },
    command_documentation_t{ "jump_to_time time", "load the animation at a specific time" });

  this->addCommand(
    "jump_to_time_relative",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "jump_to_time_relative");
      const double time = options::parse<double>(args[0]);
      this->Internals->Anim.JumpToTime(time, true);
    },
    command_documentation_t{ "jump_to_time_relative offset",
      "move the animation a number of seconds forward or backward" });

  this->addCommand(
    "elevation_camera",
    [&](const std::vector<std::string>& args)
    {
      if (this->Internals->Options.interactor.style == "2d")
      {
        return;
      }
      check_args(args, 1, "elevation_camera");
      this->Internals->Window.getCamera().elevation(options::parse<int>(args[0]));
      this->Internals->Style->SetTemporaryUp(
        this->Internals->Window.getCamera().getViewUp().data());
    },
    command_documentation_t{ "elevation_camera value", "tilt the camera up or down" });

  this->addCommand(
    "azimuth_camera",
    [&](const std::vector<std::string>& args)
    {
      if (this->Internals->Options.interactor.style == "2d")
      {
        return;
      }
      check_args(args, 1, "azimuth_camera");
      this->Internals->Window.getCamera().azimuth(options::parse<int>(args[0]));
      this->Internals->Style->SetTemporaryUp(
        this->Internals->Window.getCamera().getViewUp().data());
    },
    command_documentation_t{ "azimuth_camera value", "tilt the camera right or left" });

  this->addCommand(
    "print_scene_info", [&](const std::vector<std::string>&)
    { this->Internals->Window.PrintSceneDescription(log::VerboseLevel::INFO); },
    command_documentation_t{ "print_scene_info", "print information about the scene" });

  this->addCommand(
    "print_coloring_info", [&](const std::vector<std::string>&)
    { this->Internals->Window.PrintColoringDescription(log::VerboseLevel::INFO); },
    command_documentation_t{ "print_coloring_info", "print information about coloring settings" });

  this->addCommand(
    "print_mesh_info", [&](const std::vector<std::string>&)
    { this->Internals->Scene.PrintImporterDescription(log::VerboseLevel::INFO); },
    command_documentation_t{ "print_mesh_info", "print information from the mesh importer" });

  this->addCommand(
    "print_options_info",
    [&](const std::vector<std::string>&)
    {
      for (const std::string& option : this->Internals->Options.getNames())
      {
        const std::string val{ this->Internals->Options.getAsString(option) };
        std::string descr{};
        descr.append(option).append(": ").append(val);
        log::print(log::VerboseLevel::INFO, descr);
      }
    },
    command_documentation_t{ "print_options_info", "print libf3d options that have a value" });

  this->addCommand(
    "set_camera",
    [&](const std::vector<std::string>& args)
    {
      if (this->Internals->Options.interactor.style == "2d")
      {
        return;
      }
      check_args(args, 1, "set_camera");
      const std::string_view type = args[0];
      if (type == "front")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_FRONT);
        this->Internals->Style->ResetTemporaryUp();
      }
      else if (type == "top")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_TOP);
        this->Internals->Style->ResetTemporaryUp();
      }
      else if (type == "right")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_RIGHT);
        this->Internals->Style->ResetTemporaryUp();
      }
      else if (type == "back")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_BACK);
        this->Internals->Style->ResetTemporaryUp();
      }
      else if (type == "bottom")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_BOTTOM);
        this->Internals->Style->ResetTemporaryUp();
      }
      else if (type == "left")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_LEFT);
        this->Internals->Style->ResetTemporaryUp();
      }
      else if (type == "isometric")
      {
        this->Internals->SetViewOrbit(internals::ViewType::VT_ISOMETRIC);
        this->Internals->Style->ResetTemporaryUp();
      }
      else
      {
        throw interactor::invalid_args_exception(
          std::string("Command: set_camera arg:\"") + std::string(type) + "\" is not recognized.");
      }
    },
    command_documentation_t{ "set_camera front/top/right/back/bottom/left/isometric",
      "position the camera in the specified location" },
    std::bind(complNames, std::placeholders::_1,
      std::vector<std::string>{ "front", "top", "right", "back", "bottom", "left", "isometric" }));

  this->addCommand(
    "toggle_volume_rendering",
    [&](const std::vector<std::string>&)
    {
      this->Internals->Options.model.volume.enable = !this->Internals->Options.model.volume.enable;
      this->Internals->Window.render();
      this->Internals->Window.PrintColoringDescription(log::VerboseLevel::DEBUG);
    },
    command_documentation_t{
      "toggle_volume_rendering", "toggle model.volume.enable and print coloring information" });

  this->addCommand(
    "stop_interactor", [&](const std::vector<std::string>&) { this->stop(); },
    command_documentation_t{ "stop_interactor", "stop the interactor hence quit the application" });

  this->addCommand(
    "reset_camera",
    [&](const std::vector<std::string>&)
    {
      this->Internals->Window.getCamera().resetToDefault();
      this->Internals->Style->ResetTemporaryUp();
    },
    command_documentation_t{ "reset_camera", "reset the camera to its original location" });

  this->addCommand(
    "set_resolution",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "set_resolution");
      const std::vector<int> resolution = options::parse<std::vector<int>>(args[0]);
      if (resolution.size() != 2)
      {
        throw interactor::invalid_args_exception(
          std::string("Command: set_resolution arg: wrong number of argument"));
      }
      this->Internals->Window.setSize(resolution[0], resolution[1]);
    },
    command_documentation_t{ "set_resolution", "set a new window resolution" });

  this->addCommand(
    "jump_to_key_frame",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "jump_to_key_frame");
      const int keyFrame = options::parse<int>(args[0]);
      this->Internals->Anim.JumpToKeyFrame(keyFrame, false);
    },
    command_documentation_t{ "jump_to_key_frame index", "jump to a specific animation key frame" });

  this->addCommand(
    "jump_to_key_frame_relative",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "jump_to_key_frame_relative");
      const int keyFrame = options::parse<int>(args[0]);
      this->Internals->Anim.JumpToKeyFrame(keyFrame, true);
    },
    command_documentation_t{
      "jump_to_key_frame_relative offset", "move a number of key frames forward or backward" });

  this->addCommand(
    "toggle_animation", [&](const std::vector<std::string>&) { this->Internals->Anim.toggle(); },
    command_documentation_t{ "toggle_animation", "start/stop the animation" });

  this->addCommand(
    "toggle_animation_backward", [&](const std::vector<std::string>&)
    { this->Internals->Anim.toggle(animation::Direction::BACKWARD); },
    command_documentation_t{ "toggle_animation_backward", "start/stop the animation backward" });

  // XXX: No filesystem completion, F3DStarter add its own command anyway
  this->addCommand(
    "add_files",
    [&](const std::vector<std::string>& files)
    {
      this->Internals->Anim.stop();
      this->Internals->Scene.add(files);
    },
    command_documentation_t{ "add_files", "add files to the scene" });

  this->addCommand(
    "alias",
    [&](const std::vector<std::string>& args)
    {
      if (args.size() < 2)
      {
        throw interactor::invalid_args_exception("alias command requires at least 2 arguments");
      }

      // Validate the alias arguments
      const std::string& aliasName = args[0];
      // Combine all remaining arguments into the alias command
      // Add alias command to the map
      this->Internals->AliasMap[aliasName] = std::accumulate(args.begin() + 2, args.end(),
        args[1], // Start with first command argument
        [](const std::string& a, const std::string& b) { return a + " " + b; });

      log::info(
        "Alias " + aliasName + " added with command " + this->Internals->AliasMap[aliasName]);
    },
    command_documentation_t{ "alias", "create an alias for a command" });

  this->addCommand(
    "cycle_verbose_level",
    [&](const std::vector<std::string>&)
    {
      const log::VerboseLevel currentLevel = log::getVerboseLevel();
      const log::VerboseLevel newLevel =
        static_cast<log::VerboseLevel>((static_cast<unsigned char>(currentLevel) + 1) % 5);

      log::setVerboseLevel(newLevel);

      vtkF3DRenderer* ren = this->Internals->Window.GetRenderer();
      ren->SetCheatSheetConfigured(false);

      log::info("Verbose level changed to: ", this->Internals->VerboseLevelToString(newLevel));
    },
    command_documentation_t{ "cycle_verbose_level", "cycle between verbose levels" });

  // XXX: Basic statefile commands, F3DStarter overrides them to also handle its file groups,
  // filename templating and file dialogs
  this->addCommand(
    "save_statefile",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "save_statefile");
      try
      {
        const std::string content = captureStateContent(
          this->Internals->Scene, this->Internals->Window, this->Internals->Options);
        f3d::engine::state::fromString(content).toFile(args[0]);
        log::info("Statefile saved to ", args[0]);
      }
      catch (const f3d::engine::statefile_exception& ex)
      {
        log::error("Could not save statefile: ", ex.what());
      }
    },
    command_documentation_t{
      "save_statefile file", "save the current state into the provided file" });

  this->addCommand(
    "load_statefile",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "load_statefile");
      try
      {
        const f3d::engine::state st = f3d::engine::state::fromFile(args[0]);
        restoreStateContent(
          this->Internals->Scene, this->Internals->Window, this->Internals->Options, st.toString());
        log::info("Statefile loaded from ", args[0]);
      }
      catch (const f3d::engine::statefile_exception& ex)
      {
        log::error("Could not load statefile: ", ex.what());
      }
    },
    command_documentation_t{ "load_statefile file", "restore the state from the provided file" });

#if F3D_MODULE_CLIP
  this->addCommand(
    "save_statefile_to_clipboard",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "save_statefile_to_clipboard");
      try
      {
        const std::string content = captureStateContent(
          this->Internals->Scene, this->Internals->Window, this->Internals->Options);
        f3d::engine::state::fromString(content).toClipboard();
        log::info("Statefile copied to the clipboard");
      }
      // Cannot test clipboard failure in the CI
      // LCOV_EXCL_START
      catch (const f3d::engine::statefile_exception& ex)
      {
        log::error(ex.what());
      }
      // LCOV_EXCL_STOP
    },
    command_documentation_t{
      "save_statefile_to_clipboard", "save the current state into the system clipboard" });

  this->addCommand(
    "load_statefile_from_clipboard",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "load_statefile_from_clipboard");
      try
      {
        const f3d::engine::state st = f3d::engine::state::fromClipboard();
        restoreStateContent(
          this->Internals->Scene, this->Internals->Window, this->Internals->Options, st.toString());
        log::info("Statefile loaded from the clipboard");
      }
      // Cannot test clipboard failure in the CI
      // LCOV_EXCL_START
      catch (const f3d::engine::statefile_exception& ex)
      {
        log::error(ex.what());
      }
      // LCOV_EXCL_STOP
    },
    command_documentation_t{
      "load_statefile_from_clipboard", "restore the state from the system clipboard" });
#endif

  this->addCommand(
    "help",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "help");
      const auto it = this->Internals->Commands.find(args[0]);
      if (it != this->Internals->Commands.end())
      {
        if (it->second.Documentation)
        {
          log::print(log::VerboseLevel::INFO, it->second.Documentation->first, ": ",
            it->second.Documentation->second);
        }
        else
        {
          log::print(log::VerboseLevel::INFO, "No documentation");
        }
      }
      else
      {
        throw interactor::invalid_args_exception(
          std::string("Command: help arg:\"") + args[0] + "\" is not a recognized command.");
      }
    },
    command_documentation_t{ "help action", "print help about a specific command action" },
    complCommandActions);

  this->addCommand(
    "bind",
    [&](const std::vector<std::string>& args)
    {
      if (args.size() < 2)
      {
        throw interactor::invalid_args_exception(
          "Command: bind requires at least 2 arguments: bind <hotkey> <command...>");
      }
      const interaction_bind_t bind = interaction_bind_t::parse(args[0]);
      const std::string formatted = bind.format();
      const std::string cmd = JoinCommandTokens(args, 1);

      this->removeBinding(bind);
      this->addBinding({ .Bind = bind,
        .Commands = { cmd },
        .Group = "Custom",
        .DocCallback = [cmd]() { return std::make_pair(cmd, std::string()); },
        .Type = f3d::interactor::BindingType::OTHER,
        .Notify = true });

      auto saved = LoadCustomHotkeysFile();
      saved[formatted] = cmd;
      SaveCustomHotkeysFile(saved);

      if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
      {
        ren->SetCheatSheetConfigured(false);
        ren->SetCommandPaletteConfigured(false);
      }
      this->triggerNotification("Bound " + formatted, cmd);
    },
    command_documentation_t{ "bind hotkey command", "bind a hotkey to any F3D command" });

  this->addCommand(
    "unbind",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "unbind");
      const interaction_bind_t bind = interaction_bind_t::parse(args[0]);
      const std::string formatted = bind.format();

      this->removeBinding(bind);

      auto saved = LoadCustomHotkeysFile();
      saved[formatted] = "";
      SaveCustomHotkeysFile(saved);

      if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
      {
        ren->SetCheatSheetConfigured(false);
        ren->SetCommandPaletteConfigured(false);
      }
      this->triggerNotification("Removed hotkey", formatted);
    },
    command_documentation_t{ "unbind hotkey", "remove the binding for a hotkey" });

  this->addCommand(
    "reload_user_hotkeys",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "reload_user_hotkeys");
      const auto saved = LoadCustomHotkeysFile();
      for (const auto& [keyStr, cmd] : saved)
      {
        try
        {
          const interaction_bind_t bind = interaction_bind_t::parse(keyStr);
          this->removeBinding(bind);
          if (!cmd.empty())
          {
            this->addBinding({ .Bind = bind,
              .Commands = { cmd },
              .Group = "Custom",
              .DocCallback = [cmd]() { return std::make_pair(cmd, std::string()); },
              .Type = f3d::interactor::BindingType::OTHER,
              .Notify = true });
          }
        }
        catch (const std::exception&)
        {
        }
      }
      if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
      {
        ren->SetCheatSheetConfigured(false);
        ren->SetCommandPaletteConfigured(false);
      }
    },
    command_documentation_t{
      "reload_user_hotkeys", "re-apply custom hotkeys saved via Ctrl+H command palette" });

  this->addCommand(
    "set_blender_path",
    [&](const std::vector<std::string>& args)
    {
      if (args.empty())
      {
        const fs::path cur = F3DBlenderBridge::FindBlenderExecutable();
        log::info(cur.empty() ? "Blender executable not detected yet."
                              : ("Detected Blender: " + cur.string()));
        return;
      }
      std::string unquoted;
      for (size_t i = 0; i < args.size(); ++i)
      {
        if (i > 0)
        {
          unquoted.push_back(' ');
        }
        unquoted += args[i];
      }
      if (unquoted.size() >= 2 && unquoted.front() == '"' && unquoted.back() == '"')
      {
        unquoted = unquoted.substr(1, unquoted.size() - 2);
      }
      if (F3DBlenderBridge::SetBlenderExecutable(fs::path(unquoted)))
      {
        const std::string found = F3DBlenderBridge::FindBlenderExecutable().string();
        log::info("Blender path saved: ", found);
        this->triggerNotification("Blender path saved", found);
      }
      else
      {
        log::error("Could not find blender.exe at: ", unquoted);
        this->triggerNotification("Invalid Blender path", unquoted);
      }
    },
    command_documentation_t{
      "set_blender_path path", "set and save the path to blender.exe (or its folder)" });

  this->addCommand(
    "toggle_wireframe",
    [&](const std::vector<std::string>& args)
    {
      if (args.size() > 1)
      {
        throw interactor::invalid_args_exception(
          "Command: toggle_wireframe is expecting at most 1 argument");
      }
      if (args.empty())
      {
        this->Internals->Options.render.wireframe = !this->Internals->Options.render.wireframe;
      }
      else
      {
        this->Internals->Options.render.wireframe = options::parse<bool>(args[0]);
      }
      this->Internals->Window.UpdateDynamicOptions();
    },
    command_documentation_t{
      "toggle_wireframe [true|false]", "toggle or set wireframe rendering mode" });

#if F3D_MODULE_UI
  this->addCommand(
    "toggle_line_width_slider",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "toggle_line_width_slider");
      if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
      {
        ren->ToggleLineWidthSlider();
      }
    },
    command_documentation_t{
      "toggle_line_width_slider", "toggle bottom slider popup for render.line_width" });

  this->addCommand(
    "toggle_color_sliders",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "toggle_color_sliders");
      if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
      {
        ren->ToggleColorSliders();
      }
    },
    command_documentation_t{
      "toggle_color_sliders", "toggle bottom sliders popup for background value and edge color" });
#endif

  this->addCommand(
    "toggle_pin_hdri",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 1, "toggle_pin_hdri");
      const std::string targetPath =
        HdriPathToUtf8(utils::collapsePath(HdriPathFromUtf8(args[0])));
      const std::string targetKey = NormalizeHdriKey(targetPath);

      int foundIdx = -1;
      for (size_t i = 0; i < this->Internals->PinnedHDRIs.size(); ++i)
      {
        if (NormalizeHdriKey(this->Internals->PinnedHDRIs[i]) == targetKey)
        {
          foundIdx = static_cast<int>(i);
          break;
        }
      }

      if (foundIdx < 0)
      {
        // Pin & immediately load identically to Shift+Drop
        this->Internals->PinnedHDRIs.push_back(targetPath);
        SavePinnedHDRIsFile(this->Internals->PinnedHDRIs);
        this->Internals->ApplyHDRIFilePath(targetPath);
      }
      else
      {
        // Unpin; if none remain pinned, revert to default HDRI
        const bool wasActive = (foundIdx == this->Internals->CurrentPinnedHDRIIndex);
        this->Internals->PinnedHDRIs.erase(this->Internals->PinnedHDRIs.begin() + foundIdx);
        SavePinnedHDRIsFile(this->Internals->PinnedHDRIs);

        if (this->Internals->PinnedHDRIs.empty())
        {
          this->Internals->RevertToDefaultHDRI();
        }
        else if (wasActive)
        {
          const int nextIdx = foundIdx % static_cast<int>(this->Internals->PinnedHDRIs.size());
          this->Internals->ApplyHDRIFilePath(this->Internals->PinnedHDRIs[nextIdx]);
        }
        else
        {
          this->Internals->PushHDRIStateToRenderer();
          this->Internals->Window.render();
        }
      }
    },
    command_documentation_t{
      "toggle_pin_hdri path", "pin or unpin an HDRI file and load/revert HDRI" });

  this->addCommand(
    "load_previous_hdri",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "load_previous_hdri");
      if (this->Internals->PinnedHDRIs.empty())
      {
        this->Internals->RevertToDefaultHDRI();
        return;
      }
      const int n = static_cast<int>(this->Internals->PinnedHDRIs.size());
      const int cur = this->Internals->CurrentPinnedHDRIIndex;
      const int nextIdx = (cur < 0) ? (n - 1) : ((cur - 1 + n) % n);
      this->Internals->ApplyHDRIFilePath(this->Internals->PinnedHDRIs[nextIdx]);
    },
    command_documentation_t{ "load_previous_hdri", "load the previous pinned HDRI" });

  this->addCommand(
    "load_next_hdri",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "load_next_hdri");
      if (this->Internals->PinnedHDRIs.empty())
      {
        this->Internals->RevertToDefaultHDRI();
        return;
      }
      const int n = static_cast<int>(this->Internals->PinnedHDRIs.size());
      const int cur = this->Internals->CurrentPinnedHDRIIndex;
      const int nextIdx = (cur < 0) ? 0 : ((cur + 1) % n);
      this->Internals->ApplyHDRIFilePath(this->Internals->PinnedHDRIs[nextIdx]);
    },
    command_documentation_t{ "load_next_hdri", "load the next pinned HDRI" });

  this->addCommand(
    "clear_hdri_group",
    [&](const std::vector<std::string>& args)
    {
      check_args(args, 0, "clear_hdri_group");
      this->Internals->PinnedHDRIs.clear();
      SavePinnedHDRIsFile(this->Internals->PinnedHDRIs);
      this->Internals->RevertToDefaultHDRI();
    },
    command_documentation_t{
      "clear_hdri_group", "clear all pinned HDRIs and revert to default HDRI" });

  this->addCommand(
    "rotate_skybox",
    [&](const std::vector<std::string>& args)
    {
      double angleDeg = 10.0;
      if (!args.empty())
      {
        check_args(args, 1, "rotate_skybox");
        angleDeg = options::parse<double>(args[0]);
      }
      if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
      {
        ren->RotateEnvironment(angleDeg);
        this->Internals->Window.render();
      }
    },
    command_documentation_t{
      "rotate_skybox [degrees]", "rotate skybox and HDRI environment horizontally" });

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::addCommand(const std::string& action,
  std::function<void(const std::vector<std::string>&)> callback,
  std::optional<command_documentation_t> doc,
  std::function<std::vector<std::string>(const std::vector<std::string>&)> completionCallback)
{
  const auto [it, success] = this->Internals->Commands.insert(
    { action, { std::move(callback), std::move(doc), std::move(completionCallback) } });
  if (!success)
  {
    throw interactor::already_exists_exception(
      "Could not add a command callback for action: " + it->first + " as it already exists.");
  }
  if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
  {
    ren->SetCommandPaletteConfigured(false);
  }
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::removeCommand(const std::string& action)
{
  this->Internals->Commands.erase(action);
  if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
  {
    ren->SetCommandPaletteConfigured(false);
  }
  return *this;
}

//----------------------------------------------------------------------------
std::vector<std::string> interactor_impl::getCommandActions() const
{
  std::vector<std::string> actions;
  for (const auto& [action, callbacks] : this->Internals->Commands)
  {
    actions.emplace_back(action);
  }
  return actions;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerEventLoop(double deltaTime)
{
  this->Internals->EventLoop(deltaTime);
  return *this;
}

//----------------------------------------------------------------------------
bool interactor_impl::triggerCommand(std::string_view command, bool keepComments)
{
  log::debug("Command: ", command);

  // Resolve Alias Before Tokenizing
  auto aliasIt = this->Internals->AliasMap.find(std::string(command));
  if (aliasIt != this->Internals->AliasMap.end())
  {
    command = aliasIt->second;
  }

  std::vector<std::string> tokens;
  try
  {
    tokens = utils::tokenize(command, keepComments);
  }
  catch (const utils::tokenize_exception&)
  {
    log::error("Command: unable to tokenize command:\"", command, "\", ignoring");
    return false;
  }

  if (tokens.empty())
  {
    return true;
  }

  const std::string& action = tokens[0];
  try
  {
    // Find the right command to call
    auto callbackIt = this->Internals->Commands.find(action);
    if (callbackIt != this->Internals->Commands.end())
    {
      callbackIt->second.Callback({ tokens.begin() + 1, tokens.end() });

      vtkF3DRenderer* ren = this->Internals->Window.GetRenderer();
      ren->SetCheatSheetConfigured(false);

      return true;
    }
    else
    {
      log::error("Command: \"", action, "\" is not recognized, ignoring");
      return false;
    }
  }
  catch (const f3d::options::incompatible_exception&)
  {
    log::error("Command: provided args in command: \"", command,
      "\" are not compatible with action: \"", action, "\", ignoring");
  }
  catch (const f3d::options::inexistent_exception&)
  {
    log::error("Command: provided args in command: \"", command,
      "\" point to an inexistent option, ignoring");
  }
  catch (const f3d::options::no_value_exception&)
  {
    log::error("Command: provided args in command: \"", command,
      "\" point to an option without a value, ignoring");
  }
  catch (const f3d::options::parsing_exception&)
  {
    log::error("Command: provided args in command: \"", command,
      "\" cannot be parsed into an option, ignoring");
  }
  catch (const interactor::invalid_args_exception& ex)
  {
    log::error(ex.what(), " Ignoring.");
  }
  catch (const std::exception& ex)
  {
    throw interactor::command_runtime_exception(ex.what());
  }
  return false;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::initBindings()
{
  this->Internals->Bindings.clear();
  this->Internals->GroupedBinds.clear();
  this->Internals->OrderedBindGroups.clear();
  f3d::options& opts = this->Internals->Options;

  // Define lambdas used for documentation

  // Shorten a long name
  auto shortName = [](const std::string& name, int maxChar)
  {
    if (name.size() <= static_cast<size_t>(maxChar) || maxChar <= 3)
    {
      return name;
    }
    else
    {
      return name.substr(0, maxChar - 3) + "...";
    }
  };

  // "Cycle animation" , "animationName"
  auto docAnim = [&]() { return std::pair("Animation", this->Internals->Anim.getName()); };

  // "Cycle coloring mode" , "material/scivis/direct"
  auto docMode = [&]() { return std::pair(std::string("Color mode"), opts.model.coloring); };

  // "Cycle array to color with" , "arrayName"
  auto docArray = [&]()
  {
    vtkF3DRenderer* ren = this->Internals->Window.GetRenderer();
    return std::pair("Color array", shortName(ren->ArrayToString(), 15));
  };

  // "Cycle component to color with" , "component"
  auto docComp = [&]()
  {
    vtkF3DRenderer* ren = this->Internals->Window.GetRenderer();
    return std::pair("Color component", ren->ComponentToString());
  };

  // "doc", "value"
  auto docStr = [](const std::string& doc, const std::string& val = "")
  { return std::pair(doc, val); };

  // "doc", "value"
  auto docDbl = [](const std::string& doc, const double& val)
  {
    std::stringstream valStream;
    valStream.precision(2);
    valStream << std::fixed;
    valStream << val;
    return std::pair(doc, valStream.str());
  };

  // "doc", "value/Unset"
  auto docDblOpt = [](const std::string& doc, const std::optional<double>& val)
  {
    std::stringstream valStream;
    valStream.precision(2);
    valStream << std::fixed;
    if (val.has_value())
    {
      valStream << val.value();
    }
    else
    {
      valStream << "Unset";
    }
    return std::pair(doc, valStream.str());
  };

  // "doc", "ON/OFF"
  auto docTgl = [](const std::string& doc, const bool& val)
  { return std::pair(doc, (val ? "ON" : "OFF")); };

  // "doc", "ON/OFF/Unset"
  auto docTglOpt = [](const std::string& doc, const std::optional<bool>& val)
  { return std::pair(doc, (val.has_value() ? (val.value() ? "ON" : "OFF") : "Unset")); };

  // "Cycle verbose level", "current_level"
  auto docVerbose = [&]()
  {
    return std::pair(
      "Verbose level", this->Internals->VerboseLevelToString(log::getVerboseLevel()));
  };

  // clang-format off
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "W"}, .Commands = {"cycle_animation"}, .Group = "Scene", .DocCallback = docAnim, .Type = f3d::interactor::BindingType::CYCLIC });
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "S"}, .Commands = {"cycle_coloring mode"}, .Group = "Scene", .DocCallback = docMode, .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "Y"}, .Commands = {"cycle_coloring array"}, .Group = "Scene", .DocCallback = docArray, .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding(BindingParam{.Bind = {mod_t::SHIFT, "Y"}, .Commands = {"cycle_coloring component"}, .Group = "Scene", .DocCallback = docComp, .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "P"}, .Commands = {"cycle render.effect.blending.mode"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Blending", std::cref(opts.render.effect.blending.mode)), .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "Q"}, .Commands = {"toggle render.effect.ambient_occlusion"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Ambient occlusion", std::cref(opts.render.effect.ambient_occlusion)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "A"}, .Commands = {"cycle render.effect.antialiasing.mode"},.Group = "Scene", .DocCallback = std::bind(docStr, "Anti-aliasing", std::cref(opts.render.effect.antialiasing.mode)), .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "T"}, .Commands = {"toggle render.effect.tone_mapping"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Toggle tone mapping", std::cref(opts.render.effect.tone_mapping)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "E"}, .Commands = {"toggle render.show_edges"},.Group = "Scene", .DocCallback = std::bind(docTglOpt, "Toggle edges display", std::cref(opts.render.show_edges)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding(BindingParam{.Bind = {mod_t::ALT, "E"}, .Commands = {"toggle_wireframe"}, .Group = "Scene", .DocCallback = std::bind(docTgl, "Wireframe", std::cref(opts.render.wireframe)), .Type = f3d::interactor::BindingType::TOGGLE});
#if F3D_MODULE_UI
  this->addBinding(BindingParam{.Bind = {mod_t::CTRL, "E"}, .Commands = {"toggle_line_width_slider"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Line width slider"), .Type = f3d::interactor::BindingType::OTHER, .Notify = false});
  this->addBinding(BindingParam{.Bind = {mod_t::CTRL, "B"}, .Commands = {"toggle_color_sliders"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Background & edge color sliders"), .Type = f3d::interactor::BindingType::OTHER, .Notify = false});
#endif
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "X"}, .Commands = {"toggle ui.axis"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Toggle axes display", std::cref(opts.ui.axis)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding(BindingParam{.Bind = {mod_t::NONE, "G"}, .Commands = {"toggle render.grid.enable"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Toggle grid display", std::cref(opts.render.grid.enable)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding(BindingParam{.Bind = {mod_t::SHIFT, "X"}, .Commands = {"toggle render.axes_grid.enable"}, .Group = "Scene", .DocCallback = std::bind(docTgl, "Toggle axes grid display", std::cref(opts.render.axes_grid.enable)), .Type = f3d::interactor::BindingType::TOGGLE});
#if F3D_MODULE_UI
  this->addBinding({.Bind = {mod_t::NONE, "N"}, .Commands = {"toggle ui.filename"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Filename", std::cref(opts.ui.filename)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::NONE, "M"}, .Commands = {"toggle ui.metadata"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Metadata", std::cref(opts.ui.metadata)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::SHIFT, "N"}, .Commands = {"toggle ui.hdri_filename"},.Group = "Scene", .DocCallback = std::bind(docTgl, "HDRI filename", std::cref(opts.ui.hdri_filename)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::NONE, "H"}, .Commands = {"toggle ui.scene_hierarchy.enable"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Scene hierarchy", std::cref(opts.ui.scene_hierarchy.enable)), .Type = f3d::interactor::BindingType::TOGGLE});
#endif
#if F3D_MODULE_RAYTRACING || F3D_MODULE_ANARI
  this->addBinding({.Bind = {mod_t::NONE, "R"}, .Commands = {"cycle render.mode"},.Group = "Scene", .DocCallback = std::bind(docStr, "Rendering mode", std::cref(opts.render.mode)), .Type = f3d::interactor::BindingType::CYCLIC});
#endif
  this->addBinding({.Bind = {mod_t::NONE, "V"}, .Commands = {"toggle_volume_rendering"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Volume rendering", std::cref(opts.model.volume.enable)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::CTRL, "N"}, .Commands = {"toggle model.normal_glyphs.enable"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Normal glyphs", std::cref(opts.model.normal_glyphs.enable)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::NONE, "O"}, .Commands = {"cycle model.point_sprites.type"},.Group = "Scene", .DocCallback = std::bind(docStr, "Point sprites", std::cref(opts.model.point_sprites.type)), .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding({.Bind = {mod_t::NONE, "K"}, .Commands = {"cycle interactor.style"},.Group = "Scene", .DocCallback = std::bind(docStr, "Interaction style", std::cref(opts.interactor.style)), .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding({.Bind = {mod_t::NONE, "F"}, .Commands = {"toggle render.hdri.ambient"},.Group = "Scene", .DocCallback = std::bind(docTgl, "HDRI ambient lighting", std::cref(opts.render.hdri.ambient)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::SHIFT, "Left"}, .Commands = {"load_previous_hdri"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Load previous pinned HDRI")});
  this->addBinding({.Bind = {mod_t::SHIFT, "Right"}, .Commands = {"load_next_hdri"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Load next pinned HDRI")});
  this->addBinding({.Bind = {mod_t::NONE, "J"}, .Commands = {"cycle render.background.skybox"},.Group = "Scene", .DocCallback = std::bind(docStr, "Skybox mode", std::cref(opts.render.background.skybox)), .Type = f3d::interactor::BindingType::CYCLIC});
  this->addBinding({.Bind = {mod_t::ALT, "Left"}, .Commands = {"rotate_skybox -10"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Rotate skybox left"), .Repeat = true});
  this->addBinding({.Bind = {mod_t::ALT, "Right"}, .Commands = {"rotate_skybox 10"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Rotate skybox right"), .Repeat = true});
  this->addBinding({.Bind = {mod_t::NONE, "L"}, .Commands = {"increase render.light.intensity"}, .Group = "Scene", .DocCallback = std::bind(docDbl, "Increase lights intensity", std::cref(opts.render.light.intensity)), .Type = f3d::interactor::BindingType::NUMERICAL, .Repeat = true});
  this->addBinding({.Bind = {mod_t::SHIFT, "L"}, .Commands = {"decrease render.light.intensity"}, .Group = "Scene", .DocCallback = std::bind(docDbl, "Decrease lights intensity", std::cref(opts.render.light.intensity)), .Type = f3d::interactor::BindingType::NUMERICAL, .Repeat = true});
  this->addBinding({.Bind = {mod_t::CTRL, "P"}, .Commands = {"increase model.color.opacity"}, .Group = "Scene", .DocCallback = std::bind(docDblOpt, "Increase opacity", std::cref(opts.model.color.opacity)), .Type = f3d::interactor::BindingType::NUMERICAL, .Repeat = true});
  this->addBinding({.Bind = {mod_t::SHIFT, "P"}, .Commands = {"decrease model.color.opacity"}, .Group = "Scene", .DocCallback = std::bind(docDblOpt, "Decrease opacity", std::cref(opts.model.color.opacity)), .Type = f3d::interactor::BindingType::NUMERICAL, .Repeat = true});
  this->addBinding({.Bind = {mod_t::SHIFT, "A"}, .Commands = {"toggle render.armature.enable"},.Group = "Scene", .DocCallback = std::bind(docTgl, "Armature", std::cref(opts.render.armature.enable)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::ANY, "1"}, .Commands = {"set_camera front"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Front View camera")});
  this->addBinding({.Bind = {mod_t::ANY, "2"}, .Commands = {"elevation_camera -90"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Rotate camera down")});
  this->addBinding({.Bind = {mod_t::ANY, "3"}, .Commands = {"set_camera right"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Right View camera")});
  this->addBinding({.Bind = {mod_t::ANY, "4"}, .Commands = {"roll_camera -90"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Rotate camera right")});
  this->addBinding({.Bind = {mod_t::ANY, "5"}, .Commands = {"toggle scene.camera.orthographic"}, .Group = "Camera", .DocCallback = std::bind(docTglOpt, "Orthographic Projection", std::cref(opts.scene.camera.orthographic)), .Type = f3d::interactor::BindingType::TOGGLE});
  this->addBinding({.Bind = {mod_t::ANY, "6"}, .Commands = {"roll_camera 90"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Rotate camera left")});
  this->addBinding({.Bind = {mod_t::ANY, "7"}, .Commands = {"set_camera top"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Top View camera")});
  this->addBinding({.Bind = {mod_t::ANY, "8"}, .Commands = {"elevation_camera 90"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Rotate camera up")});
  this->addBinding({.Bind = {mod_t::ANY, "9"}, .Commands = {"set_camera isometric"}, .Group = "Camera", .DocCallback = std::bind(docStr, "Isometric View camera")});
  this->addBinding({.Bind = {mod_t::CTRL, "Y"}, .Commands = {"set scene.up_direction +Y"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Set scene up direction to +Y")});
  this->addBinding({.Bind = {mod_t::CTRL, "Z"}, .Commands = {"set scene.up_direction +Z"}, .Group = "Scene", .DocCallback = std::bind(docStr, "Set scene up direction to +Z")});
#if F3D_MODULE_UI
  this->addBinding({.Bind = {mod_t::NONE, "F1"}, .Commands = {"toggle ui.cheatsheet"}, .Group = "Others", .DocCallback = std::bind(docStr, "Cheatsheet"), .Type = f3d::interactor::BindingType::OTHER, .Notify = true});
  this->addBinding({.Bind = {mod_t::NONE, "Escape"}, .Commands = {"toggle ui.console"}, .Group = "Others", .DocCallback = std::bind(docStr, "Console"), .Type = f3d::interactor::BindingType::OTHER, .Notify = true});
  this->addBinding({.Bind = {mod_t::ANY, "Colon"}, .Commands = {"toggle ui.minimal_console"}, .Group = "Others", .DocCallback = std::bind(docStr, "Minimal console"), .Type = f3d::interactor::BindingType::OTHER, .Notify = true});
#endif
  this->addBinding({.Bind = {mod_t::CTRL, "Q"}, .Commands = {"stop_interactor"}, .Group = "Others", .DocCallback = std::bind(docStr, "Stop the interactor"), .Type = f3d::interactor::BindingType::OTHER, .Notify = true});
  this->addBinding({.Bind = {mod_t::NONE, "Return"}, .Commands = {"reset_camera"}, .Group = "Others", .DocCallback = std::bind(docStr, "Reset camera to initial parameters")});
  this->addBinding({.Bind = {mod_t::NONE, "Space"}, .Commands = {"toggle_animation"}, .Group = "Others", .DocCallback = std::bind(docStr, "Play/Pause animation if any")});
  this->addBinding({.Bind = {mod_t::CTRL_SHIFT, "Space"}, .Commands = {"toggle_animation_backward"}, .Group = "Others", .DocCallback = std::bind(docStr, "Play/Pause animation backward if any")});
  this->addBinding({.Bind = {mod_t::NONE, "Drop"}, .Commands = {"add_files"}, .Group = "Others", .DocCallback = std::bind(docStr, "Add files to the scene"), .Type = f3d::interactor::BindingType::OTHER, .Notify = true});
  this->addBinding({.Bind = {mod_t::SHIFT, "V"}, .Commands = {"cycle_verbose_level"}, .Group = "Others", .DocCallback = docVerbose, .Type  =  f3d::interactor::BindingType::CYCLIC});
  // clang-format on

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::addBinding(BindingParam binding)
{
  const auto [it, success] = this->Internals->Bindings.insert({ binding.Bind,
    { .CommandVector = std::move(binding.Commands),
      .DocumentationCallback = std::move(binding.DocCallback),
      .Type = binding.Type,
      .Notify = binding.Notify,
      .Repeat = binding.Repeat } });
  if (!success)
  {
    throw interactor::already_exists_exception(
      "Could not add interaction commands for interaction: " + binding.Bind.format() +
      " as it already exists.");
  }
  else
  {
    // Add the bind to the group
    auto groupIt = this->Internals->GroupedBinds.emplace(std::move(binding.Group), binding.Bind);
    if (this->Internals->GroupedBinds.count(groupIt->first) == 1)
    {
      // Add the group in order if first addition
      this->Internals->OrderedBindGroups.emplace_back(groupIt->first);
    }
  }
  if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
  {
    ren->SetCommandPaletteConfigured(false);
  }
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::removeBinding(const interaction_bind_t& bind)
{
  this->Internals->Bindings.erase(bind);

  // Look for the group of the removed bind
  auto it = std::ranges::find_if(
    this->Internals->GroupedBinds, [&](const auto& pair) { return pair.second == bind; });

  if (it != this->Internals->GroupedBinds.end())
  {
    // Binds are unique
    // Erase the bind entry in the group
    const std::string group = it->first;
    this->Internals->GroupedBinds.erase(it);
    if (this->Internals->GroupedBinds.count(group) == 0)
    {
      // If it was the last one, remove it from the ordered group
      // We know the group is present and unique in the vector, so only erase once
      auto vecIt = std::ranges::find(this->Internals->OrderedBindGroups, group);
      assert(vecIt != this->Internals->OrderedBindGroups.end());
      this->Internals->OrderedBindGroups.erase(vecIt);
    }
  }
  if (vtkF3DRenderer* ren = this->Internals->Window.GetRenderer())
  {
    ren->SetCommandPaletteConfigured(false);
  }
  return *this;
}

//----------------------------------------------------------------------------
std::vector<vtkF3DUIActor::CommandPaletteEntry>
interactor_impl::BuildCommandPaletteEntries() const
{
  std::vector<vtkF3DUIActor::CommandPaletteEntry> entries;
  std::unordered_set<std::string> seenCommands;

  // 1. All currently bound interactions (showing their active hotkeys & docs)
  for (const std::string& group : this->Internals->OrderedBindGroups)
  {
    for (auto [it, rangeEnd] = this->Internals->GroupedBinds.equal_range(group); it != rangeEnd;
         ++it)
    {
      const interaction_bind_t& bind = it->second;
      const auto bindIt = this->Internals->Bindings.find(bind);
      if (bindIt == this->Internals->Bindings.end() || bindIt->second.CommandVector.empty())
      {
        continue;
      }

      const std::string& cmdStr = bindIt->second.CommandVector.front();

      std::string docStr;
      if (bindIt->second.DocumentationCallback)
      {
        docStr = bindIt->second.DocumentationCallback().first;
      }

      vtkF3DUIActor::CommandPaletteEntry entry;
      entry.Command = cmdStr;
      entry.Usage = cmdStr;
      entry.Description = docStr;
      entry.Group = group;
      entry.CurrentBind = bind.format();
      entry.HasArgsPlaceholder = false;
      entries.push_back(std::move(entry));
      seenCommands.insert(cmdStr);
    }
  }

  // 2. All registered command actions (including unbound commands and parameterized actions)
  for (const auto& [action, info] : this->Internals->Commands)
  {
    std::string usage = action;
    std::string desc;
    if (info.Documentation)
    {
      usage = info.Documentation->first;
      desc = info.Documentation->second;
    }

    bool hasRequiredArgs = false;
    const size_t sp = usage.find(' ');
    if (sp != std::string::npos && sp + 1 < usage.size() && usage[sp + 1] != '[')
    {
      hasRequiredArgs = true;
    }

    if (!hasRequiredArgs && seenCommands.find(action) != seenCommands.end())
    {
      continue;
    }

    vtkF3DUIActor::CommandPaletteEntry entry;
    entry.Command = action;
    entry.Usage = usage;
    entry.Description = desc;
    entry.Group = "Command";
    entry.CurrentBind = "";
    entry.HasArgsPlaceholder = hasRequiredArgs;
    entries.push_back(std::move(entry));
    seenCommands.insert(action);
  }

  // 3. Unbound toggleable boolean options (including optional bools like model.unlit) and cyclable enum options
  for (const std::string& opt : this->Internals->Options.getAllNames())
  {
    try
    {
      if (this->Internals->Options.getType(opt) == f3d::options::option_type::BOOL)
      {
        const std::string cmd = "toggle " + opt;
        if (seenCommands.find(cmd) == seenCommands.end())
        {
          vtkF3DUIActor::CommandPaletteEntry entry;
          entry.Command = cmd;
          entry.Usage = cmd;
          entry.Description = "Toggle " + opt;
          entry.Group = "Option";
          entry.HasArgsPlaceholder = false;
          entries.push_back(std::move(entry));
          seenCommands.insert(cmd);
        }
        continue;
      }
    }
    catch (const std::exception&)
    {
    }

    if (this->Internals->Options.hasDomain(opt) &&
      this->Internals->Options.getDomainStyle(opt) == f3d::options::domain_style::ENUM)
    {
      const std::string cmd = "cycle " + opt;
      if (seenCommands.find(cmd) == seenCommands.end())
      {
        vtkF3DUIActor::CommandPaletteEntry entry;
        entry.Command = cmd;
        entry.Usage = cmd;
        entry.Description = "Cycle " + opt;
        entry.Group = "Option";
        entry.HasArgsPlaceholder = false;
        entries.push_back(std::move(entry));
        seenCommands.insert(cmd);
      }
    }
  }

  return entries;
}

//----------------------------------------------------------------------------
void interactor_impl::SyncHDRIState()
{
  this->Internals->CaptureDefaultHDRIIfNeeded();
  this->Internals->PushHDRIStateToRenderer();
}

//----------------------------------------------------------------------------
std::vector<std::string> interactor_impl::getBindGroups() const
{
  return this->Internals->OrderedBindGroups;
}

//----------------------------------------------------------------------------
std::vector<interaction_bind_t> interactor_impl::getBindsForGroup(std::string group) const
{
  std::vector<interaction_bind_t> output;
  for (auto [it, rangeEnd] = this->Internals->GroupedBinds.equal_range(group); it != rangeEnd; ++it)
  {
    output.emplace_back(it->second);
  }
  if (output.size() == 0)
  {
    throw interactor_impl::does_not_exists_exception(
      std::string("Bind: There is no binds for ") + group + " group");
  }
  return output;
}

//----------------------------------------------------------------------------
std::vector<interaction_bind_t> interactor_impl::getBinds() const
{
  std::vector<interaction_bind_t> output;
  for (const auto& [bind, command] : this->Internals->Bindings)
  {
    output.emplace_back(bind);
  }
  return output;
}

//----------------------------------------------------------------------------
std::pair<std::string, std::string> interactor_impl::getBindingDocumentation(
  const interaction_bind_t& bind) const
{
  const auto& it = this->Internals->Bindings.find(bind);
  if (it == this->Internals->Bindings.end())
  {
    throw interactor_impl::does_not_exists_exception(
      std::string("Bind: ") + bind.format() + " does not exists");
  }

  const auto& docFunc = it->second.DocumentationCallback;
  return docFunc ? docFunc() : std::make_pair(std::string(), std::string());
}

//----------------------------------------------------------------------------
f3d::interactor::BindingType interactor_impl::getBindingType(const interaction_bind_t& bind) const
{
  const auto& it = this->Internals->Bindings.find(bind);
  if (it == this->Internals->Bindings.end())
  {
    throw interactor_impl::does_not_exists_exception(
      std::string("Bind: ") + bind.format() + " does not exists");
  }
  return it->second.Type;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerNotification(
  std::string desc, std::string value, double duration)
{
  if (!desc.empty())
  {
    this->Internals->AddNotification(desc, value, {}, duration);
  }

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::setNotificationCallback(
  std::function<bool(const std::string&, const std::string&, const std::string&, double)> callback)
{
  this->Internals->NotificationCallback = std::move(callback);
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerModUpdate(InputModifier mod)
{
  this->Internals->VTKInteractor->SetControlKey(
    mod == InputModifier::CTRL || mod == InputModifier::CTRL_SHIFT);
  this->Internals->VTKInteractor->SetShiftKey(
    mod == InputModifier::SHIFT || mod == InputModifier::CTRL_SHIFT);
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerMouseButton(InputAction action, MouseButton button)
{
  unsigned long event = vtkCommand::AnyEvent;

  switch (button)
  {
    case MouseButton::LEFT:
      event = action == InputAction::PRESS ? vtkCommand::LeftButtonPressEvent
                                           : vtkCommand::LeftButtonReleaseEvent;
      break;
    case MouseButton::RIGHT:
      event = action == InputAction::PRESS ? vtkCommand::RightButtonPressEvent
                                           : vtkCommand::RightButtonReleaseEvent;
      break;
    case MouseButton::MIDDLE:
      event = action == InputAction::PRESS ? vtkCommand::MiddleButtonPressEvent
                                           : vtkCommand::MiddleButtonReleaseEvent;
      break;
  }

  this->Internals->VTKInteractor->InvokeEvent(event, nullptr);

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerMousePosition(double xpos, double ypos)
{
  this->Internals->VTKInteractor->SetEventInformationFlipY(xpos, ypos);
  this->Internals->VTKInteractor->InvokeEvent(vtkCommand::MouseMoveEvent, nullptr);
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerMouseWheel(WheelDirection direction)
{
  switch (direction)
  {
    case WheelDirection::LEFT:
      this->Internals->VTKInteractor->InvokeEvent(vtkCommand::MouseWheelLeftEvent, nullptr);
      break;
    case WheelDirection::RIGHT:
      this->Internals->VTKInteractor->InvokeEvent(vtkCommand::MouseWheelRightEvent, nullptr);
      break;
    case WheelDirection::FORWARD:
      this->Internals->VTKInteractor->InvokeEvent(vtkCommand::MouseWheelForwardEvent, nullptr);
      break;
    case WheelDirection::BACKWARD:
      this->Internals->VTKInteractor->InvokeEvent(vtkCommand::MouseWheelBackwardEvent, nullptr);
      break;
  }

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerKeyboardKey(InputAction action, std::string_view keySym)
{
  if (!keySym.empty())
  {
    this->Internals->VTKInteractor->SetKeySym(keySym.data());

    this->Internals->VTKInteractor->InvokeEvent(
      action == InputAction::PRESS ? vtkCommand::KeyPressEvent : vtkCommand::KeyReleaseEvent,
      nullptr);
  }

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::triggerTextCharacter(unsigned int codepoint)
{
  this->Internals->VTKInteractor->SetKeyCode(codepoint);
  this->Internals->VTKInteractor->InvokeEvent(vtkCommand::CharEvent, nullptr);

  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::enableCameraMovement()
{
  this->Internals->Style->SetCameraMovementDisabled(false);
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::disableCameraMovement()
{
  this->Internals->Style->SetCameraMovementDisabled(true);
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::setEventLoopUserCallback(
  std::function<void(interactor_state_t)> userCallback)
{
  if (this->Internals->EventLoopObserverId != -1)
  {
    log::info("Cannot set event loop user callback after the event loop has started");
    return *this;
  }

  this->Internals->EventLoopUserCallback = std::move(userCallback);
  return *this;
}

//----------------------------------------------------------------------------
bool interactor_impl::playInteraction(const fs::path& file, double loopTime)
{
  try
  {
    if (!fs::exists(file))
    {
      log::error("Interaction record file to play does not exist ", file.string());
      return false;
    }

    // Make sure the recorder is off and streams are cleared
    this->Internals->Recorder->Off();
    this->Internals->Recorder->Clear();

    const bool loop = this->Internals->StartEventLoop(loopTime);
    this->Internals->Recorder->SetFileName(file.string().c_str());

#if VTK_VERSION_NUMBER >= VTK_VERSION_CHECK(9, 7, 20260925)
    // Tell the VTK event recorder to handle stream versions < 1.3 for old repeat count behavior
    // compatibility
    this->Internals->Recorder->OldRepeatCountWorkAroundOn();
#endif
    this->Internals->Recorder->Play();

    if (loop)
    {
      this->Internals->StopEventLoop();
    }
  }
  catch (const fs::filesystem_error& ex)
  {
    log::error("Could not play recording: ", ex.what());
    return false;
  }

  // Recorder can stop the interactor, make sure it is still running
  if (this->Internals->VTKInteractor->GetDone())
  {
    log::error("Interactor has been stopped");
    return false;
  }

  return true;
}

//----------------------------------------------------------------------------
bool interactor_impl::recordInteraction(const fs::path& file)
{
  if (file.empty())
  {
    log::error("No interaction record file provided");
    return false;
  }

  try
  {
    // Ensure parent directories exists if not empty
    const fs::path parent = file.parent_path();
    if (!parent.empty())
    {
      fs::create_directories(parent);
    }

    // Make sure the recorder is off and streams are cleared
    this->Internals->Recorder->Off();
    this->Internals->Recorder->Clear();

    this->Internals->Recorder->SetFileName(file.string().c_str());
    this->Internals->Recorder->On();
    this->Internals->Recorder->Record();
  }
  catch (const fs::filesystem_error& ex)
  {
    log::error("Could not record: ", ex.what());
    return false;
  }

  return true;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::start(double loopTime)
{
  if (this->Internals->StartEventLoop(loopTime))
  {
    this->Internals->VTKInteractor->Start();
  }
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::stop()
{
  if (this->Internals->StopEventLoop())
  {
    this->Internals->VTKInteractor->ExitCallback();
  }
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::requestRender()
{
  this->Internals->RenderRequested = true;
  return *this;
}

//----------------------------------------------------------------------------
interactor& interactor_impl::requestStop()
{
  this->Internals->StopRequested = true;
  return *this;
}

//----------------------------------------------------------------------------
// OpenXR not tested yet
// LCOV_EXCL_START
void interactor_impl::SetXRResourcesDirectory(const std::string& actionsManifestDirectory)
{
#if F3D_MODULE_OPENXR
  vtkOpenXRRenderWindowInteractor* xrInteractor =
    vtkOpenXRRenderWindowInteractor::SafeDownCast(this->Internals->VTKInteractor);
  xrInteractor->SetActionManifestDirectory(actionsManifestDirectory);
#else
  (void)actionsManifestDirectory; // do nothing if OpenXR is not enabled
#endif
}
// LCOV_EXCL_STOP

//----------------------------------------------------------------------------
void interactor_impl::SetInteractorOn(vtkInteractorObserver* observer)
{
  observer->SetInteractor(this->Internals->VTKInteractor);
}

//----------------------------------------------------------------------------
void interactor_impl::UpdateRendererAfterInteraction()
{
  this->Internals->Style->UpdateRendererAfterInteraction();
}

//----------------------------------------------------------------------------
void interactor_impl::ResetTemporaryUp()
{
  this->Internals->Style->ResetTemporaryUp();
}

//----------------------------------------------------------------------------
void interactor_impl::SetCommandBuffer(const char* command)
{
  // XXX This replace previous command buffer, it should be improved
  this->Internals->CommandBuffer = command;
}
}

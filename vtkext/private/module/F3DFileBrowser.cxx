#include "F3DFileBrowser.h"

#include "F3DBlenderBridge.h"
#include "F3DStyle.h"

#include <vtkImageData.h>
#include <vtkImageReader2.h>
#include <vtkImageReader2Factory.h>
#include <vtkNew.h>
#include <vtkOpenGLRenderWindow.h>
#include <vtkPNGReader.h>
#include <vtkPNGWriter.h>
#include <vtkSmartPointer.h>
#include <vtkTextureObject.h>

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <list>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
constexpr int THUMB_RESOLUTION = 128;
constexpr size_t MAX_GPU_TEXTURES = 256;
constexpr int MAX_UPLOADS_PER_FRAME = 4;
constexpr float MIN_PANEL_WIDTH = 190.f;
constexpr float MAX_PANEL_WIDTH = 560.f;

#ifdef _WIN32
std::wstring Utf8ToWide(const std::string& utf8)
{
  if (utf8.empty())
  {
    return {};
  }
  const int len = MultiByteToWideChar(
    CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (len <= 0)
  {
    return {};
  }
  std::wstring out(static_cast<size_t>(len), L'\0');
  MultiByteToWideChar(
    CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
  return out;
}

std::string WideToUtf8(const std::wstring& wide)
{
  if (wide.empty())
  {
    return {};
  }
  const int len = WideCharToMultiByte(
    CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
  if (len <= 0)
  {
    return {};
  }
  std::string out(static_cast<size_t>(len), '\0');
  WideCharToMultiByte(
    CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
  return out;
}

fs::path PathFromUtf8(const std::string& utf8)
{
  return fs::path(Utf8ToWide(utf8));
}

std::string PathToUtf8(const fs::path& p)
{
  return WideToUtf8(p.wstring());
}

std::wstring GetCurrentExecutablePathW()
{
  std::wstring buf(MAX_PATH, L'\0');
  for (;;)
  {
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0)
    {
      return {};
    }
    if (n < buf.size() - 1)
    {
      buf.resize(n);
      return buf;
    }
    buf.resize(buf.size() * 2);
  }
}

std::vector<std::string> GetWindowsDrives()
{
  std::vector<std::string> drives;
  const DWORD mask = GetLogicalDrives();
  for (int i = 0; i < 26; ++i)
  {
    if (mask & (1u << i))
    {
      std::string drive;
      drive.push_back(static_cast<char>('A' + i));
      drive += ":\\";
      drives.push_back(drive);
    }
  }
  return drives;
}
#else
fs::path PathFromUtf8(const std::string& utf8)
{
  return fs::path(utf8);
}

std::string PathToUtf8(const fs::path& p)
{
  return p.string();
}

std::string GetCurrentExecutablePath()
{
  std::array<char, 4096> buf{};
  const ssize_t n = readlink("/proc/self/exe", buf.data(), buf.size() - 1);
  if (n > 0)
  {
    return std::string(buf.data(), static_cast<size_t>(n));
  }
  return {};
}
#endif

std::string ToLowerAscii(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(),
    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

bool ContainsCaseInsensitive(const std::string& haystack, const std::string& needle)
{
  if (needle.empty())
  {
    return true;
  }
  return ToLowerAscii(haystack).find(ToLowerAscii(needle)) != std::string::npos;
}

bool IsHDRIExtension(const fs::path& p)
{
  const std::string ext = ToLowerAscii(PathToUtf8(p.extension()));
  return ext == ".hdr" || ext == ".exr";
}

bool IsSupported3DExtension(const fs::path& p)
{
  static const std::unordered_set<std::string> exts = {
    ".glb", ".gltf", ".obj", ".stl", ".ply", ".fbx", ".3ds", ".dae", ".off", ".pts",
    ".vtk", ".vtp", ".vtu", ".vti", ".vtr", ".vts", ".vtm", ".vtpc", ".vtpd",
    ".mhd", ".mha", ".nrrd", ".step", ".stp", ".iges", ".igs", ".brep",
    ".abc", ".usd", ".usda", ".usdc", ".usdz", ".drc", ".splat", ".vdb", ".ifc",
    ".x", ".blend", ".lwo", ".ac", ".ase", ".b3d", ".cob", ".irr",
    ".md2", ".md3", ".md5mesh", ".nff", ".raw", ".smd", ".wrl", ".x3d",
    ".3mf", ".ex2", ".e", ".g", ".gml", ".las", ".laz", ".hdf", ".nc", ".cdf"
  };
  return exts.find(ToLowerAscii(PathToUtf8(p.extension()))) != exts.end();
}

std::string HashKey64(const std::string& input)
{
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : input)
  {
    hash ^= static_cast<std::uint64_t>(c);
    hash *= 1099511628211ULL;
  }
  std::ostringstream oss;
  oss << std::hex << std::setfill('0') << std::setw(16) << hash;
  return oss.str();
}

fs::path GetThumbnailCacheDir()
{
  fs::path base;
#ifdef _WIN32
  std::wstring localAppData(32768, L'\0');
  const DWORD len = GetEnvironmentVariableW(
    L"LOCALAPPDATA", localAppData.data(), static_cast<DWORD>(localAppData.size()));
  if (len > 0 && len < localAppData.size())
  {
    localAppData.resize(len);
    base = fs::path(localAppData) / L"f3d" / L"thumbcache";
  }
#else
  if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
  {
    base = fs::path(xdg) / "f3d" / "thumbcache";
  }
  else if (const char* home = std::getenv("HOME"); home && *home)
  {
    base = fs::path(home) / ".cache" / "f3d" / "thumbcache";
  }
#endif
  if (base.empty())
  {
    std::error_code ec;
    base = fs::temp_directory_path(ec) / "f3d_thumbcache";
  }
  std::error_code ec;
  fs::create_directories(base, ec);
  return base;
}

std::string MakeCacheKey(const fs::path& filePath, std::uintmax_t fileSize, std::int64_t mtimeTicks)
{
  std::ostringstream oss;
  oss << PathToUtf8(filePath) << "|" << fileSize << "|" << mtimeTicks << "|" << THUMB_RESOLUTION;
  return HashKey64(oss.str());
}

bool DecodePngToRgba(
  const fs::path& pngPath, int& outWidth, int& outHeight, std::vector<unsigned char>& outRgba)
{
  std::error_code ec;
  if (!fs::is_regular_file(pngPath, ec))
  {
    return false;
  }

  vtkNew<vtkPNGReader> reader;
  reader->SetFileName(PathToUtf8(pngPath).c_str());
  reader->Update();

  vtkImageData* img = reader->GetOutput();
  if (!img)
  {
    return false;
  }

  int dims[3] = { 0, 0, 0 };
  img->GetDimensions(dims);
  const int comps = img->GetNumberOfScalarComponents();
  if (dims[0] <= 0 || dims[1] <= 0 || (comps != 3 && comps != 4) ||
    img->GetScalarType() != VTK_UNSIGNED_CHAR)
  {
    return false;
  }

  const auto* src = static_cast<const unsigned char*>(img->GetScalarPointer());
  if (!src)
  {
    return false;
  }

  outWidth = dims[0];
  outHeight = dims[1];
  const size_t pixelCount = static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight);
  outRgba.resize(pixelCount * 4);

  if (comps == 4)
  {
    std::copy(src, src + pixelCount * 4, outRgba.begin());
  }
  else
  {
    for (size_t i = 0; i < pixelCount; ++i)
    {
      outRgba[i * 4 + 0] = src[i * 3 + 0];
      outRgba[i * 4 + 1] = src[i * 3 + 1];
      outRgba[i * 4 + 2] = src[i * 3 + 2];
      outRgba[i * 4 + 3] = 255;
    }
  }
  return true;
}

bool DecodeHdriThumbnailToRgba(const fs::path& hdriPath, const fs::path& finalPngPath,
  int& outWidth, int& outHeight, std::vector<unsigned char>& outRgba)
{
  std::error_code ec;
  if (!fs::is_regular_file(hdriPath, ec))
  {
    return false;
  }

  vtkSmartPointer<vtkImageReader2> reader = vtkSmartPointer<vtkImageReader2>::Take(
    vtkImageReader2Factory::CreateImageReader2(PathToUtf8(hdriPath).c_str()));
  if (!reader)
  {
    return false;
  }

  reader->SetFileName(PathToUtf8(hdriPath).c_str());
  reader->Update();
  vtkImageData* img = reader->GetOutput();
  if (!img)
  {
    return false;
  }

  int dims[3] = { 0, 0, 0 };
  img->GetDimensions(dims);
  const int comps = img->GetNumberOfScalarComponents();
  if (dims[0] <= 0 || dims[1] <= 0 || comps < 3)
  {
    return false;
  }

  const int srcW = dims[0];
  const int srcH = dims[1];
  outWidth = THUMB_RESOLUTION;
  outHeight = THUMB_RESOLUTION;
  outRgba.resize(static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight) * 4);

  vtkNew<vtkImageData> thumbImg;
  thumbImg->SetDimensions(outWidth, outHeight, 1);
  thumbImg->AllocateScalars(VTK_UNSIGNED_CHAR, 4);
  auto* dstPng = static_cast<unsigned char*>(thumbImg->GetScalarPointer());

  for (int dy = 0; dy < outHeight; ++dy)
  {
    const int sy = std::clamp(
      static_cast<int>((static_cast<double>(dy) + 0.5) * srcH / outHeight), 0, srcH - 1);
    for (int dx = 0; dx < outWidth; ++dx)
    {
      const int sx = std::clamp(
        static_cast<int>((static_cast<double>(dx) + 0.5) * srcW / outWidth), 0, srcW - 1);
      const size_t idx = (static_cast<size_t>(dy) * outWidth + dx) * 4;
      for (int c = 0; c < 3; ++c)
      {
        double v = img->GetScalarComponentAsDouble(sx, sy, 0, c);
        if (!std::isfinite(v) || v < 0.0)
        {
          v = 0.0;
        }
        // Reinhard tone-map + sRGB gamma for readable HDR/EXR thumbnails
        v = v / (1.0 + v);
        v = std::pow(std::clamp(v, 0.0, 1.0), 1.0 / 2.2);
        const unsigned char u8 = static_cast<unsigned char>(std::clamp(v * 255.0 + 0.5, 0.0, 255.0));
        outRgba[idx + c] = u8;
        dstPng[idx + c] = u8;
      }
      outRgba[idx + 3] = 255;
      dstPng[idx + 3] = 255;
    }
  }

  // Persist to disk cache atomically
  const fs::path tmpPng = finalPngPath.parent_path() / (finalPngPath.stem().string() + ".tmp.png");
  vtkNew<vtkPNGWriter> writer;
  writer->SetFileName(PathToUtf8(tmpPng).c_str());
  writer->SetInputData(thumbImg);
  writer->Write();

  fs::rename(tmpPng, finalPngPath, ec);
  if (ec)
  {
    fs::remove(finalPngPath, ec);
    ec.clear();
    fs::rename(tmpPng, finalPngPath, ec);
  }
  return true;
}

bool RunHeadlessThumbnailProcess(
  const fs::path& modelPath, const fs::path& tmpPngPath, const std::atomic<bool>& stopFlag)
{
#ifdef _WIN32
  const std::wstring exePath = GetCurrentExecutablePathW();
  if (exePath.empty())
  {
    return false;
  }

  std::wostringstream cmd;
  cmd << L"\"" << exePath << L"\""
      << L" --no-config"
      << L" --blending=none"
      << L" --anti-aliasing=none"
      << L" --camera-direction=-1,-0.5,-1"
      << L" --background-color=0.14,0.15,0.18"
      << L" --verbose=quiet"
      << L" --resolution=" << THUMB_RESOLUTION << L"," << THUMB_RESOLUTION
      << L" --output=\"" << tmpPngPath.wstring() << L"\""
      << L" \"" << modelPath.wstring() << L"\"";

  std::wstring cmdLine = cmd.str();
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;

  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
    CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
  if (!ok)
  {
    return false;
  }

  // Wait up to 15 seconds, checking stopFlag periodically so app exit stays instant
  constexpr DWORD sliceMs = 100;
  constexpr DWORD maxSlices = 150;
  bool finished = false;
  for (DWORD i = 0; i < maxSlices; ++i)
  {
    if (stopFlag.load())
    {
      TerminateProcess(pi.hProcess, 1);
      break;
    }
    const DWORD waitRes = WaitForSingleObject(pi.hProcess, sliceMs);
    if (waitRes == WAIT_OBJECT_0)
    {
      finished = true;
      break;
    }
  }

  DWORD exitCode = 1;
  if (finished)
  {
    GetExitCodeProcess(pi.hProcess, &exitCode);
  }
  else
  {
    TerminateProcess(pi.hProcess, 1);
  }

  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return finished && exitCode == 0;
#else
  const std::string exePath = GetCurrentExecutablePath();
  if (exePath.empty())
  {
    return false;
  }

  const std::string resArg =
    "--resolution=" + std::to_string(THUMB_RESOLUTION) + "," + std::to_string(THUMB_RESOLUTION);
  const std::string outArg = "--output=" + tmpPngPath.string();
  const std::string inArg = modelPath.string();

  const pid_t pid = fork();
  if (pid < 0)
  {
    return false;
  }
  if (pid == 0)
  {
    std::vector<char*> args = {
      const_cast<char*>(exePath.c_str()),
      const_cast<char*>("--no-config"),
      const_cast<char*>("--blending=none"),
      const_cast<char*>("--anti-aliasing=none"),
      const_cast<char*>("--camera-direction=-1,-0.5,-1"),
      const_cast<char*>("--background-color=0.14,0.15,0.18"),
      const_cast<char*>("--verbose=quiet"),
      const_cast<char*>(resArg.c_str()),
      const_cast<char*>(outArg.c_str()),
      const_cast<char*>(inArg.c_str()),
      nullptr
    };
    execv(exePath.c_str(), args.data());
    _exit(127);
  }

  int status = 0;
  for (int i = 0; i < 150; ++i)
  {
    if (stopFlag.load())
    {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      return false;
    }
    const pid_t res = waitpid(pid, &status, WNOHANG);
    if (res == pid)
    {
      return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  kill(pid, SIGKILL);
  waitpid(pid, &status, 0);
  return false;
#endif
}

std::string FormatBytes(std::uintmax_t bytes)
{
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(1);
  if (bytes >= 1024ULL * 1024ULL)
  {
    oss << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MB";
  }
  else if (bytes >= 1024ULL)
  {
    oss << (static_cast<double>(bytes) / 1024.0) << " KB";
  }
  else
  {
    oss << bytes << " B";
  }
  return oss.str();
}

bool IsAltKeyDown(const ImGuiIO& io)
{
  if (io.KeyAlt)
  {
    return true;
  }
#ifdef _WIN32
  return (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
#else
  return false;
#endif
}

std::string NormalizeFavKey(const std::string& pathUtf8)
{
  std::string s = pathUtf8;
  while (s.size() > 1 && (s.back() == '/' || s.back() == '\\'))
  {
#ifdef _WIN32
    if (s.size() == 3 && s[1] == ':')
    {
      break;
    }
#endif
    s.pop_back();
  }
#ifdef _WIN32
  std::replace(s.begin(), s.end(), '/', '\\');
  s = ToLowerAscii(s);
#endif
  return s;
}

std::string FavoriteDisplayName(const std::string& pathUtf8)
{
  const fs::path p = PathFromUtf8(pathUtf8);
  const std::string name = PathToUtf8(p.filename());
  return name.empty() ? pathUtf8 : name;
}

void DrawHeartIcon(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool filled)
{
  const float r = size * 0.28f;
  const ImVec2 leftC(center.x - r * 0.85f, center.y - r * 0.45f);
  const ImVec2 rightC(center.x + r * 0.85f, center.y - r * 0.45f);
  const ImVec2 bottom(center.x, center.y + r * 1.85f);

  if (filled)
  {
    dl->AddCircleFilled(leftC, r, color, 14);
    dl->AddCircleFilled(rightC, r, color, 14);
    const ImVec2 pts[4] = {
      ImVec2(center.x - r * 1.72f, center.y - r * 0.15f),
      ImVec2(center.x + r * 1.72f, center.y - r * 0.15f),
      bottom,
      ImVec2(center.x - r * 1.72f, center.y - r * 0.15f),
    };
    dl->AddTriangleFilled(pts[0], pts[1], pts[2], color);
  }
  else
  {
    // Crisp heart outline polygon
    const ImVec2 pts[10] = {
      ImVec2(center.x, center.y - r * 0.35f),
      ImVec2(center.x + r * 0.55f, center.y - r * 1.35f),
      ImVec2(center.x + r * 1.45f, center.y - r * 1.25f),
      ImVec2(center.x + r * 1.80f, center.y - r * 0.40f),
      ImVec2(center.x + r * 1.40f, center.y + r * 0.45f),
      bottom,
      ImVec2(center.x - r * 1.40f, center.y + r * 0.45f),
      ImVec2(center.x - r * 1.80f, center.y - r * 0.40f),
      ImVec2(center.x - r * 1.45f, center.y - r * 1.25f),
      ImVec2(center.x - r * 0.55f, center.y - r * 1.35f),
    };
    dl->AddPolyline(pts, 10, color, ImDrawFlags_Closed, 1.5f);
  }
}

void DrawPinIcon(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool filled)
{
  // Crisp 45-degree pushpin pointing down-left (head at top-right)
  const float s = size * 0.5f;
  const ImVec2 headA(center.x - s * 0.08f, center.y - s * 0.85f);
  const ImVec2 headB(center.x + s * 0.85f, center.y + s * 0.08f);
  const ImVec2 colA(center.x - s * 0.52f, center.y - s * 0.24f);
  const ImVec2 colB(center.x + s * 0.24f, center.y + s * 0.52f);
  const ImVec2 neckA(center.x + s * 0.06f, center.y - s * 0.54f);
  const ImVec2 neckB(center.x + s * 0.54f, center.y - s * 0.06f);
  const ImVec2 neckC(center.x + s * 0.14f, center.y + s * 0.34f);
  const ImVec2 neckD(center.x - s * 0.34f, center.y - s * 0.14f);
  const ImVec2 needleStart(center.x - s * 0.14f, center.y + s * 0.14f);
  const ImVec2 needleTip(center.x - s * 0.88f, center.y + s * 0.88f);

  if (filled)
  {
    dl->AddLine(headA, headB, color, std::max(2.0f, s * 0.38f));
    dl->AddQuadFilled(neckA, neckB, neckC, neckD, color);
    dl->AddLine(colA, colB, color, std::max(2.0f, s * 0.34f));
    dl->AddLine(needleStart, needleTip, color, std::max(1.5f, s * 0.22f));
  }
  else
  {
    dl->AddLine(headA, headB, color, 1.8f);
    dl->AddQuad(neckA, neckB, neckC, neckD, color, 1.4f);
    dl->AddLine(colA, colB, color, 1.8f);
    dl->AddLine(needleStart, needleTip, color, 1.5f);
  }
}

void DrawUpFolderIcon(ImDrawList* dl, ImVec2 imgMin, float thumbPx)
{
  const float fw = thumbPx * 0.56f;
  const float fh = thumbPx * 0.42f;
  const ImVec2 fMin(imgMin.x + (thumbPx - fw) * 0.5f, imgMin.y + (thumbPx - fh) * 0.55f);
  const ImVec2 fMax(fMin.x + fw, fMin.y + fh);
  const ImVec2 tabMin(fMin.x, fMin.y - fh * 0.22f);
  const ImVec2 tabMax(fMin.x + fw * 0.42f, fMin.y + 2.f);
  dl->AddRectFilled(tabMin, tabMax, IM_COL32(130, 165, 215, 240), 3.f);
  dl->AddRectFilled(fMin, fMax, IM_COL32(150, 185, 235, 255), 4.f);

  // Upward arrow inside the folder icon
  const float cx = (fMin.x + fMax.x) * 0.5f;
  const float cy = (fMin.y + fMax.y) * 0.5f;
  const float aw = fw * 0.22f;
  const float ah = fh * 0.28f;
  const ImU32 arrowCol = IM_COL32(30, 42, 62, 245);
  dl->AddTriangleFilled(
    ImVec2(cx, cy - ah), ImVec2(cx - aw, cy + ah * 0.1f), ImVec2(cx + aw, cy + ah * 0.1f), arrowCol);
  dl->AddRectFilled(
    ImVec2(cx - aw * 0.35f, cy), ImVec2(cx + aw * 0.35f, cy + ah), arrowCol, 1.f);
}
}

struct F3DFileBrowser::Internals
{
  struct Entry
  {
    fs::path FullPath;
    std::string NameUtf8;
    std::string FullPathUtf8;
    std::string CacheKey;
    bool IsDirectory = false;
    bool IsHdri = false;
    std::uintmax_t FileSize = 0;
    std::int64_t MTimeTicks = 0;
  };

  struct ThumbRequest
  {
    std::string CacheKey;
    fs::path ModelPath;
    std::uint64_t Generation = 0;
  };

  struct DecodedThumb
  {
    std::string CacheKey;
    int Width = 0;
    int Height = 0;
    std::vector<unsigned char> Rgba;
    bool Success = false;
  };

  struct GpuThumb
  {
    vtkSmartPointer<vtkTextureObject> Texture;
    std::list<std::string>::iterator LruIt;
  };

  Internals()
  {
    this->CacheDir = GetThumbnailCacheDir();
    this->StateFilePath = this->CacheDir.parent_path() / "browser_state.ini";
    this->LoadState();
    this->RefreshCacheStats();

    std::error_code ec;
    fs::path startDir = fs::current_path(ec);
    if (startDir.empty())
    {
#ifdef _WIN32
      startDir = fs::path(L"C:\\");
#else
      startDir = fs::path("/");
#endif
    }
    this->NavigateTo(startDir);

    this->WorkerThread = std::thread([this]() { this->WorkerLoop(); });
  }

  ~Internals()
  {
    this->StopWorker.store(true);
    {
      std::lock_guard<std::mutex> lock(this->QueueMutex);
      this->PendingRequests.clear();
    }
    this->QueueCv.notify_all();
    if (this->WorkerThread.joinable())
    {
      this->WorkerThread.join();
    }
  }

  void WorkerLoop()
  {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    for (;;)
    {
      ThumbRequest req;
      {
        std::unique_lock<std::mutex> lock(this->QueueMutex);
        this->QueueCv.wait(
          lock, [this]() { return this->StopWorker.load() || !this->PendingRequests.empty(); });
        if (this->StopWorker.load())
        {
          return;
        }
        req = std::move(this->PendingRequests.front());
        this->PendingRequests.pop_front();
      }

      if (req.Generation != this->DirectoryGeneration.load())
      {
        continue;
      }

      const fs::path finalPng = this->CacheDir / (req.CacheKey + ".png");
      DecodedThumb result;
      result.CacheKey = req.CacheKey;

      // 1. Try disk cache hit first (~1-2 ms)
      if (DecodePngToRgba(finalPng, result.Width, result.Height, result.Rgba))
      {
        result.Success = true;
      }
      // 1b. For .hdr / .exr files, decode and tone-map directly in-process and cache to PNG
      else if (IsHDRIExtension(req.ModelPath) &&
        DecodeHdriThumbnailToRgba(
          req.ModelPath, finalPng, result.Width, result.Height, result.Rgba))
      {
        result.Success = true;
        std::error_code szEc;
        const auto sz = fs::file_size(finalPng, szEc);
        if (!szEc)
        {
          this->CachedFileCount.fetch_add(1);
          this->CachedBytes.fetch_add(sz);
        }
      }
      // 1c. For uncompressed .blend files, read the embedded RGBA preview directly (<2 ms)
      else if (F3DBlenderBridge::IsBlendFile(req.ModelPath) &&
        F3DBlenderBridge::ExtractEmbeddedThumbnail(
          req.ModelPath, result.Width, result.Height, result.Rgba))
      {
        result.Success = true;
      }
      else if (!this->StopWorker.load() && req.Generation == this->DirectoryGeneration.load())
      {
        // 2. For compressed .blend files (or files without an embedded preview), convert via
        // Blender CLI into the shared GLB cache first so opening the file afterwards is instant.
        fs::path thumbSourcePath = req.ModelPath;
        bool sourceReady = true;
        if (F3DBlenderBridge::IsBlendFile(req.ModelPath))
        {
          std::string blendErr;
          thumbSourcePath =
            F3DBlenderBridge::ConvertToCachedGlb(req.ModelPath, blendErr, &this->StopWorker);
          sourceReady = !thumbSourcePath.empty();
          if (sourceReady)
          {
            this->RefreshCacheStats();
          }
        }

        // 3. Generate fast --no-config 128x128 thumbnail into temp file, then atomically rename
        const fs::path tmpPng = this->CacheDir / (req.CacheKey + ".tmp.png");
        std::error_code ec;
        fs::remove(tmpPng, ec);

        if (sourceReady && RunHeadlessThumbnailProcess(thumbSourcePath, tmpPng, this->StopWorker))
        {
          fs::rename(tmpPng, finalPng, ec);
          if (ec)
          {
            // Fallback if rename across existing file fails on Windows
            fs::remove(finalPng, ec);
            ec.clear();
            fs::rename(tmpPng, finalPng, ec);
          }
          if (!ec && DecodePngToRgba(finalPng, result.Width, result.Height, result.Rgba))
          {
            result.Success = true;
            std::error_code szEc;
            const auto sz = fs::file_size(finalPng, szEc);
            if (!szEc)
            {
              this->CachedFileCount.fetch_add(1);
              this->CachedBytes.fetch_add(sz);
            }
          }
        }
        fs::remove(tmpPng, ec);
      }

      {
        std::lock_guard<std::mutex> lock(this->ReadyMutex);
        this->ReadyThumbs.push_back(std::move(result));
      }
    }
  }

  void RefreshCacheStats()
  {
    std::uintmax_t bytes = 0;
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(this->CacheDir, ec))
    {
      std::error_code itemEc;
      if (entry.is_regular_file(itemEc) && ToLowerAscii(PathToUtf8(entry.path().extension())) == ".png")
      {
        const auto sz = entry.file_size(itemEc);
        if (!itemEc)
        {
          bytes += sz;
          ++count;
        }
      }
    }
    std::size_t blendCount = 0;
    std::uintmax_t blendBytes = 0;
    F3DBlenderBridge::GetBlendCacheStats(blendCount, blendBytes);
    this->CachedFileCount.store(count + blendCount);
    this->CachedBytes.store(bytes + blendBytes);
  }

  void ClearDiskAndMemoryCache(vtkOpenGLRenderWindow* renWin)
  {
    this->DirectoryGeneration.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(this->QueueMutex);
      this->PendingRequests.clear();
    }
    {
      std::lock_guard<std::mutex> lock(this->ReadyMutex);
      this->ReadyThumbs.clear();
    }

    this->ReleaseTextures(renWin);
    this->RequestedKeys.clear();
    this->FailedKeys.clear();

    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(this->CacheDir, ec))
    {
      std::error_code itemEc;
      if (entry.is_regular_file(itemEc))
      {
        fs::remove(entry.path(), itemEc);
      }
    }
    F3DBlenderBridge::ClearBlendCache();
    this->CachedFileCount.store(0);
    this->CachedBytes.store(0);
  }

  void ReleaseTextures(vtkOpenGLRenderWindow* renWin)
  {
    for (auto& [key, item] : this->GpuTextures)
    {
      if (item.Texture && renWin)
      {
        item.Texture->ReleaseGraphicsResources(renWin);
      }
    }
    this->GpuTextures.clear();
    this->LruOrder.clear();
  }

  void ProcessReadyUploads(vtkOpenGLRenderWindow* renWin)
  {
    int uploaded = 0;
    while (uploaded < MAX_UPLOADS_PER_FRAME)
    {
      DecodedThumb thumb;
      {
        std::lock_guard<std::mutex> lock(this->ReadyMutex);
        if (this->ReadyThumbs.empty())
        {
          break;
        }
        thumb = std::move(this->ReadyThumbs.front());
        this->ReadyThumbs.pop_front();
      }

      this->RequestedKeys.erase(thumb.CacheKey);
      if (!thumb.Success || thumb.Rgba.empty())
      {
        this->FailedKeys.insert(thumb.CacheKey);
        continue;
      }

      // Evict oldest GPU texture if we hit the VRAM cap (256 * 64 KB = ~16 MB max)
      while (this->GpuTextures.size() >= MAX_GPU_TEXTURES && !this->LruOrder.empty())
      {
        const std::string& oldestKey = this->LruOrder.back();
        auto it = this->GpuTextures.find(oldestKey);
        if (it != this->GpuTextures.end())
        {
          if (it->second.Texture && renWin)
          {
            it->second.Texture->ReleaseGraphicsResources(renWin);
          }
          this->GpuTextures.erase(it);
        }
        this->LruOrder.pop_back();
      }

      auto existing = this->GpuTextures.find(thumb.CacheKey);
      if (existing != this->GpuTextures.end())
      {
        if (existing->second.Texture && renWin)
        {
          existing->second.Texture->ReleaseGraphicsResources(renWin);
        }
        this->LruOrder.erase(existing->second.LruIt);
        this->GpuTextures.erase(existing);
      }

      vtkSmartPointer<vtkTextureObject> tex = vtkSmartPointer<vtkTextureObject>::New();
      tex->SetContext(renWin);
      tex->SetMinificationFilter(vtkTextureObject::Linear);
      tex->SetMagnificationFilter(vtkTextureObject::Linear);
      tex->SetWrapS(vtkTextureObject::ClampToEdge);
      tex->SetWrapT(vtkTextureObject::ClampToEdge);
      if (tex->Create2DFromRaw(
            thumb.Width, thumb.Height, 4, VTK_UNSIGNED_CHAR, thumb.Rgba.data()))
      {
        this->LruOrder.push_front(thumb.CacheKey);
        this->GpuTextures.emplace(
          thumb.CacheKey, GpuThumb{ tex, this->LruOrder.begin() });
      }
      ++uploaded;
    }
  }

  vtkTextureObject* LookupOrRequestThumb(const Entry& entry)
  {
    auto it = this->GpuTextures.find(entry.CacheKey);
    if (it != this->GpuTextures.end())
    {
      this->LruOrder.splice(this->LruOrder.begin(), this->LruOrder, it->second.LruIt);
      return it->second.Texture.Get();
    }

    if (this->FailedKeys.find(entry.CacheKey) != this->FailedKeys.end())
    {
      return nullptr;
    }

    if (this->RequestedKeys.find(entry.CacheKey) == this->RequestedKeys.end())
    {
      this->RequestedKeys.insert(entry.CacheKey);
      const std::uint64_t gen = this->DirectoryGeneration.load();
      {
        std::lock_guard<std::mutex> lock(this->QueueMutex);
        this->PendingRequests.push_back(ThumbRequest{ entry.CacheKey, entry.FullPath, gen });
      }
      this->QueueCv.notify_one();
    }
    return nullptr;
  }

  void NavigateTo(const fs::path& dir)
  {
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec))
    {
      return;
    }

    fs::path cleanDir = fs::weakly_canonical(dir, ec);
    if (ec || cleanDir.empty())
    {
      cleanDir = dir;
    }

    this->CurrentDir = cleanDir;
    const std::string dirUtf8 = PathToUtf8(this->CurrentDir);
    std::snprintf(this->PathInput.data(), this->PathInput.size(), "%s", dirUtf8.c_str());

    // Cancel stale thumbnail generation from the previous folder
    this->DirectoryGeneration.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(this->QueueMutex);
      this->PendingRequests.clear();
    }
    this->RequestedKeys.clear();
    this->ScanCurrentDirectory();
  }

  void ScanCurrentDirectory()
  {
    this->Entries.clear();
    std::error_code ec;
    for (const auto& dirEntry : fs::directory_iterator(
           this->CurrentDir, fs::directory_options::skip_permission_denied, ec))
    {
      std::error_code itemEc;
      const bool isDir = dirEntry.is_directory(itemEc);
      if (itemEc)
      {
        continue;
      }

      const fs::path p = dirEntry.path();
      const bool isHdri = !isDir && IsHDRIExtension(p);
      if (!isDir && !this->ShowAllFiles && !IsSupported3DExtension(p) && !isHdri)
      {
        continue;
      }

      Entry e;
      e.FullPath = p;
      e.NameUtf8 = PathToUtf8(p.filename());
      e.FullPathUtf8 = PathToUtf8(p);
      e.IsDirectory = isDir;
      e.IsHdri = isHdri;
      if (!isDir)
      {
        e.FileSize = dirEntry.file_size(itemEc);
        if (itemEc)
        {
          e.FileSize = 0;
        }
        itemEc.clear();
        const auto mtime = dirEntry.last_write_time(itemEc);
        e.MTimeTicks = itemEc ? 0 : static_cast<std::int64_t>(mtime.time_since_epoch().count());
        e.CacheKey = MakeCacheKey(e.FullPath, e.FileSize, e.MTimeTicks);
      }
      this->Entries.push_back(std::move(e));
    }

    std::sort(this->Entries.begin(), this->Entries.end(),
      [](const Entry& a, const Entry& b)
      {
        if (a.IsDirectory != b.IsDirectory)
        {
          return a.IsDirectory > b.IsDirectory;
        }
        return ToLowerAscii(a.NameUtf8) < ToLowerAscii(b.NameUtf8);
      });
  }

  bool IsPinnedHdri(const std::string& pathUtf8) const
  {
    return this->PinnedHdriKeys.find(NormalizeFavKey(pathUtf8)) != this->PinnedHdriKeys.end();
  }

  bool IsActiveHdri(const std::string& pathUtf8) const
  {
    return !this->ActiveHdriKey.empty() && NormalizeFavKey(pathUtf8) == this->ActiveHdriKey;
  }

  bool IsFavorite(const std::string& pathUtf8) const
  {
    const std::string key = NormalizeFavKey(pathUtf8);
    for (const std::string& fav : this->Favorites)
    {
      if (NormalizeFavKey(fav) == key)
      {
        return true;
      }
    }
    return false;
  }

  void ToggleFavorite(const std::string& pathUtf8)
  {
    const std::string key = NormalizeFavKey(pathUtf8);
    for (auto it = this->Favorites.begin(); it != this->Favorites.end(); ++it)
    {
      if (NormalizeFavKey(*it) == key)
      {
        this->Favorites.erase(it);
        this->SaveState();
        return;
      }
    }
    this->Favorites.push_back(pathUtf8);
    this->SaveState();
  }

  void RemoveFavoriteAt(size_t idx)
  {
    if (idx < this->Favorites.size())
    {
      this->Favorites.erase(this->Favorites.begin() + static_cast<std::ptrdiff_t>(idx));
      this->SaveState();
    }
  }

  void LoadState()
  {
    std::ifstream in(this->StateFilePath);
    if (!in.is_open())
    {
      return;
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
      const size_t eq = line.find('=');
      if (eq == std::string::npos)
      {
        continue;
      }
      const std::string key = line.substr(0, eq);
      const std::string val = line.substr(eq + 1);
      if (key == "dock_right")
      {
        this->DockedRight = (val == "1" || val == "true");
      }
      else if (key == "panel_width")
      {
        try
        {
          this->PanelWidth = std::clamp(std::stof(val), MIN_PANEL_WIDTH, MAX_PANEL_WIDTH);
        }
        catch (...)
        {
        }
      }
      else if (key == "fav_split_open")
      {
        this->FavoritesSplitOpen = (val == "1" || val == "true");
      }
      else if (key == "fav_split_height")
      {
        try
        {
          this->FavSplitHeight = std::clamp(std::stof(val), 72.f, 480.f);
        }
        catch (...)
        {
        }
      }
      else if (key == "fav" && !val.empty())
      {
        if (!this->IsFavorite(val))
        {
          this->Favorites.push_back(val);
        }
      }
    }
  }

  void SaveState() const
  {
    std::error_code ec;
    fs::create_directories(this->StateFilePath.parent_path(), ec);
    std::ofstream out(this->StateFilePath, std::ios::trunc);
    if (!out.is_open())
    {
      return;
    }
    out << "dock_right=" << (this->DockedRight ? "1" : "0") << "\n";
    out << "panel_width=" << static_cast<int>(std::round(this->PanelWidth)) << "\n";
    out << "fav_split_open=" << (this->FavoritesSplitOpen ? "1" : "0") << "\n";
    out << "fav_split_height=" << static_cast<int>(std::round(this->FavSplitHeight)) << "\n";
    for (const std::string& fav : this->Favorites)
    {
      out << "fav=" << fav << "\n";
    }
  }

  bool NavigateUp()
  {
    const fs::path parent = this->CurrentDir.parent_path();
    if (!parent.empty() && parent != this->CurrentDir)
    {
      this->NavigateTo(parent);
      return true;
    }
    return false;
  }

  fs::path CacheDir;
  fs::path StateFilePath;
  fs::path CurrentDir;
  std::string ActiveFilePath;
  bool HasSyncedInitialFile = false;

  bool IsOpen = true;
  bool DockedRight = false;
  bool GridView = true;
  bool ShowAllFiles = false;
  bool PendingClearCache = false;
  bool PendingBrowserLoad = false;
  bool FavoritesSplitOpen = false;
  float PanelWidth = 280.f;
  float ThumbSize = 96.f;
  float FavSplitHeight = 140.f;

  std::string ActiveHdriKey;
  std::unordered_set<std::string> PinnedHdriKeys;
  std::vector<std::string> Favorites;

  // Dragging a folder from the browser onto the main 3D viewport
  bool FolderDragCandidate = false;
  bool FolderDragging = false;
  bool HeartClickConsumed = false;
  std::string DragFolderPathUtf8;
  std::string DragFolderNameUtf8;
  ImVec2 DragStartMousePos{ 0.f, 0.f };

  std::array<char, 1024> PathInput = {};
  std::array<char, 256> FilterInput = {};

  std::vector<Entry> Entries;

  std::unordered_map<std::string, GpuThumb> GpuTextures;
  std::list<std::string> LruOrder;
  std::unordered_set<std::string> RequestedKeys;
  std::unordered_set<std::string> FailedKeys;

  std::mutex QueueMutex;
  std::condition_variable QueueCv;
  std::deque<ThumbRequest> PendingRequests;

  std::mutex ReadyMutex;
  std::deque<DecodedThumb> ReadyThumbs;

  std::atomic<std::uint64_t> DirectoryGeneration{ 1 };
  std::atomic<bool> StopWorker{ false };
  std::atomic<size_t> CachedFileCount{ 0 };
  std::atomic<std::uintmax_t> CachedBytes{ 0 };
  std::thread WorkerThread;
};

//----------------------------------------------------------------------------
F3DFileBrowser::F3DFileBrowser()
  : Pimpl(std::make_unique<Internals>())
{
}

//----------------------------------------------------------------------------
F3DFileBrowser::~F3DFileBrowser() = default;

//----------------------------------------------------------------------------
void F3DFileBrowser::ReleaseGraphicsResources(vtkOpenGLRenderWindow* renWin)
{
  this->Pimpl->ReleaseTextures(renWin);
}

//----------------------------------------------------------------------------
void F3DFileBrowser::SetActiveFilePath(const std::string& filePath)
{
  if (filePath.empty())
  {
    return;
  }

  const fs::path p = PathFromUtf8(filePath);
  std::error_code ec;
  fs::path canonical = fs::weakly_canonical(p, ec);
  const std::string normalized = PathToUtf8(ec ? p : canonical);

  const bool changed = (this->Pimpl->ActiveFilePath != normalized);
  this->Pimpl->ActiveFilePath = normalized;

  const bool fromBrowserClick = this->Pimpl->PendingBrowserLoad;
  this->Pimpl->PendingBrowserLoad = false;

  if (!fromBrowserClick && (!this->Pimpl->HasSyncedInitialFile || changed))
  {
    const fs::path parent = (ec ? p : canonical).parent_path();
    if (!parent.empty() && parent != this->Pimpl->CurrentDir)
    {
      this->Pimpl->NavigateTo(parent);
    }
    this->Pimpl->HasSyncedInitialFile = true;
  }
}

//----------------------------------------------------------------------------
float F3DFileBrowser::GetOccupiedWidth() const
{
  return (this->Pimpl->IsOpen && !this->Pimpl->DockedRight) ? this->Pimpl->PanelWidth : 0.f;
}

//----------------------------------------------------------------------------
float F3DFileBrowser::GetRightOccupiedWidth() const
{
  return (this->Pimpl->IsOpen && this->Pimpl->DockedRight) ? this->Pimpl->PanelWidth : 0.f;
}

//----------------------------------------------------------------------------
bool F3DFileBrowser::IsOpen() const
{
  return this->Pimpl->IsOpen;
}

//----------------------------------------------------------------------------
void F3DFileBrowser::SetOpen(bool open)
{
  this->Pimpl->IsOpen = open;
}

//----------------------------------------------------------------------------
bool F3DFileBrowser::IsDockedRight() const
{
  return this->Pimpl->DockedRight;
}

//----------------------------------------------------------------------------
void F3DFileBrowser::SetPinnedHDRIs(
  const std::vector<std::string>& pinnedPaths, const std::string& activeHdriPath)
{
  this->Pimpl->PinnedHdriKeys.clear();
  for (const std::string& p : pinnedPaths)
  {
    this->Pimpl->PinnedHdriKeys.insert(NormalizeFavKey(p));
  }
  this->Pimpl->ActiveHdriKey = activeHdriPath.empty() ? "" : NormalizeFavKey(activeHdriPath);
}

//----------------------------------------------------------------------------
std::string F3DFileBrowser::Render(vtkOpenGLRenderWindow* renWin, const double backdropColor[3],
  double backdropOpacity, double fontScale, bool suppressHotkeys, std::string* outPinTogglePath,
  bool* outIsHdri)
{
  if (outPinTogglePath)
  {
    outPinTogglePath->clear();
  }
  if (outIsHdri)
  {
    *outIsHdri = false;
  }
  std::string fileToLoad;
  bool fileToLoadIsHdri = false;
  std::string pendingPinToggle;

  // Never render the interactive browser into offscreen screenshots / thumbnails
  if (!renWin || renWin->GetOffScreenRendering())
  {
    return fileToLoad;
  }

  const ImGuiIO& io = ImGui::GetIO();
  if (!suppressHotkeys && !io.WantTextInput && !io.KeyCtrl && !io.KeyAlt &&
    ImGui::IsKeyPressed(ImGuiKey_B, false))
  {
    this->Pimpl->IsOpen = !this->Pimpl->IsOpen;
  }

  if (this->Pimpl->PendingClearCache)
  {
    this->Pimpl->PendingClearCache = false;
    this->Pimpl->ClearDiskAndMemoryCache(renWin);
  }
  this->Pimpl->ProcessReadyUploads(renWin);

  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  if (!viewport || viewport->WorkSize.x < 100.f || viewport->WorkSize.y < 100.f)
  {
    return fileToLoad;
  }

  const float scale = static_cast<float>(fontScale);
  const float margin = static_cast<float>(F3DStyle::GetDefaultMargin());

  ImGui::PushStyleColor(ImGuiCol_WindowBg,
    ImVec4(static_cast<float>(backdropColor[0]), static_cast<float>(backdropColor[1]),
      static_cast<float>(backdropColor[2]), static_cast<float>(std::max(backdropOpacity, 0.85))));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.16f, 0.16f, 0.19f, 0.90f));
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.22f, 0.22f, 0.26f, 0.90f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.32f, 0.34f, 0.40f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, F3DStyle::imgui::GetHighlightColor());

  if (!this->Pimpl->IsOpen)
  {
    const char* toggleLabel = this->Pimpl->DockedRight ? "Files (B) <" : "> Files (B)";
    const float btnW = ImGui::CalcTextSize(toggleLabel).x +
      ImGui::GetStyle().FramePadding.x * 2.f + ImGui::GetStyle().WindowPadding.x * 2.f;
    const float toggleX =
      this->Pimpl->DockedRight ? (viewport->WorkSize.x - btnW - margin) : margin;
    ImGui::SetNextWindowPos(ImVec2(toggleX, margin), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(0.f, 0.f), ImGuiCond_Always);
    const ImGuiWindowFlags tabFlags = ImGuiWindowFlags_NoDecoration |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
    if (ImGui::Begin("##FileBrowserToggle", nullptr, tabFlags))
    {
      if (ImGui::Button(toggleLabel))
      {
        this->Pimpl->IsOpen = true;
      }
    }
    ImGui::End();
    ImGui::PopStyleColor(5);
    return fileToLoad;
  }

  // DEL or Backspace goes up one directory when browser is open and no text input / modal is active
  if (!suppressHotkeys && !io.WantTextInput && !io.KeyCtrl && !io.KeyAlt &&
    (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)))
  {
    this->Pimpl->NavigateUp();
  }

  const float maxAllowedWidth =
    std::max(MIN_PANEL_WIDTH, std::min(MAX_PANEL_WIDTH, viewport->WorkSize.x * 0.55f));
  this->Pimpl->PanelWidth = std::clamp(this->Pimpl->PanelWidth, MIN_PANEL_WIDTH, maxAllowedWidth);

  const float panelX =
    this->Pimpl->DockedRight ? (viewport->WorkSize.x - this->Pimpl->PanelWidth) : 0.f;

  // Update active folder drag state BEFORE processing clicks so normal clicks vs drags stay distinct
  bool droppedFolderThisFrame = false;
  bool wasDraggingFolder = this->Pimpl->FolderDragging;
  if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseReleased(ImGuiMouseButton_Left))
  {
    this->Pimpl->HeartClickConsumed = false;
  }

  if (this->Pimpl->FolderDragCandidate)
  {
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
      ImGui::SetNextFrameWantCaptureMouse(true);
      const float dx = io.MousePos.x - this->Pimpl->DragStartMousePos.x;
      const float dy = io.MousePos.y - this->Pimpl->DragStartMousePos.y;
      if ((dx * dx + dy * dy) > 64.f)
      {
        this->Pimpl->FolderDragging = true;
        wasDraggingFolder = true;
      }
    }
    else
    {
      if (this->Pimpl->FolderDragging)
      {
        const bool outsidePanel =
          (io.MousePos.x < panelX) || (io.MousePos.x > panelX + this->Pimpl->PanelWidth);
        if (outsidePanel && !this->Pimpl->DragFolderPathUtf8.empty())
        {
          fileToLoad = this->Pimpl->DragFolderPathUtf8;
          this->Pimpl->PendingBrowserLoad = true;
          droppedFolderThisFrame = true;
        }
      }
      this->Pimpl->FolderDragCandidate = false;
      this->Pimpl->FolderDragging = false;
    }
  }

  ImGui::SetNextWindowPos(ImVec2(panelX, 0.f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(this->Pimpl->PanelWidth, viewport->WorkSize.y), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);

  const ImGuiWindowFlags panelFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBringToFrontOnFocus;

  bool goUpByRmb = false;

  if (ImGui::Begin("File Browser##F3D", nullptr, panelFlags))
  {
    // --- Header Row ---
    ImGui::TextUnformatted("Files");
    ImGui::SameLine();
    const char* hideLabel = this->Pimpl->DockedRight ? ">" : "<";
    const float closeBtnW =
      ImGui::CalcTextSize(hideLabel).x + ImGui::GetStyle().FramePadding.x * 2.f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - closeBtnW);
    if (ImGui::Button(hideLabel))
    {
      this->Pimpl->IsOpen = false;
    }
    if (ImGui::IsItemHovered())
    {
      ImGui::SetTooltip("Hide browser (B)");
    }

    // --- Navigation Row ---
    if (ImGui::Button("Up"))
    {
      this->Pimpl->NavigateUp();
    }
    if (ImGui::IsItemHovered())
    {
      ImGui::SetTooltip("Parent folder (Del / RMB on empty space)");
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh"))
    {
      this->Pimpl->ScanCurrentDirectory();
    }
    ImGui::SameLine();
    if (ImGui::Button(this->Pimpl->GridView ? "List" : "Grid"))
    {
      this->Pimpl->GridView = !this->Pimpl->GridView;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("All", &this->Pimpl->ShowAllFiles))
    {
      this->Pimpl->ScanCurrentDirectory();
    }

    // --- Favorites Contiguous Split Button + Dropdown ---
    {
      const ImGuiStyle& style = ImGui::GetStyle();
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, style.ItemSpacing.y));
      if (this->Pimpl->FavoritesSplitOpen)
      {
        ImGui::PushStyleColor(ImGuiCol_Button, F3DStyle::imgui::GetHighlightColor());
      }
      if (ImGui::Button("Favorites"))
      {
        this->Pimpl->FavoritesSplitOpen = !this->Pimpl->FavoritesSplitOpen;
        this->Pimpl->SaveState();
      }
      if (this->Pimpl->FavoritesSplitOpen)
      {
        ImGui::PopStyleColor();
      }
      if (ImGui::IsItemHovered())
      {
        ImGui::SetTooltip("Toggle Favorites split panel");
      }
      ImGui::SameLine();
      if (ImGui::ArrowButton("##FavDropdownBtn", ImGuiDir_Down))
      {
        ImGui::OpenPopup("##FavoritesDropdownPopup");
      }
      if (ImGui::IsItemHovered())
      {
        ImGui::SetTooltip("Open Favorites dropdown list");
      }
      ImGui::PopStyleVar();

      if (ImGui::BeginPopup("##FavoritesDropdownPopup"))
      {
        if (this->Pimpl->Favorites.empty())
        {
          ImGui::TextDisabled("No favorites yet");
          ImGui::TextDisabled("Hover a folder and click the heart icon");
        }
        else
        {
          fs::path favNavTarget;
          int removeFavIdx = -1;
          for (size_t i = 0; i < this->Pimpl->Favorites.size(); ++i)
          {
            const std::string& favPath = this->Pimpl->Favorites[i];
            const std::string favName = FavoriteDisplayName(favPath);
            ImGui::PushID(static_cast<int>(i));

            const float xBtnW = ImGui::CalcTextSize("X").x + style.FramePadding.x * 2.f;
            const float rowW = std::max(180.f * scale, this->Pimpl->PanelWidth - 36.f);
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const float rowH = ImGui::GetFrameHeight();
            const ImVec2 rowMax(rowMin.x + rowW, rowMin.y + rowH);
            const bool rowHovered = ImGui::IsMouseHoveringRect(rowMin, rowMax);

            const float selW = rowW - xBtnW - 4.f;
            if (ImGui::Selectable(favName.c_str(), false, ImGuiSelectableFlags_DontClosePopups,
                  ImVec2(selW, rowH)))
            {
              favNavTarget = PathFromUtf8(favPath);
              ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered())
            {
              ImGui::SetTooltip("%s", favPath.c_str());
            }

            ImGui::SameLine(0.f, 4.f);
            if (rowHovered)
            {
              ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.18f, 0.85f));
              ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.78f, 0.24f, 0.24f, 1.0f));
              if (ImGui::Button("X##DropRm", ImVec2(xBtnW, rowH)))
              {
                removeFavIdx = static_cast<int>(i);
              }
              ImGui::PopStyleColor(2);
              if (ImGui::IsItemHovered())
              {
                ImGui::SetTooltip("Remove from Favorites");
              }
            }
            else
            {
              ImGui::Dummy(ImVec2(xBtnW, rowH));
            }
            ImGui::PopID();
          }

          if (removeFavIdx >= 0)
          {
            this->Pimpl->RemoveFavoriteAt(static_cast<size_t>(removeFavIdx));
          }
          if (!favNavTarget.empty())
          {
            this->Pimpl->NavigateTo(favNavTarget);
          }
        }
        ImGui::EndPopup();
      }
    }

#ifdef _WIN32
    // Quick Windows drive selector
    const auto drives = GetWindowsDrives();
    if (!drives.empty())
    {
      const std::string curRoot = PathToUtf8(this->Pimpl->CurrentDir.root_path());
      ImGui::SetNextItemWidth(64.f * scale);
      if (ImGui::BeginCombo("##Drives", curRoot.c_str()))
      {
        for (const std::string& d : drives)
        {
          const bool selected = (ToLowerAscii(d) == ToLowerAscii(curRoot));
          if (ImGui::Selectable(d.c_str(), selected))
          {
            this->Pimpl->NavigateTo(PathFromUtf8(d));
          }
        }
        ImGui::EndCombo();
      }
      ImGui::SameLine();
    }
#endif

    // Editable path input
    ImGui::SetNextItemWidth(-1.f);
    if (ImGui::InputText("##PathInput", this->Pimpl->PathInput.data(),
          this->Pimpl->PathInput.size(), ImGuiInputTextFlags_EnterReturnsTrue))
    {
      this->Pimpl->NavigateTo(PathFromUtf8(this->Pimpl->PathInput.data()));
    }

    // Search filter
    ImGui::SetNextItemWidth(-1.f);
    ImGui::InputTextWithHint("##Filter", "Filter files...", this->Pimpl->FilterInput.data(),
      this->Pimpl->FilterInput.size());

    if (this->Pimpl->GridView)
    {
      ImGui::SetNextItemWidth(-1.f);
      ImGui::SliderFloat("##ThumbSize", &this->Pimpl->ThumbSize, 64.f, 160.f, "Thumb: %.0f px");
    }

    ImGui::Separator();

    const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 6.f;
    const float totalContentH = std::max(80.f, ImGui::GetContentRegionAvail().y - footerHeight);

    // --- Optional Split Favorites List Panel ---
    if (this->Pimpl->FavoritesSplitOpen)
    {
      const float maxFavH = std::max(72.f, totalContentH * 0.60f);
      this->Pimpl->FavSplitHeight = std::clamp(this->Pimpl->FavSplitHeight, 72.f, maxFavH);

      if (ImGui::BeginChild(
            "##FavoritesSplit", ImVec2(0.f, this->Pimpl->FavSplitHeight), ImGuiChildFlags_None))
      {
        ImGui::TextDisabled("Favorites (%zu)", this->Pimpl->Favorites.size());
        if (this->Pimpl->Favorites.empty())
        {
          ImGui::TextDisabled("Hover a folder below & click heart");
        }
        else
        {
          fs::path pendingFavNav;
          int removeFavIdx = -1;
          const ImGuiStyle& style = ImGui::GetStyle();
          const float xBtnW = ImGui::CalcTextSize("X").x + style.FramePadding.x * 2.f;

          for (size_t i = 0; i < this->Pimpl->Favorites.size(); ++i)
          {
            const std::string& favPath = this->Pimpl->Favorites[i];
            const std::string favLabel = FavoriteDisplayName(favPath);
            ImGui::PushID(static_cast<int>(i));

            const float availW = ImGui::GetContentRegionAvail().x;
            const float rowH = ImGui::GetFrameHeight();
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const ImVec2 rowMax(rowMin.x + availW, rowMin.y + rowH);
            const bool rowHovered = ImGui::IsMouseHoveringRect(rowMin, rowMax);
            const bool isCurrent =
              (NormalizeFavKey(favPath) == NormalizeFavKey(PathToUtf8(this->Pimpl->CurrentDir)));

            const float selW = std::max(30.f, availW - xBtnW - 4.f);
            if (ImGui::Selectable(favLabel.c_str(), isCurrent, 0, ImVec2(selW, rowH)))
            {
              pendingFavNav = PathFromUtf8(favPath);
            }
            if (ImGui::IsItemHovered())
            {
              ImGui::SetTooltip("%s", favPath.c_str());
            }

            if (rowHovered)
            {
              ImGui::SameLine(0.f, 4.f);
              ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.18f, 0.85f));
              ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.78f, 0.24f, 0.24f, 1.0f));
              if (ImGui::Button("X##SplitRm", ImVec2(xBtnW, rowH)))
              {
                removeFavIdx = static_cast<int>(i);
              }
              ImGui::PopStyleColor(2);
              if (ImGui::IsItemHovered())
              {
                ImGui::SetTooltip("Remove favorite");
              }
            }
            ImGui::PopID();
          }

          if (removeFavIdx >= 0)
          {
            this->Pimpl->RemoveFavoriteAt(static_cast<size_t>(removeFavIdx));
          }
          if (!pendingFavNav.empty())
          {
            this->Pimpl->NavigateTo(pendingFavNav);
          }
        }
      }
      ImGui::EndChild();

      // Horizontal splitter bar between Favorites and Directory list
      ImGui::InvisibleButton("##FavHSplit", ImVec2(-1.f, 6.f));
      const bool splitHov = ImGui::IsItemHovered();
      const bool splitAct = ImGui::IsItemActive();
      if (splitHov || splitAct)
      {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
      }
      const ImVec2 sMin = ImGui::GetItemRectMin();
      const ImVec2 sMax = ImGui::GetItemRectMax();
      ImGui::GetWindowDrawList()->AddLine(ImVec2(sMin.x, (sMin.y + sMax.y) * 0.5f),
        ImVec2(sMax.x, (sMin.y + sMax.y) * 0.5f),
        (splitHov || splitAct) ? IM_COL32(140, 175, 240, 220) : IM_COL32(95, 98, 112, 170),
        (splitHov || splitAct) ? 2.f : 1.f);
      if (splitAct)
      {
        this->Pimpl->FavSplitHeight =
          std::clamp(this->Pimpl->FavSplitHeight + io.MouseDelta.y, 72.f, maxFavH);
      }
      if (ImGui::IsItemDeactivated())
      {
        this->Pimpl->SaveState();
      }
    }

    // --- Scrollable Main Directory Content Region ---
    if (ImGui::BeginChild("##BrowserList", ImVec2(0.f, -footerHeight), ImGuiChildFlags_None))
    {
      const std::string filterStr(this->Pimpl->FilterInput.data());
      fs::path pendingDirNav;
      std::string pendingFavToggle;
      bool anyItemHovered = false;

      const fs::path parentDir = this->Pimpl->CurrentDir.parent_path();
      const bool hasParent = !parentDir.empty() && parentDir != this->Pimpl->CurrentDir;
      ImDrawList* drawList = ImGui::GetWindowDrawList();

      if (!this->Pimpl->GridView)
      {
        // Compact list view
        if (hasParent)
        {
          if (ImGui::Selectable("[DIR] ../##ParentList", false))
          {
            pendingDirNav = parentDir;
          }
          if (ImGui::IsItemHovered())
          {
            anyItemHovered = true;
            ImGui::SetTooltip("Go up to %s", PathToUtf8(parentDir).c_str());
          }
        }

        for (size_t i = 0; i < this->Pimpl->Entries.size(); ++i)
        {
          const auto& e = this->Pimpl->Entries[i];
          if (!ContainsCaseInsensitive(e.NameUtf8, filterStr))
          {
            continue;
          }
          ImGui::PushID(static_cast<int>(i));
          const bool isActive = (!e.IsDirectory && e.FullPathUtf8 == this->Pimpl->ActiveFilePath);

          if (e.IsDirectory)
          {
            const float rowW = ImGui::GetContentRegionAvail().x;
            const float rowH = ImGui::GetFrameHeight();
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const ImVec2 rowMax(rowMin.x + rowW, rowMin.y + rowH);
            const float heartW = rowH;
            const ImVec2 heartMin(rowMax.x - heartW, rowMin.y);
            const ImVec2 heartMax(rowMax.x, rowMax.y);

            const bool rowHovered = ImGui::IsMouseHoveringRect(rowMin, rowMax);
            const bool heartHovered = ImGui::IsMouseHoveringRect(heartMin, heartMax);
            const bool isFav = this->Pimpl->IsFavorite(e.FullPathUtf8);

            const std::string label = "[DIR] " + e.NameUtf8;
            const bool clicked = ImGui::Selectable(
              label.c_str(), false, 0, ImVec2(std::max(24.f, rowW - heartW - 2.f), rowH));
            const bool itemHovered = ImGui::IsItemHovered();
            if (rowHovered || itemHovered)
            {
              anyItemHovered = true;
            }

            // Start drag candidate on LMB press on directory (not on heart)
            if (itemHovered && !heartHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
              this->Pimpl->FolderDragCandidate = true;
              this->Pimpl->FolderDragging = false;
              this->Pimpl->DragFolderPathUtf8 = e.FullPathUtf8;
              this->Pimpl->DragFolderNameUtf8 = e.NameUtf8;
              this->Pimpl->DragStartMousePos = io.MousePos;
            }

            if (clicked && !wasDraggingFolder && !heartHovered)
            {
              pendingDirNav = e.FullPath;
            }

            // Right-margin heart button when hovered or already favorited
            if (rowHovered || isFav)
            {
              const ImVec2 hCenter((heartMin.x + heartMax.x) * 0.5f, (heartMin.y + heartMax.y) * 0.5f);
              const ImU32 hCol = isFav
                ? (heartHovered ? IM_COL32(255, 115, 130, 255) : IM_COL32(235, 82, 98, 255))
                : (heartHovered ? IM_COL32(255, 130, 145, 255) : IM_COL32(195, 200, 215, 215));
              DrawHeartIcon(drawList, hCenter, rowH * 0.62f, hCol, isFav);

              if (heartHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
              {
                pendingFavToggle = e.FullPathUtf8;
              }
            }

            if (heartHovered)
            {
              ImGui::SetTooltip(isFav ? "Remove from Favorites" : "Add to Favorites");
            }
            else if (itemHovered && !this->Pimpl->FolderDragging)
            {
              ImGui::SetTooltip("%s\n(Drag onto viewport to load folder)", e.NameUtf8.c_str());
            }
          }
          else if (e.IsHdri)
          {
            const float rowW = ImGui::GetContentRegionAvail().x;
            const float rowH = ImGui::GetFrameHeight();
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const ImVec2 rowMax(rowMin.x + rowW, rowMin.y + rowH);
            const float pinW = rowH;
            const ImVec2 pinMin(rowMax.x - pinW, rowMin.y);
            const ImVec2 pinMax(rowMax.x, rowMax.y);
            const bool rowHovered = ImGui::IsMouseHoveringRect(rowMin, rowMax);
            const bool pinHovered = ImGui::IsMouseHoveringRect(pinMin, pinMax);
            const bool isPinned = this->Pimpl->IsPinnedHdri(e.FullPathUtf8);
            const bool isHdriActive = this->Pimpl->IsActiveHdri(e.FullPathUtf8);

            const bool clicked = ImGui::Selectable(e.NameUtf8.c_str(), isHdriActive, 0,
              ImVec2(std::max(24.f, rowW - pinW - 2.f), rowH));
            const bool itemHovered = ImGui::IsItemHovered();
            if (rowHovered || itemHovered)
            {
              anyItemHovered = true;
            }

            if (rowHovered || isPinned)
            {
              const ImVec2 pCenter((pinMin.x + pinMax.x) * 0.5f, (pinMin.y + pinMax.y) * 0.5f);
              const ImU32 pCol = isPinned
                ? (pinHovered ? IM_COL32(130, 220, 255, 255) : IM_COL32(72, 190, 248, 255))
                : (pinHovered ? IM_COL32(130, 220, 255, 255) : IM_COL32(195, 200, 215, 215));
              DrawPinIcon(drawList, pCenter, rowH * 0.64f, pCol, isPinned);
              if (pinHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
              {
                pendingPinToggle = e.FullPathUtf8;
                this->Pimpl->HeartClickConsumed = true;
              }
            }

            if (clicked && !pinHovered && !this->Pimpl->HeartClickConsumed)
            {
              fileToLoad = e.FullPathUtf8;
              fileToLoadIsHdri = true;
            }

            if (pinHovered)
            {
              ImGui::SetTooltip(isPinned ? "Unpin HDRI from group"
                                         : "Pin HDRI (load & add to Shift+Left/Right group)");
            }
            else if (itemHovered)
            {
              ImGui::SetTooltip(
                "%s\n(Click to load HDRI - Pin to add to Shift+Left/Right group)",
                e.NameUtf8.c_str());
            }
          }
          else
          {
            if (ImGui::Selectable(e.NameUtf8.c_str(), isActive))
            {
              this->Pimpl->ActiveFilePath = e.FullPathUtf8;
              this->Pimpl->PendingBrowserLoad = true;
              fileToLoad = e.FullPathUtf8;
              fileToLoadIsHdri = false;
            }
            if (ImGui::IsItemHovered())
            {
              anyItemHovered = true;
              ImGui::SetTooltip("%s", e.NameUtf8.c_str());
            }
          }
          ImGui::PopID();
        }
      }
      else
      {
        // Thumbnail grid view
        const float cellPad = 8.f;
        const float thumbPx = this->Pimpl->ThumbSize * scale;
        const float textH = ImGui::GetTextLineHeight() + 6.f;
        const float cardW = thumbPx + 8.f;
        const float cardH = thumbPx + textH + 8.f;
        const float availW = ImGui::GetContentRegionAvail().x;
        const int cols = std::max(1, static_cast<int>((availW + cellPad) / (cardW + cellPad)));

        int colIdx = 0;

        // "../" card at the top of Grid view
        if (hasParent)
        {
          ImGui::PushID("##ParentGridCard");
          const ImVec2 cardMin = ImGui::GetCursorScreenPos();
          const ImVec2 cardMax(cardMin.x + cardW, cardMin.y + cardH);
          const bool clicked = ImGui::InvisibleButton("##parentCard", ImVec2(cardW, cardH));
          const bool hovered = ImGui::IsItemHovered();
          if (hovered)
          {
            anyItemHovered = true;
          }
          if (ImGui::IsRectVisible(cardMin, cardMax))
          {
            const ImU32 bgCol = hovered ? IM_COL32(70, 74, 86, 210) : IM_COL32(34, 36, 42, 200);
            const ImU32 borderCol =
              hovered ? IM_COL32(140, 145, 160, 220) : IM_COL32(65, 68, 78, 160);
            drawList->AddRectFilled(cardMin, cardMax, bgCol, 5.f);
            drawList->AddRect(cardMin, cardMax, borderCol, 5.f, 0, 1.f);

            const ImVec2 imgMin(cardMin.x + 4.f, cardMin.y + 4.f);
            const ImVec2 imgMax(imgMin.x + thumbPx, imgMin.y + thumbPx);
            DrawUpFolderIcon(drawList, imgMin, thumbPx);

            const ImVec2 textMin(cardMin.x + 4.f, imgMax.y + 3.f);
            const ImVec2 textMax(cardMax.x - 4.f, cardMax.y - 2.f);
            drawList->PushClipRect(textMin, textMax, true);
            drawList->AddText(textMin, IM_COL32(235, 238, 245, 255), "../");
            drawList->PopClipRect();
          }
          if (hovered)
          {
            ImGui::SetTooltip("Go up to %s", PathToUtf8(parentDir).c_str());
          }
          if (clicked)
          {
            pendingDirNav = parentDir;
          }
          ImGui::PopID();
          colIdx = (colIdx + 1) % cols;
        }

        for (size_t i = 0; i < this->Pimpl->Entries.size(); ++i)
        {
          const auto& e = this->Pimpl->Entries[i];
          if (!ContainsCaseInsensitive(e.NameUtf8, filterStr))
          {
            continue;
          }

          if (colIdx > 0)
          {
            ImGui::SameLine(0.f, cellPad);
          }

          ImGui::PushID(static_cast<int>(i));
          const ImVec2 cardMin = ImGui::GetCursorScreenPos();
          const ImVec2 cardMax(cardMin.x + cardW, cardMin.y + cardH);

          const float heartBox = 22.f * scale;
          const ImVec2 heartMin(cardMax.x - heartBox - 3.f, cardMin.y + 3.f);
          const ImVec2 heartMax(cardMax.x - 3.f, cardMin.y + 3.f + heartBox);
          const bool heartHovered = e.IsDirectory && ImGui::IsMouseHoveringRect(heartMin, heartMax);
          const bool isFav = e.IsDirectory && this->Pimpl->IsFavorite(e.FullPathUtf8);
          const bool pinHovered = e.IsHdri && ImGui::IsMouseHoveringRect(heartMin, heartMax);
          const bool isPinned = e.IsHdri && this->Pimpl->IsPinnedHdri(e.FullPathUtf8);

          const bool clicked = ImGui::InvisibleButton("##card", ImVec2(cardW, cardH));
          const bool hovered = ImGui::IsItemHovered();
          if (hovered)
          {
            anyItemHovered = true;
          }
          const bool visible = ImGui::IsRectVisible(cardMin, cardMax);
          const bool isActive = (!e.IsDirectory &&
            (e.IsHdri ? this->Pimpl->IsActiveHdri(e.FullPathUtf8)
                      : (e.FullPathUtf8 == this->Pimpl->ActiveFilePath)));

          // Begin drag candidate on LMB press over a folder card (outside the heart icon)
          if (e.IsDirectory && hovered && !heartHovered &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left))
          {
            this->Pimpl->FolderDragCandidate = true;
            this->Pimpl->FolderDragging = false;
            this->Pimpl->DragFolderPathUtf8 = e.FullPathUtf8;
            this->Pimpl->DragFolderNameUtf8 = e.NameUtf8;
            this->Pimpl->DragStartMousePos = io.MousePos;
          }

          if (visible)
          {
            const ImU32 bgCol = isActive
              ? IM_COL32(62, 110, 170, 180)
              : (hovered ? IM_COL32(70, 74, 86, 210) : IM_COL32(34, 36, 42, 200));
            const ImU32 borderCol = isActive
              ? IM_COL32(120, 185, 255, 255)
              : (hovered ? IM_COL32(140, 145, 160, 220) : IM_COL32(65, 68, 78, 160));
            drawList->AddRectFilled(cardMin, cardMax, bgCol, 5.f);
            drawList->AddRect(cardMin, cardMax, borderCol, 5.f, 0, isActive ? 2.f : 1.f);

            const ImVec2 imgMin(cardMin.x + 4.f, cardMin.y + 4.f);
            const ImVec2 imgMax(imgMin.x + thumbPx, imgMin.y + thumbPx);

            if (e.IsDirectory)
            {
              // Simple folder icon drawn with vector primitives (zero texture cost)
              const float fw = thumbPx * 0.56f;
              const float fh = thumbPx * 0.42f;
              const ImVec2 fMin(
                imgMin.x + (thumbPx - fw) * 0.5f, imgMin.y + (thumbPx - fh) * 0.55f);
              const ImVec2 fMax(fMin.x + fw, fMin.y + fh);
              const ImVec2 tabMin(fMin.x, fMin.y - fh * 0.22f);
              const ImVec2 tabMax(fMin.x + fw * 0.42f, fMin.y + 2.f);
              drawList->AddRectFilled(tabMin, tabMax, IM_COL32(215, 175, 85, 240), 3.f);
              drawList->AddRectFilled(fMin, fMax, IM_COL32(232, 192, 98, 255), 4.f);

              // Right-margin heart icon on hover (or always when favorited)
              if (hovered || isFav)
              {
                const ImVec2 hCenter(
                  (heartMin.x + heartMax.x) * 0.5f, (heartMin.y + heartMax.y) * 0.5f);
                drawList->AddCircleFilled(
                  hCenter, heartBox * 0.48f, IM_COL32(22, 24, 30, 190), 16);
                const ImU32 hCol = isFav
                  ? (heartHovered ? IM_COL32(255, 115, 130, 255) : IM_COL32(235, 82, 98, 255))
                  : (heartHovered ? IM_COL32(255, 130, 145, 255) : IM_COL32(215, 220, 232, 235));
                DrawHeartIcon(drawList, hCenter, heartBox * 0.62f, hCol, isFav);
              }
            }
            else
            {
              vtkTextureObject* tex = this->Pimpl->LookupOrRequestThumb(e);
              if (tex)
              {
                const ImTextureID texId = reinterpret_cast<ImTextureID>(tex);
                drawList->AddImageRounded(
                  texId, imgMin, imgMax, ImVec2(0.f, 1.f), ImVec2(1.f, 0.f), IM_COL32_WHITE, 4.f);
              }
              else
              {
                drawList->AddRectFilled(imgMin, imgMax, IM_COL32(24, 26, 31, 220), 4.f);
                const bool failed =
                  (this->Pimpl->FailedKeys.find(e.CacheKey) != this->Pimpl->FailedKeys.end());
                const std::string extLabel =
                  failed ? ToLowerAscii(PathToUtf8(e.FullPath.extension())) : "...";
                const ImVec2 tSz = ImGui::CalcTextSize(extLabel.c_str());
                drawList->AddText(
                  ImVec2(imgMin.x + (thumbPx - tSz.x) * 0.5f, imgMin.y + (thumbPx - tSz.y) * 0.5f),
                  IM_COL32(170, 175, 190, 220), extLabel.c_str());
              }

              // Top-right pin icon for HDRI files (on hover, or always when pinned)
              if (e.IsHdri && (hovered || isPinned))
              {
                const ImVec2 pCenter(
                  (heartMin.x + heartMax.x) * 0.5f, (heartMin.y + heartMax.y) * 0.5f);
                drawList->AddCircleFilled(
                  pCenter, heartBox * 0.48f, IM_COL32(22, 24, 30, 195), 16);
                const ImU32 pCol = isPinned
                  ? (pinHovered ? IM_COL32(130, 220, 255, 255) : IM_COL32(72, 190, 248, 255))
                  : (pinHovered ? IM_COL32(130, 220, 255, 255) : IM_COL32(215, 220, 232, 235));
                DrawPinIcon(drawList, pCenter, heartBox * 0.64f, pCol, isPinned);
              }
            }

            // Clipped filename label under thumbnail
            const ImVec2 textMin(cardMin.x + 4.f, imgMax.y + 3.f);
            const ImVec2 textMax(cardMax.x - 4.f, cardMax.y - 2.f);
            drawList->PushClipRect(textMin, textMax, true);
            drawList->AddText(textMin, IM_COL32(235, 238, 245, 255), e.NameUtf8.c_str());
            drawList->PopClipRect();
          }

          if (heartHovered)
          {
            ImGui::SetTooltip(isFav ? "Remove from Favorites" : "Add to Favorites");
          }
          else if (pinHovered)
          {
            ImGui::SetTooltip(isPinned ? "Unpin HDRI from group"
                                       : "Pin HDRI (load & add to Shift+Left/Right group)");
          }
          else if (hovered && !this->Pimpl->FolderDragging)
          {
            if (e.IsDirectory)
            {
              ImGui::SetTooltip("%s\n(Drag onto viewport to load folder)", e.NameUtf8.c_str());
            }
            else if (e.IsHdri)
            {
              ImGui::SetTooltip(
                "%s\n(Click to load HDRI - Pin to add to Shift+Left/Right group)",
                e.NameUtf8.c_str());
            }
            else
            {
              ImGui::SetTooltip("%s", e.NameUtf8.c_str());
            }
          }

          if (e.IsDirectory && heartHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
          {
            pendingFavToggle = e.FullPathUtf8;
            this->Pimpl->HeartClickConsumed = true;
          }
          else if (e.IsHdri && pinHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
          {
            pendingPinToggle = e.FullPathUtf8;
            this->Pimpl->HeartClickConsumed = true;
          }
          else if (clicked)
          {
            if (e.IsDirectory)
            {
              if (!wasDraggingFolder && !heartHovered && !this->Pimpl->HeartClickConsumed)
              {
                pendingDirNav = e.FullPath;
              }
            }
            else if (e.IsHdri)
            {
              if (!pinHovered && !this->Pimpl->HeartClickConsumed)
              {
                fileToLoad = e.FullPathUtf8;
                fileToLoadIsHdri = true;
              }
            }
            else
            {
              this->Pimpl->ActiveFilePath = e.FullPathUtf8;
              this->Pimpl->PendingBrowserLoad = true;
              fileToLoad = e.FullPathUtf8;
              fileToLoadIsHdri = false;
            }
          }

          ImGui::PopID();
          colIdx = (colIdx + 1) % cols;
        }
      }

      // RMB on empty space inside the directory list navigates up
      if (ImGui::IsWindowHovered() && !anyItemHovered &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Right))
      {
        goUpByRmb = true;
      }

      if (!pendingFavToggle.empty())
      {
        this->Pimpl->ToggleFavorite(pendingFavToggle);
      }
      if (!pendingDirNav.empty())
      {
        this->Pimpl->NavigateTo(pendingDirNav);
      }
    }
    ImGui::EndChild();

    // Also allow RMB on empty background space of the outer browser panel to go up
    if (!goUpByRmb && ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
      ImGui::IsMouseClicked(ImGuiMouseButton_Right))
    {
      goUpByRmb = true;
    }

    if (goUpByRmb)
    {
      this->Pimpl->NavigateUp();
    }

    // --- Footer: cache info + Clear Cache ---
    ImGui::Separator();
    const std::string cacheInfo = "Cache: " +
      std::to_string(this->Pimpl->CachedFileCount.load()) + " (" +
      FormatBytes(this->Pimpl->CachedBytes.load()) + ")";
    ImGui::TextUnformatted(cacheInfo.c_str());
    ImGui::SameLine();
    const float clearW = ImGui::CalcTextSize("Clear").x + ImGui::GetStyle().FramePadding.x * 2.f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - clearW);
    if (ImGui::Button("Clear"))
    {
      this->Pimpl->PendingClearCache = true;
    }
    if (ImGui::IsItemHovered())
    {
      ImGui::SetTooltip("Delete all cached thumbnails on disk");
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();

  // --- Inner Border Splitter + Centered "<>" Grip (LMB drag to resize, Alt+LMB to flip side) ---
  const float borderX = this->Pimpl->DockedRight ? panelX : this->Pimpl->PanelWidth;
  const float handleW = 6.f;
  ImGui::SetNextWindowPos(ImVec2(borderX - handleW * 0.5f, 0.f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(handleW, viewport->WorkSize.y), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.f, 0.f, 0.f, 0.f));
  const ImGuiWindowFlags handleFlags = ImGuiWindowFlags_NoDecoration |
    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollbar;

  bool flipDockRequested = false;

  if (ImGui::Begin("##FileBrowserSplitter", nullptr, handleFlags))
  {
    ImGui::InvisibleButton("##SplitterDrag", ImVec2(handleW, viewport->WorkSize.y));
    const bool splitHovered = ImGui::IsItemHovered();
    const bool splitActive = ImGui::IsItemActive();
    if (splitHovered || splitActive)
    {
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    }
    if (splitHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && IsAltKeyDown(io))
    {
      flipDockRequested = true;
    }
    else if (splitActive && !IsAltKeyDown(io))
    {
      const float delta = this->Pimpl->DockedRight ? -io.MouseDelta.x : io.MouseDelta.x;
      this->Pimpl->PanelWidth =
        std::clamp(this->Pimpl->PanelWidth + delta, MIN_PANEL_WIDTH, maxAllowedWidth);
    }
    if (ImGui::IsItemDeactivated())
    {
      this->Pimpl->SaveState();
    }
  }
  ImGui::End();

  // Visible "<>" grip pill centered vertically on the inner border
  const float gripW = 24.f * scale;
  const float gripH = 34.f * scale;
  const float gripX = std::clamp(borderX - gripW * 0.5f, 0.f, viewport->WorkSize.x - gripW);
  const float gripY = std::max(0.f, (viewport->WorkSize.y - gripH) * 0.5f);
  ImGui::SetNextWindowPos(ImVec2(gripX, gripY), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(gripW, gripH), ImGuiCond_Always);
  if (ImGui::Begin("##FileBrowserGrip", nullptr, handleFlags))
  {
    ImGui::InvisibleButton("##GripHandle", ImVec2(gripW, gripH));
    const bool gripHovered = ImGui::IsItemHovered();
    const bool gripActive = ImGui::IsItemActive();
    if (gripHovered || gripActive)
    {
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    }
    if (gripHovered)
    {
      ImGui::SetTooltip("Drag (LMB) to resize panel\nAlt+LMB to move to %s side",
        this->Pimpl->DockedRight ? "left" : "right");
    }

    const ImVec2 gMin = ImGui::GetItemRectMin();
    const ImVec2 gMax = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 fillCol = gripActive
      ? IM_COL32(78, 128, 200, 245)
      : (gripHovered ? IM_COL32(62, 68, 84, 245) : IM_COL32(38, 41, 50, 235));
    const ImU32 strokeCol =
      (gripHovered || gripActive) ? IM_COL32(150, 195, 255, 255) : IM_COL32(95, 102, 120, 220);
    dl->AddRectFilled(gMin, gMax, fillCol, 5.f);
    dl->AddRect(gMin, gMax, strokeCol, 5.f, 0, 1.f);

    const char* gripText = "<>";
    const ImVec2 tSz = ImGui::CalcTextSize(gripText);
    dl->AddText(ImVec2(gMin.x + (gripW - tSz.x) * 0.5f, gMin.y + (gripH - tSz.y) * 0.5f),
      IM_COL32(235, 240, 250, 255), gripText);

    if (gripHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && IsAltKeyDown(io))
    {
      flipDockRequested = true;
    }
    else if (gripActive && !IsAltKeyDown(io))
    {
      const float delta = this->Pimpl->DockedRight ? -io.MouseDelta.x : io.MouseDelta.x;
      this->Pimpl->PanelWidth =
        std::clamp(this->Pimpl->PanelWidth + delta, MIN_PANEL_WIDTH, maxAllowedWidth);
    }
    if (ImGui::IsItemDeactivated())
    {
      this->Pimpl->SaveState();
    }
  }
  ImGui::End();

  if (flipDockRequested)
  {
    this->Pimpl->DockedRight = !this->Pimpl->DockedRight;
    this->Pimpl->SaveState();
  }

  // Draw floating drag badge while dragging a folder onto the 3D viewport
  if (this->Pimpl->FolderDragging && !droppedFolderThisFrame)
  {
    const bool overViewport =
      (io.MousePos.x < panelX) || (io.MousePos.x > panelX + this->Pimpl->PanelWidth);
    const std::string badge = (overViewport ? "Drop to load folder: " : "Drag to viewport: ") +
      this->Pimpl->DragFolderNameUtf8;
    const ImVec2 textSz = ImGui::CalcTextSize(badge.c_str());
    const ImVec2 pad(8.f * scale, 5.f * scale);
    const ImVec2 bMin(io.MousePos.x + 14.f, io.MousePos.y + 14.f);
    const ImVec2 bMax(bMin.x + textSz.x + pad.x * 2.f, bMin.y + textSz.y + pad.y * 2.f);
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    fg->AddRectFilled(
      bMin, bMax, overViewport ? IM_COL32(34, 96, 58, 235) : IM_COL32(34, 38, 48, 230), 5.f);
    fg->AddRect(
      bMin, bMax, overViewport ? IM_COL32(110, 230, 150, 255) : IM_COL32(130, 145, 175, 230), 5.f);
    fg->AddText(ImVec2(bMin.x + pad.x, bMin.y + pad.y), IM_COL32(245, 248, 252, 255), badge.c_str());
  }

  ImGui::PopStyleColor(6);
  ImGui::PopStyleVar(2);

  if (outPinTogglePath && !pendingPinToggle.empty())
  {
    *outPinTogglePath = pendingPinToggle;
  }
  if (outIsHdri)
  {
    *outIsHdri = fileToLoadIsHdri;
  }
  return fileToLoad;
}

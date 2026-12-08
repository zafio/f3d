#include "F3DFileBrowser.h"

#include "F3DBlenderBridge.h"
#include "F3DStyle.h"

#include <vtkImageData.h>
#include <vtkNew.h>
#include <vtkOpenGLRenderWindow.h>
#include <vtkPNGReader.h>
#include <vtkSmartPointer.h>
#include <vtkTextureObject.h>

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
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
      // 1b. For uncompressed .blend files, read the embedded RGBA preview directly (<2 ms)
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
      if (!isDir && !this->ShowAllFiles && !IsSupported3DExtension(p))
      {
        continue;
      }

      Entry e;
      e.FullPath = p;
      e.NameUtf8 = PathToUtf8(p.filename());
      e.FullPathUtf8 = PathToUtf8(p);
      e.IsDirectory = isDir;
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

  fs::path CacheDir;
  fs::path CurrentDir;
  std::string ActiveFilePath;
  bool HasSyncedInitialFile = false;

  bool IsOpen = true;
  bool GridView = true;
  bool ShowAllFiles = false;
  bool PendingClearCache = false;
  bool PendingBrowserLoad = false;
  float PanelWidth = 280.f;
  float ThumbSize = 96.f;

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
  return this->Pimpl->IsOpen ? this->Pimpl->PanelWidth : 0.f;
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
std::string F3DFileBrowser::Render(vtkOpenGLRenderWindow* renWin, const double backdropColor[3],
  double backdropOpacity, double fontScale)
{
  std::string fileToLoad;

  // Never render the interactive browser into offscreen screenshots / thumbnails
  if (!renWin || renWin->GetOffScreenRendering())
  {
    return fileToLoad;
  }

  const ImGuiIO& io = ImGui::GetIO();
  if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_B, false))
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
    ImGui::SetNextWindowPos(ImVec2(margin, margin), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(0.f, 0.f), ImGuiCond_Always);
    const ImGuiWindowFlags tabFlags = ImGuiWindowFlags_NoDecoration |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
    if (ImGui::Begin("##FileBrowserToggle", nullptr, tabFlags))
    {
      if (ImGui::Button("> Files (B)"))
      {
        this->Pimpl->IsOpen = true;
      }
    }
    ImGui::End();
    ImGui::PopStyleColor(5);
    return fileToLoad;
  }

  const float maxAllowedWidth = std::max(MIN_PANEL_WIDTH, std::min(MAX_PANEL_WIDTH, viewport->WorkSize.x * 0.5f));
  this->Pimpl->PanelWidth = std::clamp(this->Pimpl->PanelWidth, MIN_PANEL_WIDTH, maxAllowedWidth);

  ImGui::SetNextWindowPos(ImVec2(0.f, 0.f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(this->Pimpl->PanelWidth, viewport->WorkSize.y), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);

  const ImGuiWindowFlags panelFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBringToFrontOnFocus;

  if (ImGui::Begin("File Browser##F3D", nullptr, panelFlags))
  {
    // --- Header Row ---
    ImGui::TextUnformatted("Files");
    ImGui::SameLine();
    const float closeBtnW = ImGui::CalcTextSize("<").x + ImGui::GetStyle().FramePadding.x * 2.f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - closeBtnW);
    if (ImGui::Button("<"))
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
      const fs::path parent = this->Pimpl->CurrentDir.parent_path();
      if (!parent.empty() && parent != this->Pimpl->CurrentDir)
      {
        this->Pimpl->NavigateTo(parent);
      }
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

    // --- Scrollable Content Region ---
    const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 6.f;
    if (ImGui::BeginChild("##BrowserList", ImVec2(0.f, -footerHeight), ImGuiChildFlags_None))
    {
      const std::string filterStr(this->Pimpl->FilterInput.data());
      fs::path pendingDirNav;

      if (!this->Pimpl->GridView)
      {
        // Compact list view
        for (size_t i = 0; i < this->Pimpl->Entries.size(); ++i)
        {
          const auto& e = this->Pimpl->Entries[i];
          if (!ContainsCaseInsensitive(e.NameUtf8, filterStr))
          {
            continue;
          }
          ImGui::PushID(static_cast<int>(i));
          const bool isActive = (!e.IsDirectory && e.FullPathUtf8 == this->Pimpl->ActiveFilePath);
          const std::string label = e.IsDirectory ? ("[DIR] " + e.NameUtf8) : e.NameUtf8;
          if (ImGui::Selectable(label.c_str(), isActive))
          {
            if (e.IsDirectory)
            {
              pendingDirNav = e.FullPath;
            }
            else
            {
              this->Pimpl->ActiveFilePath = e.FullPathUtf8;
              this->Pimpl->PendingBrowserLoad = true;
              fileToLoad = e.FullPathUtf8;
            }
          }
          if (ImGui::IsItemHovered())
          {
            ImGui::SetTooltip("%s", e.NameUtf8.c_str());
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
        ImDrawList* drawList = ImGui::GetWindowDrawList();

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

          const bool clicked = ImGui::InvisibleButton("##card", ImVec2(cardW, cardH));
          const bool hovered = ImGui::IsItemHovered();
          const bool visible = ImGui::IsRectVisible(cardMin, cardMax);
          const bool isActive = (!e.IsDirectory && e.FullPathUtf8 == this->Pimpl->ActiveFilePath);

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
            }

            // Clipped filename label under thumbnail
            const ImVec2 textMin(cardMin.x + 4.f, imgMax.y + 3.f);
            const ImVec2 textMax(cardMax.x - 4.f, cardMax.y - 2.f);
            drawList->PushClipRect(textMin, textMax, true);
            drawList->AddText(textMin, IM_COL32(235, 238, 245, 255), e.NameUtf8.c_str());
            drawList->PopClipRect();
          }

          if (hovered)
          {
            ImGui::SetTooltip("%s", e.NameUtf8.c_str());
          }

          if (clicked)
          {
            if (e.IsDirectory)
            {
              pendingDirNav = e.FullPath;
            }
            else
            {
              this->Pimpl->ActiveFilePath = e.FullPathUtf8;
              this->Pimpl->PendingBrowserLoad = true;
              fileToLoad = e.FullPathUtf8;
            }
          }

          ImGui::PopID();
          colIdx = (colIdx + 1) % cols;
        }
      }

      if (!pendingDirNav.empty())
      {
        this->Pimpl->NavigateTo(pendingDirNav);
      }
    }
    ImGui::EndChild();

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

  // Subtle right-edge drag handle to resize the sidebar
  const float handleW = 6.f;
  ImGui::SetNextWindowPos(ImVec2(this->Pimpl->PanelWidth - handleW * 0.5f, 0.f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(handleW, viewport->WorkSize.y), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.f, 0.f, 0.f, 0.f));
  const ImGuiWindowFlags handleFlags = ImGuiWindowFlags_NoDecoration |
    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollbar;
  if (ImGui::Begin("##FileBrowserSplitter", nullptr, handleFlags))
  {
    ImGui::InvisibleButton("##SplitterDrag", ImVec2(handleW, viewport->WorkSize.y));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive())
    {
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    }
    if (ImGui::IsItemActive())
    {
      this->Pimpl->PanelWidth =
        std::clamp(this->Pimpl->PanelWidth + io.MouseDelta.x, MIN_PANEL_WIDTH, maxAllowedWidth);
    }
  }
  ImGui::End();
  ImGui::PopStyleColor(6);
  ImGui::PopStyleVar();

  return fileToLoad;
}

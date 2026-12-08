#include "F3DBlenderBridge.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <sstream>
#include <thread>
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
std::string ToLowerAscii(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(),
    [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

#ifdef _WIN32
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

std::string PathToUtf8(const fs::path& p)
{
  return WideToUtf8(p.wstring());
}

std::wstring GetEnvVarW(const wchar_t* name)
{
  std::wstring buf(32768, L'\0');
  const DWORD len = GetEnvironmentVariableW(name, buf.data(), static_cast<DWORD>(buf.size()));
  if (len == 0 || len >= buf.size())
  {
    return {};
  }
  buf.resize(len);
  return buf;
}

fs::path ParseExeFromCommandString(const std::wstring& cmd)
{
  if (cmd.empty())
  {
    return {};
  }
  std::wstring exe;
  if (cmd.front() == L'"')
  {
    const size_t endQuote = cmd.find(L'"', 1);
    if (endQuote != std::wstring::npos)
    {
      exe = cmd.substr(1, endQuote - 1);
    }
  }
  else
  {
    const size_t spacePos = cmd.find(L' ');
    exe = (spacePos == std::wstring::npos) ? cmd : cmd.substr(0, spacePos);
  }
  std::error_code ec;
  if (!exe.empty() && fs::is_regular_file(fs::path(exe), ec))
  {
    return fs::path(exe);
  }
  return {};
}

fs::path QueryRegistryBlenderCommand(HKEY root, const wchar_t* subKey)
{
  HKEY hKey = nullptr;
  if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
  {
    return {};
  }
  DWORD type = 0;
  DWORD bytes = 0;
  fs::path result;
  if (RegQueryValueExW(hKey, nullptr, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
    (type == REG_SZ || type == REG_EXPAND_SZ) && bytes > 0)
  {
    std::wstring val(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(hKey, nullptr, nullptr, &type, reinterpret_cast<LPBYTE>(val.data()),
          &bytes) == ERROR_SUCCESS)
    {
      val.resize(wcsnlen(val.c_str(), val.size()));
      result = ParseExeFromCommandString(val);
    }
  }
  RegCloseKey(hKey);
  return result;
}
#else
std::string PathToUtf8(const fs::path& p)
{
  return p.string();
}
#endif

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

std::string MakeBlendCacheKey(const fs::path& blendPath)
{
  std::error_code ec;
  fs::path canon = fs::weakly_canonical(blendPath, ec);
  if (ec || canon.empty())
  {
    canon = blendPath;
  }
  ec.clear();
  const auto sz = fs::file_size(blendPath, ec);
  const std::uintmax_t fileSize = ec ? 0 : sz;
  ec.clear();
  const auto mtime = fs::last_write_time(blendPath, ec);
  const std::int64_t mtimeTicks =
    ec ? 0 : static_cast<std::int64_t>(mtime.time_since_epoch().count());

  std::ostringstream oss;
  oss << PathToUtf8(canon) << "|" << fileSize << "|" << mtimeTicks << "|glb_v1";
  return HashKey64(oss.str());
}

std::uint32_t ReadU32(const unsigned char* p, bool bigEndian)
{
  if (bigEndian)
  {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
      (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
  }
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
    (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t ReadU64(const unsigned char* p, bool bigEndian)
{
  if (bigEndian)
  {
    return (static_cast<std::uint64_t>(ReadU32(p, true)) << 32) | ReadU32(p + 4, true);
  }
  return static_cast<std::uint64_t>(ReadU32(p, false)) |
    (static_cast<std::uint64_t>(ReadU32(p + 4, false)) << 32);
}

fs::path EnsureExportScript(const fs::path& cacheDir)
{
  const fs::path scriptPath = cacheDir / "f3d_export_glb_v2.py";
  static constexpr const char* scriptBody =
    "import bpy, os, sys, traceback\n"
    "\n"
    "out_path = sys.argv[-1]\n"
    "try:\n"
    "    obj = bpy.context.active_object\n"
    "    if obj is not None and getattr(obj, 'mode', 'OBJECT') != 'OBJECT':\n"
    "        bpy.ops.object.mode_set(mode='OBJECT')\n"
    "except Exception:\n"
    "    pass\n"
    "\n"
    "attempts = [\n"
    "    {'filepath': out_path, 'export_format': 'GLB', 'export_apply': True},\n"
    "    {'filepath': out_path, 'export_format': 'GLB', 'export_apply': False},\n"
    "    {'filepath': out_path, 'export_format': 'GLB', 'export_apply': False, 'export_materials': 'NONE'},\n"
    "]\n"
    "\n"
    "last_err = ''\n"
    "for kwargs in attempts:\n"
    "    try:\n"
    "        if os.path.exists(out_path):\n"
    "            os.remove(out_path)\n"
    "        bpy.ops.export_scene.gltf(**kwargs)\n"
    "        if os.path.isfile(out_path) and os.path.getsize(out_path) > 0:\n"
    "            sys.exit(0)\n"
    "    except Exception:\n"
    "        last_err = traceback.format_exc()\n"
    "\n"
    "if last_err:\n"
    "    try:\n"
    "        err_path = os.path.join(os.path.dirname(out_path), 'last_blender_error.txt')\n"
    "        with open(err_path, 'w', encoding='utf-8') as f:\n"
    "            f.write(last_err)\n"
    "    except Exception:\n"
    "        pass\n"
    "    sys.stderr.write(last_err)\n"
    "sys.exit(1)\n";

  std::error_code ec;
  if (!fs::is_regular_file(scriptPath, ec) || fs::file_size(scriptPath, ec) == 0)
  {
    std::ofstream out(scriptPath, std::ios::binary | std::ios::trunc);
    if (out)
    {
      out.write(scriptBody, static_cast<std::streamsize>(std::strlen(scriptBody)));
    }
  }
  return scriptPath;
}

std::string ReadLastBlenderError(const fs::path& cacheDir)
{
  const fs::path errPath = cacheDir / "last_blender_error.txt";
  std::ifstream in(errPath);
  if (!in)
  {
    return {};
  }
  std::string line;
  std::string lastNonEmpty;
  while (std::getline(in, line))
  {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
    {
      line.pop_back();
    }
    if (!line.empty())
    {
      lastNonEmpty = line;
    }
  }
  return lastNonEmpty;
}

std::shared_ptr<std::mutex> GetKeyMutex(const std::string& key)
{
  static std::mutex mapMutex;
  static std::unordered_map<std::string, std::weak_ptr<std::mutex>> keyMutexes;
  std::lock_guard<std::mutex> lock(mapMutex);
  auto& weak = keyMutexes[key];
  std::shared_ptr<std::mutex> sp = weak.lock();
  if (!sp)
  {
    sp = std::make_shared<std::mutex>();
    weak = sp;
  }
  return sp;
}

bool RunBlenderExportGlb(const fs::path& blenderExe, const fs::path& blendPath,
  const fs::path& scriptPath, const fs::path& tmpGlbPath, const std::atomic<bool>* stopFlag)
{
  const unsigned int maxSlices = (stopFlag != nullptr) ? 450u : 1200u;

#ifdef _WIN32
  std::wostringstream cmd;
  cmd << L"\"" << blenderExe.wstring() << L"\""
      << L" --background --factory-startup"
      << L" \"" << blendPath.wstring() << L"\""
      << L" --python \"" << scriptPath.wstring() << L"\""
      << L" -- \"" << tmpGlbPath.wstring() << L"\"";

  std::wstring cmdLine = cmd.str();
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi{};

  const BOOL ok = CreateProcessW(blenderExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
    CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
  if (!ok)
  {
    return false;
  }

  constexpr DWORD sliceMs = 100;
  bool finished = false;
  for (DWORD i = 0; i < static_cast<DWORD>(maxSlices); ++i)
  {
    if (stopFlag && stopFlag->load())
    {
      TerminateProcess(pi.hProcess, 1);
      break;
    }
    if (WaitForSingleObject(pi.hProcess, sliceMs) == WAIT_OBJECT_0)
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
  const std::string exeStr = blenderExe.string();
  const std::string blendStr = blendPath.string();
  const std::string scriptStr = scriptPath.string();
  const std::string outStr = tmpGlbPath.string();

  const pid_t pid = fork();
  if (pid < 0)
  {
    return false;
  }
  if (pid == 0)
  {
    std::vector<char*> args = {
      const_cast<char*>(exeStr.c_str()),
      const_cast<char*>("--background"),
      const_cast<char*>("--factory-startup"),
      const_cast<char*>(blendStr.c_str()),
      const_cast<char*>("--python"),
      const_cast<char*>(scriptStr.c_str()),
      const_cast<char*>("--"),
      const_cast<char*>(outStr.c_str()),
      nullptr
    };
    execv(exeStr.c_str(), args.data());
    _exit(127);
  }

  int status = 0;
  for (unsigned int i = 0; i < maxSlices; ++i)
  {
    if (stopFlag && stopFlag->load())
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
}

//----------------------------------------------------------------------------
bool F3DBlenderBridge::IsBlendFile(const fs::path& filePath)
{
  return ToLowerAscii(PathToUtf8(filePath.extension())) == ".blend";
}

//----------------------------------------------------------------------------
fs::path F3DBlenderBridge::FindBlenderExecutable()
{
  static std::mutex findMutex;
  static bool searched = false;
  static fs::path cachedExe;

  std::lock_guard<std::mutex> lock(findMutex);
  if (searched)
  {
    return cachedExe;
  }
  searched = true;

  std::error_code ec;

#ifdef _WIN32
  // 1. Explicit override via F3D_BLENDER_PATH
  const std::wstring envOverride = GetEnvVarW(L"F3D_BLENDER_PATH");
  if (!envOverride.empty() && fs::is_regular_file(fs::path(envOverride), ec))
  {
    cachedExe = fs::path(envOverride);
    return cachedExe;
  }

  // 2. Search PATH for blender.exe
  std::wstring foundPath(32768, L'\0');
  const DWORD foundLen = SearchPathW(
    nullptr, L"blender.exe", nullptr, static_cast<DWORD>(foundPath.size()), foundPath.data(), nullptr);
  if (foundLen > 0 && foundLen < foundPath.size())
  {
    foundPath.resize(foundLen);
    cachedExe = fs::path(foundPath);
    return cachedExe;
  }

  // 3. Windows file association registry (picks up registered Blender 4.5 directly)
  if (fs::path regExe = QueryRegistryBlenderCommand(HKEY_CLASSES_ROOT, L"blendfile\\shell\\open\\command");
      !regExe.empty())
  {
    cachedExe = regExe;
    return cachedExe;
  }
  if (fs::path regExe = QueryRegistryBlenderCommand(
        HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\blendfile\\shell\\open\\command");
      !regExe.empty())
  {
    cachedExe = regExe;
    return cachedExe;
  }

  // 4. Scan Program Files\Blender Foundation\Blender * (pick highest version, e.g. Blender 4.5)
  std::vector<fs::path> searchRoots;
  const std::wstring pf = GetEnvVarW(L"ProgramFiles");
  if (!pf.empty())
  {
    searchRoots.push_back(fs::path(pf) / L"Blender Foundation");
  }
  const std::wstring localApp = GetEnvVarW(L"LOCALAPPDATA");
  if (!localApp.empty())
  {
    searchRoots.push_back(fs::path(localApp) / L"Programs" / L"Blender Foundation");
  }

  std::vector<fs::path> candidates;
  for (const fs::path& root : searchRoots)
  {
    ec.clear();
    if (!fs::is_directory(root, ec))
    {
      continue;
    }
    for (const auto& entry : fs::directory_iterator(root, ec))
    {
      std::error_code itemEc;
      if (entry.is_directory(itemEc))
      {
        const fs::path exe = entry.path() / L"blender.exe";
        if (fs::is_regular_file(exe, itemEc))
        {
          candidates.push_back(exe);
        }
      }
    }
  }
  if (!candidates.empty())
  {
    std::sort(candidates.begin(), candidates.end(),
      [](const fs::path& a, const fs::path& b) { return PathToUtf8(a) > PathToUtf8(b); });
    cachedExe = candidates.front();
    return cachedExe;
  }
#else
  if (const char* envOverride = std::getenv("F3D_BLENDER_PATH"); envOverride && *envOverride)
  {
    if (fs::is_regular_file(fs::path(envOverride), ec))
    {
      cachedExe = fs::path(envOverride);
      return cachedExe;
    }
  }
  for (const char* candidate : { "/usr/bin/blender", "/usr/local/bin/blender",
         "/snap/bin/blender", "/Applications/Blender.app/Contents/MacOS/Blender" })
  {
    ec.clear();
    if (fs::is_regular_file(fs::path(candidate), ec))
    {
      cachedExe = fs::path(candidate);
      return cachedExe;
    }
  }
#endif

  return cachedExe;
}

//----------------------------------------------------------------------------
fs::path F3DBlenderBridge::GetBlendCacheDir()
{
  fs::path base;
#ifdef _WIN32
  const std::wstring localAppData = GetEnvVarW(L"LOCALAPPDATA");
  if (!localAppData.empty())
  {
    base = fs::path(localAppData) / L"f3d" / L"blendcache";
  }
#else
  if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
  {
    base = fs::path(xdg) / "f3d" / "blendcache";
  }
  else if (const char* home = std::getenv("HOME"); home && *home)
  {
    base = fs::path(home) / ".cache" / "f3d" / "blendcache";
  }
#endif
  if (base.empty())
  {
    std::error_code ec;
    base = fs::temp_directory_path(ec) / "f3d_blendcache";
  }
  std::error_code ec;
  fs::create_directories(base, ec);
  return base;
}

//----------------------------------------------------------------------------
void F3DBlenderBridge::ClearBlendCache()
{
  const fs::path dir = GetBlendCacheDir();
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec))
  {
    std::error_code itemEc;
    if (entry.is_regular_file(itemEc))
    {
      fs::remove(entry.path(), itemEc);
    }
  }
}

//----------------------------------------------------------------------------
void F3DBlenderBridge::GetBlendCacheStats(std::size_t& outCount, std::uintmax_t& outBytes)
{
  outCount = 0;
  outBytes = 0;
  const fs::path dir = GetBlendCacheDir();
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec))
  {
    std::error_code itemEc;
    if (entry.is_regular_file(itemEc) && ToLowerAscii(PathToUtf8(entry.path().extension())) == ".glb")
    {
      const auto sz = entry.file_size(itemEc);
      if (!itemEc)
      {
        ++outCount;
        outBytes += sz;
      }
    }
  }
}

//----------------------------------------------------------------------------
fs::path F3DBlenderBridge::ConvertToCachedGlb(
  const fs::path& blendPath, std::string& errorOut, const std::atomic<bool>* stopFlag)
{
  const fs::path cacheDir = GetBlendCacheDir();
  const std::string key = MakeBlendCacheKey(blendPath);
  const std::shared_ptr<std::mutex> keyLock = GetKeyMutex(key);
  std::lock_guard<std::mutex> lock(*keyLock);

  const fs::path cachedGlb = cacheDir / (key + ".glb");

  std::error_code ec;
  if (fs::is_regular_file(cachedGlb, ec) && fs::file_size(cachedGlb, ec) > 0)
  {
    return cachedGlb;
  }

  const fs::path blenderExe = FindBlenderExecutable();
  if (blenderExe.empty())
  {
    errorOut = "Blender executable not found (install Blender or set F3D_BLENDER_PATH)";
    return {};
  }

  const fs::path scriptPath = EnsureExportScript(cacheDir);
  const fs::path tmpGlb = cacheDir / (key + ".tmp.glb");
  fs::remove(tmpGlb, ec);

  if (!RunBlenderExportGlb(blenderExe, blendPath, scriptPath, tmpGlb, stopFlag))
  {
    fs::remove(tmpGlb, ec);
    const std::string detail = ReadLastBlenderError(cacheDir);
    errorOut = detail.empty()
      ? "Blender failed to export .blend file to GLB"
      : ("Blender export failed: " + detail);
    return {};
  }

  ec.clear();
  if (!fs::is_regular_file(tmpGlb, ec) || fs::file_size(tmpGlb, ec) == 0)
  {
    fs::remove(tmpGlb, ec);
    errorOut = "Blender produced an empty GLB output";
    return {};
  }

  ec.clear();
  fs::rename(tmpGlb, cachedGlb, ec);
  if (ec)
  {
    fs::remove(cachedGlb, ec);
    ec.clear();
    fs::rename(tmpGlb, cachedGlb, ec);
  }
  if (ec)
  {
    fs::remove(tmpGlb, ec);
    errorOut = "Failed to save converted GLB to cache";
    return {};
  }

  return cachedGlb;
}

//----------------------------------------------------------------------------
bool F3DBlenderBridge::ExtractEmbeddedThumbnail(
  const fs::path& blendPath, int& outWidth, int& outHeight, std::vector<unsigned char>& outRgba)
{
  std::ifstream in(blendPath, std::ios::binary);
  if (!in)
  {
    return false;
  }

  std::array<unsigned char, 17> header{};
  in.read(reinterpret_cast<char*>(header.data()), 12);
  if (in.gcount() < 12)
  {
    return false;
  }

  // Must start with uncompressed "BLENDER" magic (compressed zstd/gzip files fall back cleanly)
  if (std::memcmp(header.data(), "BLENDER", 7) != 0)
  {
    return false;
  }

  bool isLargeBHead = false;
  int ptrSize = 8;
  bool bigEndian = false;

  if (header[7] == '-' || header[7] == '_')
  {
    // Standard 12-byte Blender header: BLENDER[ _ | - ][ v | V ][ver3]
    ptrSize = (header[7] == '-') ? 8 : 4;
    bigEndian = (header[8] == 'V');
  }
  else if (header[7] >= '0' && header[7] <= '9')
  {
    // Blender 4.5+ / 5.0 large-header format: BLENDER17-01v0500 (17 bytes total)
    in.read(reinterpret_cast<char*>(header.data() + 12), 5);
    if (in.gcount() < 5)
    {
      return false;
    }
    isLargeBHead = true;
    ptrSize = 8;
    bigEndian = (header[12] == 'V');
  }
  else
  {
    return false;
  }

  // Scan the first few blocks (TEST thumbnail block is always near the very beginning)
  constexpr int maxBlocksToScan = 64;
  for (int blockIdx = 0; blockIdx < maxBlocksToScan && in.good(); ++blockIdx)
  {
    char code[4] = {};
    std::uint64_t dataLen = 0;

    if (isLargeBHead)
    {
      // LargeBHead8 (32 bytes): code(4), SDNAnr(4), old(8), len(8), nr(8)
      std::array<unsigned char, 32> bhead{};
      in.read(reinterpret_cast<char*>(bhead.data()), 32);
      if (in.gcount() < 32)
      {
        return false;
      }
      std::memcpy(code, bhead.data(), 4);
      dataLen = ReadU64(bhead.data() + 16, bigEndian);
    }
    else
    {
      // Classic BHead: code(4), len(4), old(ptrSize), SDNAnr(4), nr(4)
      const std::streamsize bheadSize = 4 + 4 + ptrSize + 4 + 4;
      std::array<unsigned char, 24> bhead{};
      in.read(reinterpret_cast<char*>(bhead.data()), bheadSize);
      if (in.gcount() < bheadSize)
      {
        return false;
      }
      std::memcpy(code, bhead.data(), 4);
      dataLen = ReadU32(bhead.data() + 4, bigEndian);
    }

    if (std::memcmp(code, "ENDB", 4) == 0)
    {
      return false;
    }

    if (std::memcmp(code, "TEST", 4) == 0)
    {
      if (dataLen < 8 || dataLen > 16ULL * 1024ULL * 1024ULL)
      {
        return false;
      }
      std::array<unsigned char, 8> dimsBuf{};
      in.read(reinterpret_cast<char*>(dimsBuf.data()), 8);
      if (in.gcount() < 8)
      {
        return false;
      }
      const int w = static_cast<int>(ReadU32(dimsBuf.data(), bigEndian));
      const int h = static_cast<int>(ReadU32(dimsBuf.data() + 4, bigEndian));
      if (w <= 0 || h <= 0 || w > 1024 || h > 1024)
      {
        return false;
      }
      const std::uint64_t expectedBytes =
        static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h) * 4ULL;
      if (dataLen - 8 < expectedBytes)
      {
        return false;
      }
      outRgba.resize(static_cast<size_t>(expectedBytes));
      in.read(reinterpret_cast<char*>(outRgba.data()), static_cast<std::streamsize>(expectedBytes));
      if (static_cast<std::uint64_t>(in.gcount()) != expectedBytes)
      {
        outRgba.clear();
        return false;
      }
      outWidth = w;
      outHeight = h;
      return true;
    }

    in.seekg(static_cast<std::streamoff>(dataLen), std::ios::cur);
  }

  return false;
}

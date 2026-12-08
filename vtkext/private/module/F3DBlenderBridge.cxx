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
#include <tuple>
#include <utility>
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

std::wstring TrimW(std::wstring s)
{
  while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n'))
  {
    s.erase(s.begin());
  }
  while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n'))
  {
    s.pop_back();
  }
  return s;
}

std::wstring ExpandEnvW(const std::wstring& input)
{
  if (input.find(L'%') == std::wstring::npos)
  {
    return input;
  }
  const DWORD needed = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
  if (needed == 0 || needed > 32768)
  {
    return input;
  }
  std::wstring out(needed, L'\0');
  const DWORD written = ExpandEnvironmentStringsW(input.c_str(), out.data(), needed);
  if (written == 0)
  {
    return input;
  }
  out.resize(wcsnlen(out.c_str(), out.size()));
  return out;
}

fs::path ResolveBlenderExeW(std::wstring raw)
{
  raw = TrimW(std::move(raw));
  if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"')
  {
    raw = raw.substr(1, raw.size() - 2);
  }
  raw = ExpandEnvW(raw);
  if (raw.empty())
  {
    return {};
  }

  std::error_code ec;
  fs::path p(raw);
  if (fs::is_directory(p, ec))
  {
    p = p / L"blender.exe";
  }

  // Prefer blender.exe over blender-launcher.exe because blender-launcher spawns detached
  // and exits immediately before background GLB export finishes.
  const std::string fnameLower = ToLowerAscii(PathToUtf8(p.filename()));
  if (fnameLower == "blender-launcher.exe")
  {
    const fs::path sibling = p.parent_path() / L"blender.exe";
    ec.clear();
    if (fs::is_regular_file(sibling, ec))
    {
      return sibling;
    }
  }

  ec.clear();
  if (fs::is_regular_file(p, ec))
  {
    return p;
  }
  return {};
}

fs::path ParseExeFromCommandString(const std::wstring& cmdRaw)
{
  const std::wstring cmd = TrimW(ExpandEnvW(cmdRaw));
  if (cmd.empty())
  {
    return {};
  }
  if (cmd.front() == L'"')
  {
    const size_t endQuote = cmd.find(L'"', 1);
    if (endQuote != std::wstring::npos)
    {
      if (fs::path p = ResolveBlenderExeW(cmd.substr(1, endQuote - 1)); !p.empty())
      {
        return p;
      }
    }
  }

  // Handle unquoted paths that may contain spaces (e.g. C:\Program Files\...\blender.exe "%1")
  std::wstring lower = cmd;
  std::transform(lower.begin(), lower.end(), lower.begin(),
    [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c; });
  size_t pos = 0;
  while ((pos = lower.find(L".exe", pos)) != std::wstring::npos)
  {
    const std::wstring candidate = cmd.substr(0, pos + 4);
    if (fs::path p = ResolveBlenderExeW(candidate); !p.empty())
    {
      return p;
    }
    pos += 4;
  }

  const size_t spacePos = cmd.find(L' ');
  return ResolveBlenderExeW((spacePos == std::wstring::npos) ? cmd : cmd.substr(0, spacePos));
}

std::wstring QueryRegistryStringW(HKEY root, const wchar_t* subKey, const wchar_t* valueName = nullptr)
{
  HKEY hKey = nullptr;
  if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
  {
    return {};
  }
  DWORD type = 0;
  DWORD bytes = 0;
  std::wstring result;
  if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
    (type == REG_SZ || type == REG_EXPAND_SZ) && bytes > 0)
  {
    std::wstring val(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(val.data()),
          &bytes) == ERROR_SUCCESS)
    {
      val.resize(wcsnlen(val.c_str(), val.size()));
      result = std::move(val);
    }
  }
  RegCloseKey(hKey);
  return result;
}

fs::path QueryRegistryBlenderCommand(HKEY root, const wchar_t* subKey)
{
  const std::wstring val = QueryRegistryStringW(root, subKey, nullptr);
  return val.empty() ? fs::path{} : ParseExeFromCommandString(val);
}

fs::path QueryRegistryProgIdCommand(const std::wstring& progId)
{
  if (progId.empty())
  {
    return {};
  }
  const std::wstring openKey = progId + L"\\shell\\open\\command";
  if (fs::path p = QueryRegistryBlenderCommand(HKEY_CLASSES_ROOT, openKey.c_str()); !p.empty())
  {
    return p;
  }
  const std::wstring clsKey = L"Software\\Classes\\" + openKey;
  if (fs::path p = QueryRegistryBlenderCommand(HKEY_CURRENT_USER, clsKey.c_str()); !p.empty())
  {
    return p;
  }
  const std::wstring lmKey = L"SOFTWARE\\Classes\\" + openKey;
  return QueryRegistryBlenderCommand(HKEY_LOCAL_MACHINE, lmKey.c_str());
}

void ScanUninstallKeyForBlender(HKEY root, const wchar_t* uninstallKey, std::vector<fs::path>& out)
{
  HKEY hUninst = nullptr;
  if (RegOpenKeyExW(root, uninstallKey, 0, KEY_READ, &hUninst) != ERROR_SUCCESS)
  {
    return;
  }
  wchar_t subName[256];
  for (DWORD idx = 0;; ++idx)
  {
    DWORD nameLen = 256;
    if (RegEnumKeyExW(hUninst, idx, subName, &nameLen, nullptr, nullptr, nullptr, nullptr) !=
      ERROR_SUCCESS)
    {
      break;
    }
    const std::wstring fullSub = std::wstring(uninstallKey) + L"\\" + std::wstring(subName, nameLen);
    const std::wstring disp = QueryRegistryStringW(root, fullSub.c_str(), L"DisplayName");
    if (ToLowerAscii(WideToUtf8(disp)).find("blender") == std::string::npos)
    {
      continue;
    }
    if (fs::path p = ResolveBlenderExeW(QueryRegistryStringW(root, fullSub.c_str(), L"InstallLocation"));
        !p.empty())
    {
      out.push_back(std::move(p));
      continue;
    }
    if (fs::path p = ParseExeFromCommandString(QueryRegistryStringW(root, fullSub.c_str(), L"DisplayIcon"));
        !p.empty())
    {
      out.push_back(std::move(p));
    }
  }
  RegCloseKey(hUninst);
}

void ScanSteamLibrariesForBlender(std::vector<fs::path>& out)
{
  std::vector<fs::path> steamRoots;
  for (const auto& [root, subKey, valName] : {
         std::make_tuple(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"),
         std::make_tuple(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"),
         std::make_tuple(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath"),
       })
  {
    const std::wstring sp = TrimW(QueryRegistryStringW(root, subKey, valName));
    if (!sp.empty())
    {
      steamRoots.emplace_back(sp);
    }
  }

  const std::wstring pf86 = GetEnvVarW(L"ProgramFiles(x86)");
  if (!pf86.empty())
  {
    steamRoots.push_back(fs::path(pf86) / L"Steam");
  }

  for (const fs::path& steamRoot : steamRoots)
  {
    if (fs::path exe = ResolveBlenderExeW(
          (steamRoot / L"steamapps" / L"common" / L"Blender" / L"blender.exe").wstring());
        !exe.empty())
    {
      out.push_back(std::move(exe));
    }

    // Parse Steam's libraryfolders.vdf to find Blender installed in secondary Steam library drives
    const fs::path vdfPath = steamRoot / L"steamapps" / L"libraryfolders.vdf";
    std::ifstream in(vdfPath);
    if (!in)
    {
      continue;
    }
    std::string line;
    while (std::getline(in, line))
    {
      const std::string lower = ToLowerAscii(line);
      const size_t keyPos = lower.find("\"path\"");
      if (keyPos == std::string::npos)
      {
        continue;
      }
      const size_t q1 = line.find('"', keyPos + 6);
      if (q1 == std::string::npos)
      {
        continue;
      }
      const size_t q2 = line.find('"', q1 + 1);
      if (q2 == std::string::npos || q2 <= q1 + 1)
      {
        continue;
      }
      std::string rawPath = line.substr(q1 + 1, q2 - q1 - 1);
      // Unescape VDF double backslashes (e.g. "D:\\SteamLibrary" -> "D:\SteamLibrary")
      std::string unescaped;
      unescaped.reserve(rawPath.size());
      for (size_t i = 0; i < rawPath.size(); ++i)
      {
        if (rawPath[i] == '\\' && i + 1 < rawPath.size() && rawPath[i + 1] == '\\')
        {
          unescaped.push_back('\\');
          ++i;
        }
        else
        {
          unescaped.push_back(rawPath[i]);
        }
      }
      const int wlen = MultiByteToWideChar(
        CP_UTF8, 0, unescaped.data(), static_cast<int>(unescaped.size()), nullptr, 0);
      if (wlen <= 0)
      {
        continue;
      }
      std::wstring wpath(static_cast<size_t>(wlen), L'\0');
      MultiByteToWideChar(
        CP_UTF8, 0, unescaped.data(), static_cast<int>(unescaped.size()), wpath.data(), wlen);
      if (fs::path libExe = ResolveBlenderExeW(
            (fs::path(wpath) / L"steamapps" / L"common" / L"Blender" / L"blender.exe").wstring());
          !libExe.empty())
      {
        out.push_back(std::move(libExe));
      }
    }
  }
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

namespace
{
std::mutex& GetFindMutex()
{
  static std::mutex m;
  return m;
}

fs::path& GetCachedBlenderExe()
{
  static fs::path cached;
  return cached;
}

fs::path GetBlenderPathConfigFile()
{
  return F3DBlenderBridge::GetBlendCacheDir().parent_path() / "blender_path.txt";
}

fs::path ReadSavedBlenderPath()
{
  std::ifstream in(GetBlenderPathConfigFile());
  if (!in)
  {
    return {};
  }
  std::string line;
  if (!std::getline(in, line))
  {
    return {};
  }
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
  {
    line.pop_back();
  }
  if (line.empty())
  {
    return {};
  }
#ifdef _WIN32
  const int len = MultiByteToWideChar(
    CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
  if (len <= 0)
  {
    return {};
  }
  std::wstring wide(static_cast<size_t>(len), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), wide.data(), len);
  return ResolveBlenderExeW(wide);
#else
  std::error_code ec;
  fs::path p(line);
  if (fs::is_directory(p, ec))
  {
    p = p / "blender";
  }
  return fs::is_regular_file(p, ec) ? p : fs::path{};
#endif
}
}

//----------------------------------------------------------------------------
bool F3DBlenderBridge::SetBlenderExecutable(const fs::path& exeOrDirPath)
{
  std::lock_guard<std::mutex> lock(GetFindMutex());
#ifdef _WIN32
  const fs::path resolved = ResolveBlenderExeW(exeOrDirPath.wstring());
#else
  std::error_code ec;
  fs::path candidate = exeOrDirPath;
  if (fs::is_directory(candidate, ec))
  {
    candidate = candidate / "blender";
  }
  const fs::path resolved = fs::is_regular_file(candidate, ec) ? candidate : fs::path{};
#endif
  if (resolved.empty())
  {
    return false;
  }
  GetCachedBlenderExe() = resolved;
  const fs::path cfg = GetBlenderPathConfigFile();
  std::error_code dirEc;
  fs::create_directories(cfg.parent_path(), dirEc);
  std::ofstream out(cfg, std::ios::trunc);
  if (out)
  {
    out << PathToUtf8(resolved) << "\n";
  }
  return true;
}

//----------------------------------------------------------------------------
fs::path F3DBlenderBridge::FindBlenderExecutable()
{
  std::lock_guard<std::mutex> lock(GetFindMutex());
  fs::path& cachedExe = GetCachedBlenderExe();
  std::error_code ec;
  if (!cachedExe.empty() && fs::is_regular_file(cachedExe, ec))
  {
    return cachedExe;
  }
  cachedExe.clear();

  // 0. Saved manual override in %LOCALAPPDATA%\f3d\blender_path.txt
  if (fs::path saved = ReadSavedBlenderPath(); !saved.empty())
  {
    cachedExe = std::move(saved);
    return cachedExe;
  }

#ifdef _WIN32
  // 1. Explicit override via F3D_BLENDER_PATH (accepts exe or folder)
  if (fs::path envExe = ResolveBlenderExeW(GetEnvVarW(L"F3D_BLENDER_PATH")); !envExe.empty())
  {
    cachedExe = std::move(envExe);
    return cachedExe;
  }

  // 2. Search PATH for blender.exe
  std::wstring foundPath(32768, L'\0');
  const DWORD foundLen = SearchPathW(
    nullptr, L"blender.exe", nullptr, static_cast<DWORD>(foundPath.size()), foundPath.data(), nullptr);
  if (foundLen > 0 && foundLen < foundPath.size())
  {
    foundPath.resize(foundLen);
    if (fs::path pathExe = ResolveBlenderExeW(foundPath); !pathExe.empty())
    {
      cachedExe = std::move(pathExe);
      return cachedExe;
    }
  }

  // 3. Windows file association registry (UserChoice ProgId, .blend ProgId, blendfile, App Paths)
  if (fs::path regExe = QueryRegistryProgIdCommand(QueryRegistryStringW(
        HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.blend\\UserChoice",
        L"ProgId"));
      !regExe.empty())
  {
    cachedExe = std::move(regExe);
    return cachedExe;
  }
  if (fs::path regExe = QueryRegistryProgIdCommand(QueryRegistryStringW(HKEY_CLASSES_ROOT, L".blend"));
      !regExe.empty())
  {
    cachedExe = std::move(regExe);
    return cachedExe;
  }
  for (const auto& [root, subKey] : {
         std::make_pair(HKEY_CLASSES_ROOT, L"blendfile\\shell\\open\\command"),
         std::make_pair(HKEY_CURRENT_USER, L"Software\\Classes\\blendfile\\shell\\open\\command"),
         std::make_pair(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\blendfile\\shell\\open\\command"),
         std::make_pair(HKEY_CLASSES_ROOT, L"Applications\\blender.exe\\shell\\open\\command"),
       })
  {
    if (fs::path regExe = QueryRegistryBlenderCommand(root, subKey); !regExe.empty())
    {
      cachedExe = std::move(regExe);
      return cachedExe;
    }
  }
  for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER })
  {
    if (fs::path appPath = ResolveBlenderExeW(QueryRegistryStringW(
          root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\blender.exe"));
        !appPath.empty())
    {
      cachedExe = std::move(appPath);
      return cachedExe;
    }
  }

  std::vector<fs::path> candidates;

  // 4. Steam installs (reads Valve\Steam registry + steamapps\libraryfolders.vdf across all drives)
  ScanSteamLibrariesForBlender(candidates);

  // 4b. Windows Uninstall registry entries (finds Blender MSI installs on ANY drive/custom folder)
  ScanUninstallKeyForBlender(
    HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", candidates);
  ScanUninstallKeyForBlender(HKEY_LOCAL_MACHINE,
    L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall", candidates);
  ScanUninstallKeyForBlender(
    HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", candidates);

  // 5. Scan Program Files, LocalAppData, Steam, and common folders across all fixed drives
  std::vector<fs::path> searchRoots;
  const std::wstring pf = GetEnvVarW(L"ProgramFiles");
  if (!pf.empty())
  {
    searchRoots.push_back(fs::path(pf) / L"Blender Foundation");
  }
  const std::wstring pf86 = GetEnvVarW(L"ProgramFiles(x86)");
  if (!pf86.empty())
  {
    searchRoots.push_back(fs::path(pf86) / L"Blender Foundation");
    if (fs::path steamExe = ResolveBlenderExeW(
          (fs::path(pf86) / L"Steam" / L"steamapps" / L"common" / L"Blender" / L"blender.exe").wstring());
        !steamExe.empty())
    {
      candidates.push_back(std::move(steamExe));
    }
  }
  const std::wstring localApp = GetEnvVarW(L"LOCALAPPDATA");
  if (!localApp.empty())
  {
    searchRoots.push_back(fs::path(localApp) / L"Programs" / L"Blender Foundation");
  }

  const DWORD driveMask = GetLogicalDrives();
  for (int i = 0; i < 26; ++i)
  {
    if ((driveMask & (1u << i)) == 0)
    {
      continue;
    }
    const std::wstring rootStr = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":\\";
    if (GetDriveTypeW(rootStr.c_str()) != DRIVE_FIXED)
    {
      continue;
    }
    const fs::path driveRoot(rootStr);
    searchRoots.push_back(driveRoot / L"Program Files" / L"Blender Foundation");
    searchRoots.push_back(driveRoot / L"Blender Foundation");
    if (fs::path directExe = ResolveBlenderExeW((driveRoot / L"Blender" / L"blender.exe").wstring());
        !directExe.empty())
    {
      candidates.push_back(std::move(directExe));
    }
    if (fs::path steamLibExe = ResolveBlenderExeW(
          (driveRoot / L"SteamLibrary" / L"steamapps" / L"common" / L"Blender" / L"blender.exe").wstring());
        !steamLibExe.empty())
    {
      candidates.push_back(std::move(steamLibExe));
    }
  }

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
    fs::path p(envOverride);
    if (fs::is_directory(p, ec))
    {
      p = p / "blender";
    }
    if (fs::is_regular_file(p, ec))
    {
      cachedExe = p;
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
    errorOut = "Blender executable not found (press Ctrl+H -> set_blender_path <path>, or set F3D_BLENDER_PATH)";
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

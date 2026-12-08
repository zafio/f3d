/**
 * @class   F3DBlenderBridge
 * @brief   Blender CLI bridge for loading modern .blend files (Blender 3.x/4.x+)
 *          via cached GLB conversion and fast embedded thumbnail extraction.
 */

#ifndef F3DBlenderBridge_h
#define F3DBlenderBridge_h

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

class F3DBlenderBridge
{
public:
  /**
   * Returns true if the path has a .blend extension (case-insensitive).
   */
  static bool IsBlendFile(const std::filesystem::path& filePath);

  /**
   * Locate the installed Blender executable (checks saved blender_path.txt, F3D_BLENDER_PATH,
   * PATH, Windows registry/Uninstall/UserChoice associations, and all local drives).
   * Returns an empty path if Blender is not found.
   */
  static std::filesystem::path FindBlenderExecutable();

  /**
   * Manually set and persist the path to blender.exe (or the folder containing blender.exe).
   * Returns true if the path resolved to an existing executable.
   */
  static bool SetBlenderExecutable(const std::filesystem::path& exeOrDirPath);

  /**
   * Directory used to store converted .glb cache files.
   */
  static std::filesystem::path GetBlendCacheDir();

  /**
   * Clear all cached .glb files on disk.
   */
  static void ClearBlendCache();

  /**
   * Compute total file count and byte size of cached .glb files on disk.
   */
  static void GetBlendCacheStats(std::size_t& outCount, std::uintmax_t& outBytes);

  /**
   * Convert a .blend file to a cached .glb file using Blender in background mode.
   * Reuses an existing cached .glb if path + file size + modification time match.
   * Returns an empty path on failure and populates errorOut.
   */
  static std::filesystem::path ConvertToCachedGlb(const std::filesystem::path& blendPath,
    std::string& errorOut, const std::atomic<bool>* stopFlag = nullptr);

  /**
   * Fast-path reader for the uncompressed embedded RGBA preview thumbnail (TEST block)
   * inside a .blend file. Returns false if the file is compressed (zstd/gzip) or has
   * no embedded preview block.
   */
  static bool ExtractEmbeddedThumbnail(const std::filesystem::path& blendPath, int& outWidth,
    int& outHeight, std::vector<unsigned char>& outRgba);
};

#endif

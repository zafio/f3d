/**
 * @class   F3DFileBrowser
 * @brief   Dockable ImGui directory browser with built-in disk-cached 3D thumbnails,
 *          favorites, folder drag-and-drop, and Alt+LMB side switching.
 */

#ifndef F3DFileBrowser_h
#define F3DFileBrowser_h

#include <memory>
#include <string>
#include <vector>

class vtkOpenGLRenderWindow;

class F3DFileBrowser
{
public:
  F3DFileBrowser();
  ~F3DFileBrowser();

  F3DFileBrowser(const F3DFileBrowser&) = delete;
  F3DFileBrowser& operator=(const F3DFileBrowser&) = delete;

  /**
   * Release OpenGL thumbnail textures before the GL context is destroyed.
   */
  void ReleaseGraphicsResources(vtkOpenGLRenderWindow* renWin);

  /**
   * Sync the active file highlight and (on first load or external open) navigate
   * the directory browser to its parent folder.
   */
  void SetActiveFilePath(const std::string& filePath);

  /**
   * Sync the list of pinned HDRI file paths and the currently active HDRI path.
   */
  void SetPinnedHDRIs(
    const std::vector<std::string>& pinnedPaths, const std::string& activeHdriPath);

  /**
   * Render the file browser panel and process thumbnail uploads.
   * Returns a non-empty file or folder path if the user clicked a file or dropped a folder.
   * If outPinTogglePath is non-null and the user clicked an HDRI pin icon, it receives that path.
   * If outIsHdri is non-null, it is set to true when the returned path is an HDRI (.hdr/.exr).
   * Pass suppressHotkeys=true when another modal overlay (such as Ctrl+H palette) is open.
   */
  std::string Render(vtkOpenGLRenderWindow* renWin, const double backdropColor[3],
    double backdropOpacity, double fontScale, bool suppressHotkeys = false,
    std::string* outPinTogglePath = nullptr, bool* outIsHdri = nullptr);

  /**
   * Width in pixels currently occupied on the left edge (0 when collapsed or docked right).
   */
  float GetOccupiedWidth() const;

  /**
   * Width in pixels currently occupied on the right edge (0 when collapsed or docked left).
   */
  float GetRightOccupiedWidth() const;

  bool IsOpen() const;
  void SetOpen(bool open);
  bool IsDockedRight() const;

private:
  struct Internals;
  std::unique_ptr<Internals> Pimpl;
};

#endif

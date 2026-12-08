/**
 * @class   F3DCommandPalette
 * @brief   Central Ctrl+H ImGui command palette with live search and hotkey editor.
 */

#ifndef F3DCommandPalette_h
#define F3DCommandPalette_h

#include "vtkF3DUIActor.h"

#include <memory>
#include <string>
#include <vector>

class F3DCommandPalette
{
public:
  F3DCommandPalette();
  ~F3DCommandPalette();

  F3DCommandPalette(const F3DCommandPalette&) = delete;
  F3DCommandPalette& operator=(const F3DCommandPalette&) = delete;

  /**
   * Update the list of available commands and their current bindings.
   */
  void SetEntries(const std::vector<vtkF3DUIActor::CommandPaletteEntry>& entries);

  /**
   * Render the Ctrl+H command palette if open, and handle the Ctrl+H toggle shortcut.
   * Returns a non-empty command string to queue via TriggerEvent if the user ran a command
   * or bound/unbound a hotkey.
   */
  std::string Render(const double backdropColor[3], double backdropOpacity, double fontScale);

  bool IsOpen() const;

private:
  struct Internals;
  std::unique_ptr<Internals> Pimpl;
};

#endif

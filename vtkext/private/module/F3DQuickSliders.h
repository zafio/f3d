/**
 * @class   F3DQuickSliders
 * @brief   Compact bottom-of-viewport ImGui slider popups for Line Width (Ctrl+E)
 *          and Background / Edge Color (Ctrl+B).
 */
#ifndef F3DQuickSliders_h
#define F3DQuickSliders_h

#include <memory>
#include <string>

class vtkOpenGLRenderWindow;

class F3DQuickSliders
{
public:
  F3DQuickSliders();
  ~F3DQuickSliders();

  F3DQuickSliders(const F3DQuickSliders&) = delete;
  F3DQuickSliders& operator=(const F3DQuickSliders&) = delete;

  /**
   * Toggle the bottom Line Width (render.line_width) slider popup.
   */
  void ToggleLineWidth();

  /**
   * Toggle the bottom Background Value & Edge Color sliders popup.
   */
  void ToggleColors();

  /**
   * Sync current option values from F3D (ignored for a slider while the user is actively dragging it).
   */
  void SetValues(double lineWidth, double backgroundValue, double edgeColorValue);

  /**
   * Returns true if either popup is currently open.
   */
  bool IsOpen() const;

  /**
   * Render the active bottom slider popup (if any).
   * Returns a non-empty F3D command string whenever the user adjusts a slider or clicks Reset.
   */
  std::string Render(vtkOpenGLRenderWindow* renWin, const double backdropColor[3],
    double backdropOpacity, double fontScale, float leftOccupiedWidth, float rightOccupiedWidth);

private:
  struct Internals;
  std::unique_ptr<Internals> Pimpl;
};

#endif

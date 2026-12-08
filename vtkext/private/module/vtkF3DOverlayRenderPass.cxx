#include "vtkF3DOverlayRenderPass.h"

#include "vtkF3DRenderPass.h"

#include <vtkCameraPass.h>
#include <vtkDefaultPass.h>
#include <vtkInformation.h>
#include <vtkObjectFactory.h>
#include <vtkOpenGLError.h>
#include <vtkOpenGLFramebufferObject.h>
#include <vtkOpenGLQuadHelper.h>
#include <vtkOpenGLRenderUtilities.h>
#include <vtkOpenGLRenderWindow.h>
#include <vtkOpenGLShaderCache.h>
#include <vtkOpenGLState.h>
#include <vtkProp.h>
#include <vtkRenderState.h>
#include <vtkRenderer.h>
#include <vtkShaderProgram.h>
#include <vtkTextureObject.h>

vtkStandardNewMacro(vtkF3DOverlayRenderPass);

// ----------------------------------------------------------------------------
void vtkF3DOverlayRenderPass::Render(const vtkRenderState* s)
{
  this->Initialize(s);

  double bgColor[3];
  vtkRenderer* r = s->GetRenderer();
  r->GetBackground(bgColor);

  // force background to full black when generating offscreen layers to avoid blending
  // problems when compositing layers in the Blend() function
  r->SetBackground(0.0, 0.0, 0.0);

  vtkRenderState overlayState(s->GetRenderer());
  overlayState.SetPropArrayAndCount(
    this->OverlayProps.data(), static_cast<int>(this->OverlayProps.size()));
  overlayState.SetFrameBuffer(s->GetFrameBuffer());
  this->OverlayPass->Render(&overlayState);

  r->SetBackground(bgColor);

  this->CompositeOverlay(s);
}

// ----------------------------------------------------------------------------
void vtkF3DOverlayRenderPass::ReleaseGraphicsResources(vtkWindow* w)
{
  this->Superclass::ReleaseGraphicsResources(w);
  this->HasValidSceneTexture = false;
  this->CachedSize[0] = 0;
  this->CachedSize[1] = 0;

  if (this->QuadHelper)
  {
    this->QuadHelper->ReleaseGraphicsResources(w);
  }
  if (this->OverlayPass)
  {
    this->OverlayPass->ReleaseGraphicsResources(w);
    this->OverlayPass = nullptr;
  }
  if (this->FrameBufferObject)
  {
    this->FrameBufferObject->ReleaseGraphicsResources(w);
    this->FrameBufferObject = nullptr;
  }
  if (this->ColorTexture)
  {
    this->ColorTexture->ReleaseGraphicsResources(w);
    this->ColorTexture = nullptr;
  }
}

// ----------------------------------------------------------------------------
void vtkF3DOverlayRenderPass::Initialize(const vtkRenderState* s)
{
  this->OverlayProps.clear();

  // assign props to the overlay pass
  vtkProp* const* props = s->GetPropArray();
  for (int i = 0; i < s->GetPropArrayCount(); i++)
  {
    vtkProp* prop = props[i];
    if (!vtkProp3D::SafeDownCast(prop))
    {
      this->OverlayProps.push_back(prop);
    }
  }

  // Reuse the persistent overlay framebuffer pass across frames instead of destroying
  // and reallocating OpenGL FBOs/textures on every single frame (prevents GPU pipeline
  // stalls on older GPUs such as NVIDIA GT 630).
  if (!this->OverlayPass)
  {
    const vtkNew<vtkDefaultPass> overlayP;
    vtkNew<vtkCameraPass> overlayCamP;
    overlayCamP->SetDelegatePass(overlayP);

    this->OverlayPass = vtkSmartPointer<vtkF3DPreserveCameraFramebufferPass>::New();
    this->OverlayPass->SetDepthFormat(vtkTextureObject::Fixed24);
    this->OverlayPass->SetDelegatePass(overlayCamP);
  }
}

// ----------------------------------------------------------------------------
void vtkF3DOverlayRenderPass::CompositeOverlay(const vtkRenderState* s)
{
  vtkOpenGLClearErrorMacro();

  this->NumberOfRenderedProps = 0;

  vtkRenderer* r = s->GetRenderer();
  vtkOpenGLRenderWindow* renWin = static_cast<vtkOpenGLRenderWindow*>(r->GetRenderWindow());
  vtkOpenGLState* ostate = renWin->GetState();
  const vtkOpenGLState::ScopedglEnableDisable bsaver(ostate, GL_BLEND);
  const vtkOpenGLState::ScopedglEnableDisable dsaver(ostate, GL_DEPTH_TEST);

  assert(this->DelegatePass != nullptr);

  // create FBO and texture
  int pos[2];
  int size[2];
  r->GetTiledSizeAndOrigin(&size[0], &size[1], &pos[0], &pos[1]);

  if (this->ColorTexture == nullptr)
  {
    this->ColorTexture = vtkSmartPointer<vtkTextureObject>::New();
    this->ColorTexture->SetContext(renWin);
    this->ColorTexture->SetMinificationFilter(vtkTextureObject::Linear);
    this->ColorTexture->SetMagnificationFilter(vtkTextureObject::Linear);
    this->ColorTexture->SetWrapS(vtkTextureObject::ClampToEdge);
    this->ColorTexture->SetWrapT(vtkTextureObject::ClampToEdge);
    this->ColorTexture->Allocate2D(size[0], size[1], 4, VTK_UNSIGNED_CHAR);
    this->HasValidSceneTexture = false;
  }

  if (this->CachedSize[0] != size[0] || this->CachedSize[1] != size[1])
  {
    this->ColorTexture->Resize(size[0], size[1]);
    this->HasValidSceneTexture = false;
  }

  if (this->FrameBufferObject == nullptr)
  {
    this->FrameBufferObject = vtkSmartPointer<vtkOpenGLFramebufferObject>::New();
    this->FrameBufferObject->SetContext(renWin);
  }

  vtkInformation* info = r->GetInformation();
  const bool uiOnly = info && info->Has(vtkF3DRenderPass::RENDER_UI_ONLY());

  // When rendering UI-only frames (e.g. idle event loop ticks or hovering/scrolling the
  // sidebar), reuse the cached scene ColorTexture instead of re-running all post-process
  // passes every frame.
  if (!uiOnly || !this->HasValidSceneTexture)
  {
    renWin->GetState()->PushFramebufferBindings();
    this->RenderDelegate(
      s, size[0], size[1], size[0], size[1], this->FrameBufferObject, this->ColorTexture);
    renWin->GetState()->PopFramebufferBindings();
    this->CachedSize[0] = size[0];
    this->CachedSize[1] = size[1];
    this->HasValidSceneTexture = true;
  }

  if (!this->QuadHelper)
  {
    std::string FSSource = vtkOpenGLRenderUtilities::GetFullScreenQuadFragmentShaderTemplate();
    vtkShaderProgram::Substitute(FSSource, "//VTK::FSQ::Decl",
      "uniform sampler2D texScene;\n"
      "uniform sampler2D texOverlay;\n"
      "vec3 toLinear(vec3 color) { return pow(color.rgb, vec3(2.2)); }\n"
      "vec3 toSRGB(vec3 color) { return pow(color.rgb, vec3(1.0 / 2.2)); }\n"
      "//VTK::FSQ::Decl");

    vtkShaderProgram::Substitute(FSSource, "//VTK::FSQ::Impl",
      "  vec4 ovlSample = texture(texOverlay, texCoord);\n"
      "  vec4 sceneSample = texture(texScene, texCoord);\n"
      "  if (ovlSample.a <= 0.0001)\n"
      "  {\n"
      "    gl_FragData[0] = sceneSample;\n"
      "  }\n"
      "  else\n"
      "  {\n"
      "    ovlSample.rgb = toLinear(ovlSample.rgb / ovlSample.a) * ovlSample.a;\n"
      "    vec3 initialSceneColor = sceneSample.rgb;\n"
      "    sceneSample.rgb = toLinear(sceneSample.rgb) * sceneSample.a;\n"
      "    sceneSample.rgb = (1.0 - ovlSample.a) * sceneSample.rgb + ovlSample.rgb;\n"
      "    sceneSample.a = (1.0 - ovlSample.a) * sceneSample.a + ovlSample.a;\n"
      "    if (sceneSample.a > 0.0)\n"
      "      sceneSample.rgb = sceneSample.rgb / sceneSample.a;\n"
      "    sceneSample.rgb = toSRGB(sceneSample.rgb);\n"
      "    sceneSample.rgb = (1.0 - sceneSample.a) * initialSceneColor + sceneSample.a * sceneSample.rgb;\n"
      "    gl_FragData[0] = sceneSample;\n"
      "  }\n"
      "//VTK::FSQ::Impl");

    this->QuadHelper =
      std::make_shared<vtkOpenGLQuadHelper>(renWin, nullptr, FSSource.c_str(), nullptr);
    this->QuadHelper->ShaderChangeValue = this->GetMTime();
  }
  else
  {
    renWin->GetShaderCache()->ReadyShaderProgram(this->QuadHelper->Program);
  }

  this->OverlayPass->GetColorTexture()->Activate();
  this->ColorTexture->Activate();

  this->QuadHelper->Program->SetUniformi(
    "texOverlay", this->OverlayPass->GetColorTexture()->GetTextureUnit());
  this->QuadHelper->Program->SetUniformi("texScene", this->ColorTexture->GetTextureUnit());

  ostate->vtkglDisable(GL_BLEND);
  ostate->vtkglDisable(GL_DEPTH_TEST);
  ostate->vtkglViewport(pos[0], pos[1], size[0], size[1]);
  ostate->vtkglScissor(pos[0], pos[1], size[0], size[1]);

  this->QuadHelper->Render();

  this->OverlayPass->GetColorTexture()->Deactivate();
  this->ColorTexture->Deactivate();

  vtkOpenGLCheckErrorMacro("failed after Render");
}

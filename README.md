[![CI](https://img.shields.io/github/actions/workflow/status/f3d-app/f3d/ci.yml?label=CI&logo=github)](https://github.com/f3d-app/f3d/actions/workflows/ci.yml) [![Packaging](https://img.shields.io/github/actions/workflow/status/f3d-app/f3d-superbuild/nightly.yml?label=Packaging&logo=github)](https://github.com/f3d-app/f3d-superbuild) [![codecov](https://codecov.io/gh/f3d-app/f3d/branch/master/graph/badge.svg?token=siwG82IXK7)](https://codecov.io/gh/f3d-app/f3d) [![Downloads](https://img.shields.io/github/downloads/f3d-app/f3d/total.svg)](https://github.com/f3d-app/f3d/releases) [![Sponsors](https://img.shields.io/static/v1?label=Sponsor&message=%E2%9D%A4&logo=GitHub&color=%23fe8e86)](https://f3d.app/thanks) [![Discord](https://discordapp.com/api/guilds/1046005690809978911/widget.png?style=shield)](https://discord.f3d.app) [![Contributor Covenant](https://img.shields.io/badge/Contributor%20Covenant-2.1-4baaaa.svg)](CODE_OF_CONDUCT.md)

# F3D — Custom Fork (GT 630 Optimizations, File Browser, Blender `.blend` Support & Command Palette)

This fork extends [F3D](https://github.com/f3d-app/f3d) (based on commit `38899e37`) with legacy-GPU OpenGL optimizations, an integrated Dear ImGui directory browser with disk-cached thumbnails, automatic Blender `.blend` loading (including Steam installations), a central `Ctrl+H` Command Palette & persistent hotkey editor, and an automated Windows Portable GitHub Actions build.

## Custom Fork Modifications

### 1. Dockable Directory Browser & Cached Thumbnails
- **Toggle panel**: Press `B` to show or hide the directory browser.
- **Resize & Dock Switching**: Use the centered `<>` grip on the panel's inner edge:
  - **LMB + drag** to resize the panel width.
  - **Alt + LMB** to switch docking between the left and right edges (HUD overlays such as CheatSheet, Scene Hierarchy, MetaData, FPS, and Notifications automatically shift to stay clear).
- **Navigation & Views**:
  - Windows drive selector, live search filter, and **Grid / List** toggle.
  - Go to parent directory using the top `../` item (in both Grid and List views), pressing `Delete`, or **right-clicking (RMB) empty space** inside the browser.
  - **Folder Drag & Drop**: Drag any folder from Grid or List mode directly onto the main 3D viewport to load its contents.
  - Automatically syncs to the active file's folder without hijacking navigation when switching between directories.
- **Favorites**:
  - Hover any folder in the main list and click the **heart** icon on the right margin to add/remove it as a favorite.
  - Click the **Favorites** button to toggle a split favorites pane (hover any favorite and click `X` to remove it).
  - Click the attached **dropdown arrow** next to Favorites for a quick-jump popup menu.
- **Disk-Cached Thumbnails**:
  - Generates 128×128 previews in a low-priority background worker (`--no-config`) and caches them on disk.
  - Includes a **Clear** button and cache size indicator covering both thumbnail and Blender conversion caches.

### 2. Native Blender `.blend` Support (Including Steam Installs)
- Opens `.blend` files directly from the file browser, drag-and-drop, or CLI by exporting them via Blender to a cached `.glb` using a resilient multi-fallback export script (automatic Object-mode switch, modifier/material fallbacks, per-file locking, and console error logging).
- Extracts uncompressed embedded `.blend` thumbnails (`TEST` block) in `<2 ms`, or pre-warms the shared `.glb` cache for compressed `.blend` files.
- **Automatic Blender Detection (Windows)** checks in order:
  1. Manual override saved in `%LOCALAPPDATA%\f3d\blender_path.txt` (via `Ctrl+H` → `set_blender_path <path>`)
  2. `F3D_BLENDER_PATH` environment variable (accepts `blender.exe` or its folder)
  3. System `PATH`
  4. **Steam installs**: reads `HKCU\Software\Valve\Steam` / `HKLM\SOFTWARE\WOW6432Node\Valve\Steam` and parses `steamapps\libraryfolders.vdf` to locate `steamapps\common\Blender\blender.exe` across primary and secondary Steam library drives
  5. **Windows Registry**: `UserChoice`, `.blend` ProgId, `blendfile`, `Applications\blender.exe`, `App Paths`, and `Uninstall` keys
  6. Standard installation paths across local fixed drives (`Blender Foundation`, `SteamLibrary`, `Scoop`, `Chocolatey`)
  - Automatically resolves `blender-launcher.exe` to sibling `blender.exe` so headless exports wait properly for completion.

### 3. Central Command Palette & Persistent Hotkey Editor (`Ctrl+H`)
- Press `Ctrl+H` to open the centered Command Palette with live multi-word filtering across all F3D commands and options.
- **1-click Run**, interactive **Bind** key capture, `X` to unbind, and a custom command input bar.
- Adds built-in commands:
  - `bind <key> <command>` / `unbind <key>` — bind or remove hotkeys interactively.
  - `reload_user_hotkeys` — automatically re-applies saved custom hotkeys on startup and across file switches.
  - `set_blender_path <path>` — set and persist the path to `blender.exe` (or its directory) from inside F3D.

### 4. Legacy GPU / NVIDIA GT 630 Render Pipeline Optimizations
- **`vtkF3DOverlayRenderPass`**: Eliminates per-frame OpenGL FBO destruction/reallocation, caches the rendered 3D scene texture across UI-only frames, and skips `pow()` shader work outside UI regions.
- **`vtkF3DRenderPass`**: Switches the main pass from `Float32` (16 B/px) to `Fixed8` (4 B/px) / `Float16` (8 B/px) with `Fixed24` depth, skips empty skybox/reflection/armature FBOs, and removes redundant `pow()` round-trips.
- **Default Config (`resources/configs/config.d/05_all.json`)**: Ships with lightweight defaults (`blending: none`, `anti-aliasing: none`, `grid-reflection: 0`, `hdri-ambient: false`, `tone-mapping: false`, `dpi-aware: false`, `remove-empty-file-groups: false`).

### 5. Automated Windows Portable Build (GitHub Actions)
- Workflow: `.github/workflows/build-windows-gt630.yml` (**Build Windows Portable (GT630 + File Browser)**).
- Runs on `windows-2022` (manual `workflow_dispatch` or push to `master`/`main`) using minimal cached VTK dependencies + Assimp, Draco, and Native plugins.
- Builds target `f3d` before `install` to prevent intermittent parallel MSBuild `F3DIcon.h` race conditions.
- Produces a self-contained portable artifact: `F3D-Windows-GT630-x64.zip`.

### Quick Shortcuts & Local Data Paths

| Shortcut / Action | Description |
|---|---|
| `B` | Toggle Directory Browser panel |
| `Ctrl+H` | Open Command Palette & Hotkey Editor |
| `<>` grip + **LMB drag** | Resize Directory Browser width |
| `<>` grip + **Alt+LMB** | Switch Directory Browser between left and right dock |
| `Delete` / `../` / **RMB** (empty space) | Navigate to parent directory |
| **Drag folder** onto viewport | Load folder in the 3D scene |

| Path (Windows) | Purpose |
|---|---|
| `%LOCALAPPDATA%\f3d\thumbcache` | Cached 128×128 browser thumbnails |
| `%LOCALAPPDATA%\f3d\blendcache` | Cached `.glb` conversions from `.blend` files |
| `%LOCALAPPDATA%\f3d\browser_state.ini` | Saved browser width, dock side, and favorites |
| `%LOCALAPPDATA%\f3d\custom_hotkeys.txt` | Persistent custom hotkeys from `Ctrl+H` |
| `%LOCALAPPDATA%\f3d\blender_path.txt` | Optional manual Blender executable override (`set_blender_path`) |

---

# F3D - fast and minimalist 3D viewer

By the F3D-APP Foundation.

<img src="https://raw.githubusercontent.com/f3d-app/f3d/master/resources/logo.svg" align="left" width="20px"/>
F3D (pronounced `/fɛd/`) is a fast and minimalist 3D viewer desktop application. It supports many file formats, from digital content to scientific datasets, including glTF, USD, STL, STEP, PLY, OBJ, FBX, and Alembic. It can show animations, generate thumbnails, and provide many rendering and texturing options including real-time physically based rendering and raytracing.
<br clear="left"/>

It is fully controllable from the command line and supports configuration files. It supports interactive hotkeys, drag and drop, and integration into file managers.

F3D also contains libf3d, a simple library to render meshes, with a C++17 API and C, Python, Java, and JavaScript bindings.

<img src="https://media.githubusercontent.com/media/f3d-app/f3d-website/refs/heads/main/static/images/typical.png" width="640" />

_A typical render by F3D_

<img src="https://user-images.githubusercontent.com/3129530/194735261-dd6f1c1c-fa57-47b0-9d27-f735d18ccd5e.gif" width="640" />

_Animation of a glTF file within F3D_

<img src="https://media.githubusercontent.com/media/f3d-app/f3d-website/refs/heads/main/static/images/directScalars.png" width="640" />

_A direct scalars render by F3D_

See the [gallery](https://f3d.app/gallery) for more images, take a look at the [changelog](doc/CHANGELOG.md) or go to the [download page](https://f3d.app/download) to download and install F3D!

You can even use F3D directly in your [browser](https://f3d.app/viewer)!

If you need any help or want to discuss with other F3D users and developers, head over to our [Discord](https://discord.f3d.app).

# Installation

Install F3D from the [download page](https://f3d.app/download), which lists the latest release packages and installation options for supported platforms. Once installed, the `f3d` command should be available from your terminal.

# Quickstart

Open a file directly in F3D or from the command line by running:

```
f3d /path/to/file.ext
```

Optionally, append `--output=/path/to/img.png` to save the rendering into an image file.

See the [quickstart guide](doc/user/01-QUICKSTART.md) for more information about getting started with F3D.

# Documentation

- To get started, please take a look at the [user documentation](doc/user/01-QUICKSTART.md).
- If you need any help, are looking for a feature or found a bug, please open an [issue](https://github.com/f3d-app/f3d/issues).
- If you want to use the libf3d, please take a look at its [documentation](doc/libf3d/01-OVERVIEW.md).
- If you want to build F3D, please take a look at the [contribution guide](CONTRIBUTING.md).

# Support

F3D needs your help!

If you can, please consider sponsoring F3D. Even a small donation would help us offset the recurring maintenance costs.
With enough sponsors, F3D can grow faster and stronger! Read the [sponsorship page](https://f3d.app/thanks).

If you are an industry user of F3D and want to make sure it can keep growing and being maintained, [please reach out](https://f3d.app/thanks)!

In any case, please star it on GitHub and share the word about it!

## Sponsors

Many thanks to our sponsors for supporting F3D

<a href="https://nlnet.nl/project/F3D/" target="_blank"><img src="https://nlnet.nl/image/logos/NGI0Core_tag.svg" height="45"/></a>
<a href="https://www.testmuai.com/?utm_medium=sponsor&utm_source=f3d-app" target="_blank"><img src="https://github.com/f3d-app/f3d-website/raw/refs/heads/main/static/sponsors/testmu.svg" height="32"/></a>
<a href="https://www.opendronemap.org/" target="_blank"><img src="https://f3d.app/assets/images/opendronemap-95d4ad6e24c091a06ec00e1828e1eb38.png" height="45" /></a>

# Vision

As a minimalist 3D viewer F3D aims to:

- Support as many 3D file formats as possible
- Support many types of renderings (textures, edges, etc... ) and visualizations (meshes, volumic, point sprites)
- Support any and all use-cases dealing with 3D datasets
- Let any user easily and quickly view any model with good defaults
- Be as configurable as possible
- Be fully controllable from the command line and configuration file
- Be usable non-interactively
- Be as modular as possible to be built with a small number of dependencies

but there is no plan to:

- Provide a classic mouse-based UI, with menus and buttons
- Provide data processing tools
- Provide export feature

# Contributing

F3D is a community-driven, inclusive and beginner-friendly project. We love to see how the project is growing thanks to the contributions from the community. We would love to see your face in the list below! If you want to contribute to F3D, you are very welcome to! Take a look at our [contribution documentation](CONTRIBUTING.md), [governance documentation](doc/dev/11-GOVERNANCE.md) and [code of conduct](CODE_OF_CONDUCT.md).

<a href="https://github.com/f3d-app/f3d/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=f3d-app/f3d" />
</a>

Please note that F3D is not a AI friendly project in order to limit maintainer load.
Note that it can be used in specific case, please review carefully the [AI policy](AI_POLICY.md) if you use generative AI.

# Acknowledgments

F3D was initially created by [Kitware SAS](https://www.kitware.eu/), by Joachim Pouderoux, Michael Migliore and Mathieu Westphal, and is relying on many awesome open source projects, including [VTK](https://vtk.org/), [OCCT](https://dev.opencascade.org/), [Assimp](https://www.assimp.org/), [Alembic](http://www.alembic.io/), [Draco](https://google.github.io/draco/), [web-ifc](https://github.com/ThatOpen/engine_web-ifc), [OpenUSD](https://openusd.org/release/index.html), [OpenVDB](https://www.openvdb.org/), [PDAL](https://pdal.org), [OSPRay](https://www.ospray.org/) and [ImGui](https://github.com/ocornut/imgui/).

# License

F3D can be used and distributed under the 3-Clause BSD License, see the [license](LICENSE.md).
F3D integrates the sources of other libraries and tools, all under permissive licenses, see the [third party licenses](THIRD_PARTY_LICENSES.md).
F3D packages rely on other libraries and tools, all under permissive licenses, all listed in the respective packages.

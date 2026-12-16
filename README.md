# Screenshot

A small, fast region screenshot overlay for **Windows** (C/Win32/GDI), **macOS** (Objective-C/Cocoa), and **Linux Wayland/COSMIC** (C/Wayland + cairo, no toolkit). It darkens the desktop, lets you drag out a selection and copy it to the clipboard, and can be launched from the tray, menu bar, or COSMIC panel applet.

## Features

- **Selection Creation**: Left-click and drag to create a selection
- **Selection Movement**: Drag inside the selection to move it
- **Resize Handles**: Drag handles to resize (handles flip when crossing sides)
- **Clipboard Integration**: Copy selection to clipboard with Enter or Cmd+C (macOS) / Ctrl+C (Windows)
- **Cancel**: Esc or right-click
- **System Tray / Menu Bar**: Launch from the tray icon (Windows) or menu bar (macOS)
- **COSMIC Applet**: Launch from the COSMIC panel on Linux
- **Global Hotkey**:
  - **Windows**: PrintScreen opens the overlay
  - **macOS**: Cmd+Shift+4 opens the overlay

## Usage

### Screenshot Interface

| Action                                                | Result                     |
| ----------------------------------------------------- | -------------------------- |
| **Left-click + drag**                                 | Create a selection         |
| **Drag inside selection**                             | Move the selection         |
| **Drag handles**                                      | Resize the selection       |
| **Enter** or **Cmd+C** (macOS) / **Ctrl+C** (Windows) | Copy to clipboard and exit |
| **Esc** or **Right-click**                            | Cancel and exit            |

### Annotations (Linux)

Once there is a selection, a tool bar appears beside it with **Pointer**, **Pen**, **Highlighter**, **Line**, **Arrow**, and **Box**, then buttons for the current thickness (small, medium, large) and color, plus a **Copy** button below it. Clicking either of those opens its choices; picking one closes them. Drawings are included in the copied image.

| Action                         | Result                                                 |
| ------------------------------ | ------------------------------------------------------ |
| **Drag** (Pen)                 | Draw freehand                                          |
| **Drag** (Highlighter)         | Draw a wide, translucent freehand stroke               |
| **Drag** (Line)                | Draw a straight line                                   |
| **Drag** (Arrow)               | Draw an arrow, pointing where the drag ends            |
| **Drag** (Box)                 | Draw a rounded rectangle outline                       |
| **Ctrl+Z** / **Ctrl+Shift+Z**  | Undo / redo a drawing                                  |
| **Esc**                        | Cancel the drawing in progress, then close the open choices, then back to Pointer, then exit |

### System Tray (Windows) / Menu Bar (macOS)

- **Left-click icon**: Launch screenshot overlay
- **Right-click icon** (Windows) / **Click icon** (macOS): Show context menu
  - **Take Screenshot**: Launch overlay
  - **Exit** / **Quit**: Close the application

### Global Hotkey

- **Windows**: PrintScreen (no modifiers needed)
- **macOS**: Cmd+Shift+4

## Building

### Windows

#### Prerequisites

- **MSVC** (Visual Studio Build Tools) with C++ and Windows SDK
- **CMake** (latest version)
- **Ninja** build system

#### Quick Build

Using the provided CMake presets:

```bash
cmake --workflow --preset build
```

#### Manual Build

```bash
mkdir build
cd build
cmake ..
cmake --build . --config Release
```

### macOS

#### Prerequisites

- **Xcode** or **Command Line Tools** (for clang/Objective-C)
- **CMake** (latest version)
- **macOS 12.3+** (Monterey or later) for ScreenCaptureKit

#### Build

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The app bundle will be at `build/screenshot.app`.

#### First Run

On first launch, macOS will prompt for **Screen Recording** permission. Grant permission in:

- **System Settings > Privacy & Security > Screen Recording**

Then restart the app.

#### Running

```bash
open build/screenshot.app
```

Or double-click `screenshot.app` in Finder.

### Linux (Wayland/COSMIC)

#### Prerequisites

- **CMake**
- **pkg-config**
- **wayland-client** and **wayland-scanner** (e.g. `libwayland-dev` and `libwayland-bin`)
- **xkbcommon**
- **cairo**
- **wl-clipboard**
- A compositor with `zwlr_layer_shell_v1` and `ext-image-copy-capture-v1`, such as **COSMIC**, sway, or Hyprland

#### Build

```bash
cmake -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux
```

#### Build COSMIC Applet

```bash
cargo build --release --manifest-path cosmic-applet/Cargo.toml
```

#### Install Locally

```bash
install -Dm755 build-linux/screenshot ~/.local/bin/screenshot
```

Bind `screenshot` to Print Screen. It's a plain Wayland client with no toolkit, so it starts in about a millisecond and nothing runs between screenshots. Pressing the key again while the overlay is open does nothing.

For the COSMIC panel applet, also install:

```bash
install -Dm755 cosmic-applet/target/release/cosmic-applet-screenshot ~/.local/bin/cosmic-applet-screenshot
install -Dm644 cosmic-applet/data/com.screenshot.CosmicApplet.desktop ~/.local/share/applications/com.screenshot.CosmicApplet.desktop
```

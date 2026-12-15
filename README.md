# AuraDE — Fluid Glass-Style Wayland Desktop Environment

[![C99](https://img.shields.io/badge/Language-C99-00599C.svg)](https://en.wikipedia.org/wiki/C99)
[![Wayland](https://img.shields.io/badge/Display%20Server-Wayland-FF7F00.svg)](https://wayland.freedesktop.org/)
[![wlroots](https://img.shields.io/badge/wlroots-0.20-555555.svg)](https://gitlab.freedesktop.org/wlroots/wlroots)
[![GTK4](https://img.shields.io/badge/GUI-GTK4%20(C)-4B8BBE.svg)](https://www.gtk.org/)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

**AuraDE** is a modern, lightweight, native Wayland desktop environment for Linux. Engineered from the ground up in pure C99, wlroots 0.20, scenefx 0.5, and GPU-accelerated NanoVG, AuraDE combines 1:1 continuous multi-finger trackpad physics, Liquid Glass visuals, and a full **CSS theming & layout engine** with the speed and freedom of Linux.

---

## 📸 Screenshots

> *Default AuraDE (Liquid Glass)*
<img width="1366" height="768" alt="image" src="https://github.com/user-attachments/assets/8a921578-817d-4fc6-b346-e21fb7364d52" />

> *Custom CSS Layout Example (ChromeOS Material You Shelf — built purely with CSS)*
<img width="1366" height="768" alt="image" src="https://github.com/user-attachments/assets/85fe9342-e6d8-4753-901b-3aa5bdb8af82" />

> *Control Center, Launchpad & System Settings*

<img width="349" height="377" alt="image" src="https://github.com/user-attachments/assets/88a64337-1f6b-4b82-ba5a-350b6e4462db" />


<img width="1366" height="768" alt="image" src="https://github.com/user-attachments/assets/8a5317b5-5968-4470-9018-402f9f405d93" />
<img width="1366" height="768" alt="image" src="https://github.com/user-attachments/assets/7dffad7d-d6a3-4550-b678-4ee7cc5237b3" />

<img width="1366" height="768" alt="image" src="https://github.com/user-attachments/assets/233ab8ca-1f87-48b3-bb97-48d13a2eeff1" />


> *Dock and Liquid glass presentation*
 
https://github.com/user-attachments/assets/57cb04ce-66bb-43a1-a954-e325c4644ed8


---

## 🌟 Key Highlights

- **1:1 Physics-Driven Gestures**: Continuous scrubbing with zero latency. Move fingers 1 mm and the visual canvas follows in lockstep, backed by damped harmonic spring ODEs and non-linear rubber-banding.
- **Built-in CSS Theming & Layout Engine**: Style and rearrange every shell element (colors, `:root` variables, gradients, radii, shadows, animations, corner positioning, full-width shelves, and even `topbar { merge: dock; }`) via modular `.css` files in `~/.config/aurade/configs/` with instant `inotify` hot-reload and a non-destructive **Custom CSS Themes** toggle in Settings.
- **Liquid Dock**: Parabolic icon magnification, intelligent autohide, dynamic reserved screen area (zero gap at any icon size), running indicator dots, drag-to-reorder pinned apps, and right-click context menu.
- **Minimalist Sun Menu Bar**: Clean top bar with power/system menu, active app title, live CPU thermal & resource monitor, battery profile popover, clock/calendar, and Control Center trigger.
- **Modular Glass Control Center**: Single-click access to Wi-Fi, Bluetooth, per-app & master audio volume, display brightness, Night Light, Dark Mode, and media controls.
- **Launchpad & Instant Flatpak Sync**: Frosted-glass or windowed app launcher with folders, A–Z / Cyrillic sorting, live search, drag-to-pin, and live directory watching so newly installed system and Flatpak apps appear immediately without relogging.
- **Clipboard & Drop Shelf (`Super+V`)**: Draggable floating clipboard & file-staging shelf supporting copied text, copied files, drag-and-drop from file managers/desktop, and drag-out directly into windows.
- **Instant Cross-Workspace `Alt+Tab` Switcher**: Zero-latency GNOME-style application switcher spanning all workspaces.
- **Desktop Widgets & Icons**: Built-in Battery, Calendar, Analog Clock, and Quick Notes widgets (with text selection, Ctrl+C/V, and middle-click paste), plus desktop icons with marquee selection and clipboard actions.
- **Native C + GTK4 Settings Center (`aurade-settings`)**: Fast native control panel covering Wi-Fi, Bluetooth, Printers, Sound, Displays, Workspaces, Mouse & Touchpad, Keyboard & custom shortcuts, Appearance, Widgets, Blur & Glass, Dock, Gestures, Default Apps, and Extensions.
- **Frosted-Glass Notifications**: Native `org.freedesktop.Notifications` D-Bus daemon with interactive click-to-focus, notification center, and calendar popover.

---

## 🎨 CSS Customization (`~/.config/aurade/configs/`)

AuraDE includes a lightweight, native CSS engine that automatically creates commented starter templates in `~/.config/aurade/configs/` on first launch and reloads changes live via `inotify`:

| File | Controls |
| :--- | :--- |
| `theme.css` | Global `:root` CSS variables (`--accent`, `--bg`, etc.) shared across all files |
| `dock.css` | Dock width (`100%` shelf or floating pill), colors, gradients, rounded corners, `dock-launchpad` placement, context menu |
| `topbar.css` | Topbar appearance, `position: bottom`, `display: none`, or `merge: dock;` (merges tray into the dock with scaled ChromeOS-style status pill) |
| `launchpad.css` | Position (`bottom-left`, `bottom-right`, etc.), dimensions, search bar, `transform: translateY(...) scale(...)` open animations |
| `control-center.css` | Corner placement, card/active colors, margins, and slide/scale animations |
| `notifications.css` / `osd.css` | Notification & volume/brightness OSD corner placement, margins, and styling |
| `clipboard.css` / `window-switcher.css` | Clipboard drop-shelf and `Alt+Tab` switcher styling & spring animations |
| `widgets.css` / `music-pill.css` / `lockscreen.css` | Desktop widgets, media pill, and lockscreen styling |
| `settings.css` | Full GTK4 CSS override for `aurade-settings` |

You can disable or re-enable your CSS theme at any time without deleting files via **Settings → Appearance → Custom CSS Themes** (or `aurade-settings --set appearance.custom_css off`).

---

## 🖐️ Gesture Mechanics

Unlike traditional Linux window managers that treat gestures as binary triggers after a delay, AuraDE tracks touch contacts continuously from hardware `evdev` multi-touch slots.

| Gesture | Action | Visual Behavior |
| :--- | :--- | :--- |
| **3 or 4-Finger Swipe Up** | **Mission Control** | Windows scale down smoothly into an organized, non-overlapping grid layout; top Spaces bar slides into view. |
| **3 or 4-Finger Swipe Down** | **App Exposé** | Filters and spreads out all windows belonging to the focused application, dimming background apps. |
| **3 or 4-Finger Swipe Left / Right** | **Spaces (Workspaces)** | Horizontal carousel tracks fingers 1:1 with velocity inheritance and elastic edge rubber-banding. |
| **4-Finger Pinch In / Out** | **Launchpad** | Open windows scale back as the application launcher animates in. Repeating the gesture closes it. |
| **3-Finger Pinch Out / Spread** | **Show Desktop** | Windows scatter radially toward display edges, revealing the wallpaper and widgets. |
| **Mouse Hover on Dock** | **Parabolic Magnification** | Icons expand smoothly under the cursor using cosine-squared parabolic curves. |

### Physics Engine
- **Spring Equation**: Lift-off velocity seeds a damped harmonic oscillator:
  $$\ddot{x} + 2\zeta\omega_0 \dot{x} + \omega_0^2(x - x_{\text{target}}) = 0$$
- **Rubber-Banding**: Swiping past the carousel limits applies non-linear resistance:
  $$x_{\text{display}} = \frac{x}{1 + \frac{|x|}{K}}$$
- **Hardware Precision**: Normalizes raw touchpad coordinates to 1920×1080 reference pixels, rejecting resting jitter, palms (5+ contacts), and firmware touch jumps.

---

## 🎛️ Settings Application (`aurade-settings`)

AuraDE includes a dedicated, native C + GTK4 settings suite (`settings/aurade-settings`):

| Module | Features & Capabilities |
| :--- | :--- |
| **Wi-Fi** | Radio power toggle, live connected network stats (SSID, IP, gateway), available network scan, signal quality, and password authentication dialog. |
| **Bluetooth** | Power and discoverability toggles, automatic `rfkill` unblock, paired accessories management (connect/disconnect/remove), and live device discovery scanning. |
| **Sound** | Master & per-app volume sliders, mute toggle, audio sink selector, channel sound test (`pw-play`), and microphone input gain controls. |
| **Displays** | Panel backlighting slider (`brightnessctl`), resolution mode dropdown, Night Light warm-temperature controls, and live UI scale presets. |
| **Workspaces** | Dynamic workspace management (1 to 16 spaces), visual desktop overview cards, and real-time compositor synchronization. |
| **Mouse & Touchpad** | Tap-to-click, left-handed mode, natural scrolling, and palm rejection (disable-while-typing). |
| **Keyboard** | Multiple XKB layout strings (e.g. `us,ua`), remappable system shortcuts, and editable custom command shortcuts (including power button actions). |
| **Appearance** | Dark/Light glass theme switch, **Custom CSS Themes** toggle, custom accent colour picker, cursor theme & size selector, and wallpaper chooser. |
| **Widgets & Blur/Glass** | Toggle desktop widgets and fine-tune per-element opacity, blur radius, and Liquid Glass effects. |
| **Dock & Gestures** | Dock autohide/intellihide, icon sizing, magnification range, Music Pill placement, 3/4-finger gesture mappings, and live touchpad telemetry. |
| **About** | Hardware specs (CPU, RAM, GPU, Kernel, Hostname) and config reset controls. |

---

## 📦 Prerequisites & Installation

AuraDE requires **wlroots 0.20** and **scenefx 0.5** (built automatically with `make deps`).

### Arch Linux / Manjaro
```bash
sudo pacman -S --needed gcc make pkgconf meson ninja git wlroots0.20 wayland \
                        wayland-protocols libxkbcommon json-c gdk-pixbuf2 \
                        libinput libdrm pixman libxcb xcb-util-wm pam \
                        gtk4 gtk4-layer-shell curl pipewire wireplumber \
                        networkmanager bluez bluez-utils brightnessctl \
                        polkit grim wl-clipboard wf-recorder zlib
```

### Fedora (41+)
```bash
sudo dnf install gcc make pkgconf-pkg-config meson ninja-build git wlroots-devel \
                 wayland-devel wayland-protocols-devel libxkbcommon-devel \
                 cairo-devel pango-devel json-c-devel libinput-devel libdrm-devel \
                 librsvg2-devel pixman-devel libxcb-devel xcb-util-wm-devel \
                 pam-devel gtk4-devel pipewire wireplumber NetworkManager bluez \
                 brightnessctl polkit-devel zlib-devel
```

### Ubuntu / Debian (requires wlroots 0.20+)
```bash
sudo apt install build-essential pkg-config meson ninja-build git libwlroots-0.20-dev \
                 libwayland-dev wayland-protocols libxkbcommon-dev libcairo2-dev \
                 libpango1.0-dev libjson-c-dev libinput-dev libdrm-dev \
                 librsvg2-dev libpixman-1-dev libxcb1-dev libxcb-icccm4-dev \
                 libxcb-ewmh-dev libpam0g-dev libgtk-4-dev \
                 pipewire wireplumber network-manager bluez brightnessctl \
                 libpolkit-agent-1-dev zlib1g-dev
```

### Optional (Aura Connect USB mode & one-click ADB install)
Only needed if you want to connect your Android phone over USB or install `AuraConnect.apk` with the **Install via ADB** button (Wi-Fi and Bluetooth work without it):
- **Arch Linux:** `sudo pacman -S --needed android-tools`
- **Fedora:** `sudo dnf install android-tools`
- **Ubuntu / Debian:** `sudo apt install adb`

---

## 🛠️ Building & Installing

### 1. Build Dependencies (`scenefx-0.5`) & Compositor
```bash
git clone https://github.com/romanykh/aurade.git
cd aurade
make deps       # builds and installs scenefx-0.5 locally into deps/local
make -j$(nproc)
```

### 2. Run Deterministic Gesture Tests
```bash
make test-gestures
```

### 3. Test Nested in an Existing Session
```bash
./test_nested.sh
```

### 4. Install System-Wide (Display Manager Session + Settings)
```bash
sudo make install
```
*(Optional)* Install the WhiteSur GTK3/GTK4 theme system-wide so AuraDE enables it automatically on first launch:
```bash
sudo make install-whitesur
```
To uninstall AuraDE cleanly later:
```bash
sudo make uninstall
```
Log out and choose **AuraDE** from your login screen.

---

## 📁 Source Tree

```
aurade/
├── src/
│   ├── main.c                  # Wayland display server, event loop, seats & inputs
│   ├── server.h                # Server state, view definitions & protocols
│   ├── config/
│   │   ├── config.c            # Hot-reloading configuration store
│   │   ├── config_conf.c       # aurade.conf parser & writer
│   │   ├── config_cli.c        # CLI config getter/setter
│   │   └── style_css.c         # Native CSS theming, variables & layout engine
│   ├── gestures/
│   │   ├── gesture_engine.c    # Multi-touch evdev hardware gesture tracker
│   │   └── physics.c           # Closed-form ODE spring simulation & rubber-banding
│   ├── shell/
│   │   ├── topbar.c            # Sun menu bar, tray popovers & dock-merge mode
│   │   ├── dock.c              # Liquid Dock & full-width CSS shelf
│   │   ├── mission_control.c   # Multi-window Mission Control grid
│   │   ├── launchpad.c         # Application launcher with live search & folders
│   │   ├── control_center.c    # Modular Control Center (Wi-Fi, BT, audio, brightness)
│   │   ├── clipboard_menu.c    # Draggable clipboard & file drop-shelf (Super+V)
│   │   ├── window_switcher.c   # Instant cross-workspace Alt+Tab switcher
│   │   ├── widgets.c           # Desktop widgets (Battery, Calendar, Clock, Notes)
│   │   ├── desktop_icons.c     # Desktop icons with marquee selection & copy/paste
│   │   ├── music_pill.c        # Media pill / Dynamic Island
│   │   ├── screenshot.c        # Interactive region & fullscreen screenshot overlay
│   │   ├── notifications.c     # Desktop notifications D-Bus daemon & calendar
│   │   ├── osd.c               # Volume & brightness OSD
│   │   ├── lockscreen.c        # PAM-authenticated lockscreen
│   │   └── wallpaper.c         # Wallpaper & procedural dynamic gradient background
│   ├── window/
│   │   ├── xdg_shell.c         # Window management and XDG surface lifecycle
│   │   ├── xwayland.c          # XWayland window support
│   │   └── workspace.c         # Multi-workspace carousel & scene translation
│   ├── render/
│   │   └── nvg_buffer.c        # GPU-accelerated NanoVG GLES2 buffer renderer
│   └── util/
│       └── apps.c              # FreeDesktop & Flatpak .desktop scanner + live watcher
├── settings/
│   ├── main.c                  # Native C + GTK4 Settings application
│   ├── pages.c                 # Settings pages & widgets
│   ├── css.h                   # Default dark/light GTK4 theme
│   └── aurade-settings.desktop # Application desktop entry
├── assets/
│   └── icons/
│       └── aurade-settings.svg # Custom AuraDE Settings icon
├── session/
│   ├── aurade-session          # Wayland session startup script & environment setup
│   └── aurade.desktop          # Display manager entry
├── tools/
│   ├── build_cursor_theme.py   # Multi-resolution Aura-Circle cursor generator
│   └── gesture_sim.c           # Synthetic gesture tests
└── Makefile                    # Modular build system
```

---

## 🤝 Credits & Contributors

- **Romanykh** — Creator, product direction, design vision, and testing.
- **Antigravity (Google DeepMind)** — AI engineering & development collaborator.

### Open-Source Libraries & Inspirations

- **[wlroots](https://gitlab.freedesktop.org/wlroots/wlroots)** — Core modular Wayland compositor library.
- **[scenefx](https://github.com/wlrfx/scenefx)** — Scene-graph blur, rounded corners, and shadow rendering (extended with custom Liquid Glass refraction).
- **[NanoVG](https://github.com/memononen/nanovg)** & **[stb](https://github.com/nothings/stb)** — Hardware-accelerated GLES2 vector UI rendering and image/font loading for the shell.
- **[ryohsuke1231/liquid-glass](https://github.com/ryohsuke1231/liquid-glass)** — GNOME Shell extension that inspired AuraDE's optical Liquid Glass edge refraction shader.
- **[vinceliuice/WhiteSur-gtk-theme](https://github.com/vinceliuice/WhiteSur-gtk-theme)** — Optional GTK3/GTK4 theme integrated via `sudo make install-whitesur`.
- **[NASA/JPL-Caltech (SVS 14866)](https://svs.gsfc.nasa.gov/14866/)** — Default wallpaper (*Cepheus B and C*, Public Domain).
---

## ⚖️ Legal & License

- **Source Code**: Released under the [MIT License](LICENSE).
- **Clean-Room Implementation**: AuraDE is an independent, clean-room software project built with standard open-source libraries. Functional desktop interactions, windowing systems, and gesture mechanics are not subject to copyright.
- **Trademarks**: AuraDE uses its own branding and an original minimalist Sun logo. It does not contain third-party proprietary graphics, trademarks, or copyrighted assets.

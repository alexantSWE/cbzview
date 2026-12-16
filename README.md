# cbzview

A fast, lightweight, hardware-accelerated CBZ comic and manga viewer written in C for Linux.

meant to startup instantly , zero-copy I/O, sub-millisecond page turns, and a (almost) flat memory footprint—even on multi-gigabyte archives.

## Features
- **Direct `mmap` ZIP64 & Zero-Copy I/O**: Parses the ZIP/ZIP64 Central Directory from `mmap` with zero-copy decoding for `STORE` entries, `zlib` decompression into reusable buffers for `DEFLATE`, and lazy `libzip` fallback for non-store(in case for some reason, someone had decided to use something other than store on an already compressed image) or encrypted archives.
- **(almost) Flat $O(1)$ Memory Footprint**: Combines `MADV_RANDOM` with targeted `MADV_WILLNEED` ahead of the reader, inward-aligned `MADV_DONTNEED` behind evicted pages, a 2-PBO upload ring, and immediate CPU pixel-buffer recycling after GPU upload—keeping RSS relatively flat (~100 MB typical) regardless of archive size(courtesy of Linux)
- **Very Fast Startup & Background VRAM Pre-Upload**: Opens the archive, restores bookmarks, and begins decoding the opening pages *in parallel with* GLFW/OpenGL initialization. Upcoming decoded pages stream into VRAM asynchronously while idle so page flips hit resident GPU textures immediately.
- **Multi-Codec Parallel Decoder**: Thread pool scaling across CPU cores (up to 8 workers) with persistent per-worker `libjpeg-turbo`, `libavif`, `libjxl`, and `zlib` handles, priority-gated visible-page decoding, and low-level direct `libpng` decoding.
- **Broad Format Support**: JPEG (`.jpg`, `.jpeg`, `.jfif`, including CMYK/YCCK), PNG, WebP, AVIF, and JPEG XL (`.jxl`), with true natural filename sorting and automatic filtering of macOS metadata (`__MACOSX/`, `._*`).
- **Screentone Anti-Moiré Shader & Native Grayscale**: OpenGL 3.3 Core Catmull-Rom bicubic shader reduces moiré artifacts on manga scans, with toggleable contrast boost and native 1-channel `GL_R8` textures for B&W grayscale pages (4× smaller in RAM & VRAM because TMBB).
- **`ComicInfo.xml` Integration**: Single-pass XML parser automatically detects reading direction (RTL/manga), front/back covers, double-page spreads, and series/issue metadata when present.
- **Event-Driven**: Consumes 0% CPU/GPU while reading, including during the static hold phase of the progress OSD(forced *cough cough*.... Electron)
- **Auto-Resume, Persistent Settings & Drag-and-Drop**:  saves per-comic reading state and global preferences, and supports dropping `.cbz` files directly onto the window.

## Usage
```bash
cbzview /path/to/comic.cbz
```

## Controls
| Input | Action |
| :--- | :--- |
| `Right` / `L` / `Space` / `Page Down` | Step Right (Next in LTR / Previous in RTL) |
| `Left` / `H` / `Backspace` / `Page Up` | Step Left (Previous in LTR / Next in RTL) |
| `Home` / `End` | Jump to First / Last Page |
| `D` | Cycle Layout (`Single` → `Dual Spread` → `Webtoon`) |
| `M` | Toggle Reading Direction (`LTR` ↔ `RTL`) |
| `W` / `2` | Toggle Fit Mode (`Fit-Height` ↔ `Fit-Width`) |
| `S` | Toggle Dual-Spread Offset (shift cover pairing) |
| `C` | Toggle Contrast Boost |
| `R` | Reset Zoom & Pan |
| `F` / `F11` | Toggle Fullscreen |
| `Mouse Wheel` | Cursor-Centered Zoom (Single/Dual) or Scroll (Webtoon) |
| `Left-Click + Drag` | Pan |
| `Drag & Drop` | Open another `.cbz` archive |
| `Q` / `Esc` | Quit |

## Configuration & State
- **Config**: `$XDG_CONFIG_HOME/cbzview/config` (defaults to `~/.config/cbzview/config`, auto-created on first run). Supports `auto_resume`, `remember_settings`, `default_layout`, `default_direction`, `default_fit`, `contrast_boost`, `start_fullscreen`, `window_width`, `window_height`, `webtoon_scroll_speed`, `zoom_step`, and `spread_aspect_threshold`.
- **Bookmarks**: `$XDG_STATE_HOME/cbzview/bookmarks` (defaults to `~/.local/state/cbzview/bookmarks`). Stores per-file page, layout, reading direction, fit mode, and spread offset (up to 2,048 LRU entries).

## Dependencies
- `glfw` (3.x)
- `zlib`
- `libzip`
- `libjpeg-turbo`
- `libwebp`
- `libpng`
- `libavif`
- `libjxl`
- OpenGL 3.3+ (`mesa` or vendor driver)
- Build tools: `gcc` (or C11 compiler), `make`, `pkg-config`

## Building, Testing & Installing
```bash
# Standard LTO release build (portable)
make

# Native CPU-tuned build (-march=native -mtune=native)
make NATIVE=1

# Run unit test suite (ASan + UBSan + LSan + -Werror)
make test

# Install / uninstall
sudo make install
sudo make uninstall
```

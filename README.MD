# DOS media library (DML)

A collection of independent modules for interactive graphics and audio programming in 16-bit real DOS mode (286+, DOS 3.30+), written in Turbo C.

## how to build

1. Clone the repository and place files in `C:\DEV`.
2. Unzip `TC\TC.ZIP` and `TASM\TASM.ZIP`. Turbo C 3.0 and Turbo Assembler 2.01 compilers included for convenience. The only required use of Turbo Assembler is for the Voxel Space terrain renderer, due to Turbo C performance constraints.
3. Build individual projects located in directory `PRJ\` via Turbo C IDE, or build all at once by running:
```
BUILD.BAT
```
Each compiled project produces an executable corresponding to one of the test/demo C files in directory `TST\`. Those executables have already been built and placed in the root directory for quick exploration of the available features.

## design philosophy

This codebase occupies the space between a generic library and a game engine. Code is structured as an easy-to-read document for anyone with basic C experience. Rich annotations, simple types, explicit data movement, straightforward logic, and shallow call stacks.
- **library characteristics**: Independent modules with no shared resources, data, or cross-boundary dependencies.
- **engine characteristics**: High-level constructs with minimal API surface area. User-space code resembles what is typically found in a game engine.
- **performance focus**: Modules are highly optimized for performance on target hardware without overfitting towards specific use cases and without sacrificing code readability.

## key trade-offs

- **Modular design** may limit the ability to fully optimize logic, cache coherency, and memory fragmentation, etc., in some cases. Such deeper optimizations are intentionally left to the user to apply on a case-by‑case basis.
- **No offline content cooking** - the project is intentionally not structured as a game engine with a content pipeline that depends on upstream asset cooking. For usability, format validation, repacking, and compression happen at load time (e.g., `spr_create_from_image` converts images to hardware-optimized sprite formats). These conversion code paths are explicit and isolated - they can be easily bypassed or eliminated once assets are pre-processed, reducing startup/load time.
- **No extensive error checking** on hot paths - data validity assumed for performance-critical code.
- **Memory safety is user's responsibility** via standard C resource management patterns.

## testing

The included tests in directory `TST\` do not provide full coverage, but they are structured as interactive demonstrations that showcase most of the features and rely on user input plus visual/audio inspection.

## components

Inspect headers for further details.

### common utilities (directory `CMN\`)

| module | description |
|--------|-------------|
| **CMN** | Shared error handling and utility definitions. |

### graphics modules (directory `GFX\`)

| module | description |
|--------|-------------|
| **GFX** | Common utilities/types/constants. |
| **CGA** | CGA mode 4 (320×200, 4 colors). Interleaved memory layout. Two 4-color palette options. Double buffered in RAM. |
| **EGA** | EGA mode 0x0D (320×200, 16 colors). Planar memory model. RAM or VRAM back buffer. Virtual framebuffer for hardware scrolling. |
| **VGA** | VGA modes 13H/X/Y (320×200/240, 256 colors). RAM or VRAM back buffer. Virtual framebuffer for hardware scrolling. |
| **BMP** | BMP file loading (4-bit and 8-bit paletted). Automatic cropping. |
| **GIF** | GIF87a/GIF89a loading with streaming LZW decompression. Interlaced support. Automatic cropping. |
| **IMG_CMN** | Image container management and lifecycle. Format-agnostic loading interface. Pixel manipulation and transformations. Prioritizes ease of editing over raw performance. |
| **IMG_GFX** | Image-to-graphics bridge. Hardware palette setup from image data. Dithering, quantization, perceptual color matching. |
| **TXT** | Text rendering in graphics modes with built-in 6×8 bitmap font. Transparent or solid background. Clipping support. |
| **SPR** | Sprite system for all graphics modes. Transparent sprites with span compression. Opaque sprites for fast blitting. Hardware clipping. |
| **VXL** | Voxel Space terrain renderer (Comanche-style). Height and color maps in XMS. Configurable LODs and viewport resoliution. C-side setup and sky rendering. Assembly terrain render kernel (386+ class hardware required). |

### memory managers (directory `MEM\`)

| module | description |
|--------|-------------|
| **VRAM** | Video RAM management utilities. |
| **XMS** | Extended memory specification (XMS 2.0/3.0) function set. Access memory above 1MB via HIMEM.SYS. Block allocation, copy operations, lock/unlock. |

### physics/simulation solvers (directory `SIM\`)

| module | description |
|--------|-------------|
| **CFD** | 2D Navier-Stokes incompressible fluid dynamics solver. |
| **PBD** | Position based dynamics. Rigid bodies, collision detection/response and event callbacks. |

### sound modules (directory `SND\`)

| module | description |
|--------|-------------|
| **SBR** | Sound Blaster core library. Auto-detection from BLASTER environment. Supports SB 1.x, 2.0, Pro, 16, AWE32. DSP control and mixer access. |
| **SFX** | Digital audio base layer. DMA management, IRQ handling, capability validation. |
| **SFX_SPK** | Continuous playback through the PC speaker using 1‑bit audio (bit‑banging method), via double‑buffered, interrupt‑driven streaming of arbitrary‑size WAV files or memory buffers. |
| **SFX_SGL** | Continuous glitch-free audio playback using Sound Blaster compatible hardware, via single-buffered, interrupt-driven streaming in single-cycle DMA mode. Streaming from arbitrary-size WAV files or memory buffers. |
| **SFX_DBL** | Continuous glitch-free audio playback using Sound Blaster compatible hardware, via double-buffered, interrupt-driven streaming in auto-init DMA mode. Streaming from arbitrary-size WAV files or memory buffers. |
| **SFX_MXR** | Real-time multi-voice software mixing (up to 8 voices). Stereo volume per voice. Dynamic voice management. Sample rate conversion. Leverages SFX_SPK/SFX_SGL/SFX_DBL. |
| **WAV** | WAV sample loading. PCM is returned unchanged; G.711 A-law and Mu-law are decoded on demand to signed 16-bit PCM. Streaming and batch loading modes. |
| **MOD_PLR** | Amiga music module format (MOD) real-time player. |
| **FM** | OPL2/OPL3 FM synthesis control. Note/instrument/volume management. SBI and IBK file support. |
| **CMF_PLR** | Creative music format (CMF) real-time player. |
| **SPK** | PC speaker direct hardware control via Intel 8253 PIT. Tone generation and musical sequences. |

---

## resources (source content)

Various files in directory `RES\` used by the test/demo programs:
- BMP/GIF images for graphics tests
- WAV files (various sample rates, bit depths, mono/stereo)
- CMF music files
- SBI/IBK FM instrument banks

---

## usage example

```c
#include "vga.h"
#include "img_cmn.h"
#include "img_gfx.h"
#include "spr.h"

img_t *image;
spr_t *sprite;

// initialize VGA mode 13H with RAM back buffer
vga_initialize(VGA_13H, GFX_RAM_BACK_BUFFER);
// initialize sprite system
spr_initialize(VGA_13H);

// load image and create sprite
image = img_load_from_file("SPRITE.BMP", 0, 0, 0, 0);
img_set_palette(image, VGA_13H);
sprite = spr_create_from_image(image, 0);
img_free(image);

// main (game, etc.) loop
while (1) {
    spr_draw(sprite, x, y, SPR_FLAG_CLIP);
    vga_flip_buffers();
}

spr_free(sprite);

// deinitialize
spr_deinitialize();
vga_deinitialize();
```

---

## additional QuickBASIC audio playback examples (directory `QB/`)

Unzip `QB\QB.ZIP` (QuickBASIC 4.5 included for convenience), then run:
```
CD QB
QB.EXE SFX_DBL.BAS
```

| script | description |
|--------|-------------|
| **SFX_DBL.BAS** | Continuous glitch-free playback of arbitrary-size WAV files using Sound Blaster 16 or compatible hardware via double-buffered, interrupt-driven streaming in auto-init DMA mode. Only 16-bit stereo WAV files are supported at this time for code simplicity. |
| **SFX_SPK.BAS** | Continuous playback of arbitrary size WAV files using PC Speaker 1-bit audio (bit-banging method) via double-buffered, interrupt-driven streaming. 8-bit and 16-bit, mono and stereo, WAV files are supported. |

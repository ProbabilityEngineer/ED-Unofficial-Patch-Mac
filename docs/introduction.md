# Introduction: how ED Unofficial Patch for Mac works

Read this first if you are new to the code, human or agent. It says how a
frame gets from Elite to the screen, where each part lives, which names are
left over from the VR project, and what this port and its DXMT fork expect of
each other. The working rules are in [AGENTS.md](../AGENTS.md); the settings
are documented in [edup.ini](../edup.ini).

## The chain

```
Elite Dangerous: Odyssey (a Windows D3D11 game, run by CrossOver Preview)
  -> d3d11.dll in the game folder        ED-UP: this repository, a proxy
  -> d3d11.dll / dxgi.dll in lib/dxmt     DXMT: D3D11 on Metal (our fork, elite-mac)
  -> winemetal (DXMT's Unix side)         calls into Metal and AppKit
  -> CAMetalLayer in CrossOver's window   CrossOver supplies only the window (NSView)
  -> macOS compositor and display         EDR: 100 nits is 1.0
```

ED-UP never talks to Metal. It hooks the D3D11 and DXGI calls the game makes,
adds its own passes between them, and passes everything on to DXMT. The few
things it needs from DXMT beyond D3D11 go through DXMT's private interfaces
(the contract, below).

## Names left over from VR

The code began as upstream's VR mod (EDVR, now ED Unofficial Patch). This port
removed the VR runtime, but kept many names:

- **`edvr`** is the C++ namespace, and the `edvr_` prefix appears in file and
  log names.
- **Flat** means the game on a monitor, which is all this port runs. `flat_*`
  files are the live path. Most `vr_*`, `eye_*`, `native_*` and `openxr*`
  code is VR-only and inert here; some is still linked because flat shares it.
- **`vscreen.cpp`** was the VR virtual screen, but it holds **the context
  hooks**: every draw, bind, clear and copy the game issues passes through it.
- **The door** or **the boundary** is Present, the end of a frame.
- **A pair** is a vertex and pixel shader pair, named by their hashes
  (`vs_C7FA0C0F…/ps_…`). Many fixes recognise the game's draws by pair.
- **A flight** is a test session in the game. **Flown** means tested in a flight;
  **built, not flown** means compiled only.

## A frame, with files

**Loading.** `src/d3d11/d3d11_proxy.cpp` forwards every d3d11 export to the
real DLL (DXMT, or another proxy such as EDHM's) and wraps the two
device-creation calls. `src/d3d11/device_hook.cpp`, `hookDevice`, replaces
vtable entries on the device, the swapchain and the context
(`src/common/vtable_hook.*`). A few engine functions are hooked by code
patches (`src/common/code_hook.cpp`; address space near the game image is
scarce under Wine).

**Settings.** `src/common/config.*` reads `edup-flat.ini` in the game folder
(the user's live file; the legacy names are in `src/common/ini_name.h`).
Defaults are compiled in; `edup.ini` documents every key. The F8 menu is
`src/d3d11/menu.cpp`; F7, which turns AA off and on for comparison, is
`src/d3d11/aa_compare.cpp`. The game's state comes from Status.json and the
journal (`src/d3d11/journal_watch.cpp`): on foot, in a ship, which tool is in hand.
The AA mode in force is `Config::activeTemporalMode()`: `fix.temporal_aa`, or
`fix.temporal_aa_on_foot` on foot with a weapon or tool.

**During the frame**, each draw goes through `FlatRuntimeDrawScope`
(`src/d3d11/flat_runtime.h`, driven from `vscreen.cpp`), which decides what
ED-UP does around it:

- **Motion vectors** for temporal AA and upscalers:
  - the camera's motion from the game's own matrices (`flat_camera_*`);
  - per-object motion: for the game's moving objects, substituted pixel
    shaders write motion into an extra target, MRT 6
    (`engine_velocity.cpp`, `per-object-motion.md`);
  - held weapons and characters: their animated vertices are captured by
    stream output and compared with the previous frame
    (`flat_foreground_motion.h`, `animated_vertex_history.h`).
- **The resolve**: anti-aliasing and upscaling. The HDR route
  (`flat_hdr_route.h`) finds the first full-screen pass that reads the scene's
  HDR target after its last write. There, `flat_mono_resolve.cpp` runs the
  chosen engine: TAA, FSR 3.1 (`fsr3_engine.cpp`) or MetalFX
  (`metal_fx_engine.cpp`, through DXMT). It writes the result back, so the
  game's bloom, depth of field and tone mapping act on an anti-aliased image.
  The older copy route resolves at the game's output copy instead. When
  neither can run, the runtime **refuses** the frame and says why in the log
  (`flat_mono_refusal.h`). After long enough refusing, it **stands down**
  (`flat_standdown.h`).
- **The interface**: cockpit HUD draws go into a layer of their own, are
  anti-aliased apart from the scene and composited after it
  (`flat_ui_layer.cpp`).
- **HDR output** (`hdr_output.cpp`, `hdr_output_rules.h`,
  `edvr-unified-hdr-2026-11-01.md`):
  - the swapchain is widened to RGBA16F;
  - the game's tone and output draws are swapped for shaders that write PQ
    BT.2020;
  - the colour space is set to HDR10.

**Present** (`device_hook.cpp`, `hookedPresent`):

1. `hdrOutputBeforePresent` sends DXMT the HDR metadata and reference white.
2. `flatRuntimeBeforePresent` finishes the frame's flat work.
3. The real Present.
4. `presentFrameBoundary` runs the per-frame bookkeeping (timing, logs, the
   menu), each part under a time budget (`boundary_tick.h`).

**Shaders.** ED-UP's own HLSL is embedded in headers (`*_shader*.h`,
`fixed_shader_source.h`) and compiled ahead of time by
`tools/temporal_shader_build`. Its self-test checks how many variants each
group has, so adding a shader means updating those counts.

## The DXMT contract

ED-UP runs on stock DXMT and on our fork, `ProbabilityEngineer/dxmt`, branch
`elite-mac` (`~/git/forks/dxmt`). The fork fixes things that ED-UP otherwise
works around, and **reports** each fix so ED-UP can turn its workaround off.

How ED-UP asks: `QueryInterface` on the immediate context for DXMT's
`IMTLD3D11ContextExt1`, then `CheckFeatureSupport` with a private feature
number. Stock DXMT answers `E_INVALIDARG` to an unknown number, which ED-UP
reads as "not fixed". One file on each side holds the contract:

- **ED-UP:** `src/d3d11/metal_fx_engine.h`;
- **DXMT:** `src/d3d11/d3d11_interfaces.hpp`.

Change both together. The private numbers sit in `0x4544xxxx` ("ED").

| What | How it is asked or passed | Fork | Stock DXMT: what ED-UP does instead |
|---|---|---|---|
| MetalFX temporal scaling | `ContextExt1::TemporalUpscale`; feature `0` | upstream DXMT | the same (MetalFX is upstream's) |
| Partial colour write masks in pixel shaders that discard (Apple's driver loses the discard) | feature `0x45440001` | `1cdd135f` (the shader converter) | the **discard workaround**: keyed draws whose shader discards keep the game's shader and lose per-object motion (`engine_velocity.cpp`) |
| Idle MetalFX scalers freed | the same feature (no feature of its own) | `d9f75187` | MetalFX above Supersampling 1.0 runs as FSR, and at most 3 output sizes get a MetalFX scaler (`flat_runtime.cpp`, `flat_mono_resolve.cpp`) |
| HDR10 metadata reaches the present shader's EETF; black stays black; a reference white keeps the EETF's knee at or above scene white | feature `0x45440002`; swapchain private data `{464f2dfc-…}` (a float, nits) | `b46bb3ee`, `a85067f4`, `8735c26b`, `ec26d385` | stock drops the metadata; ED-UP fits highlights to the display's peak itself (`hdr_output.cpp`) |
| Stream output of an indexed draw writes one entry per index, in order | feature `0x45440003` | `da1b046d`, `dae0cb0d` | stock writes each vertex at its index value; ED-UP captures into a table and reorders it with a compute shader (`animated_vertex_history.h`, `kStockStreamOutputReorderCs`) |
| VRR (display sync follows the game's VSync), present timing log | nothing to ask; `dxmt.conf`, `DXMT_PRESENT_LOG` | `dd882139`, `5bf32e9b` | none needed |

The log records each answer. For example, `engine motion: discard workaround
off` means DXMT reported the write-mask fix. `tools/check_metal_fx_backend.py` checks ED-UP's copy of the contract
against a DXMT checkout: every feature number, private-data GUID and struct,
and the interface IDs. It finds the checkout through `--dxmt DIR`,
`EDUP_DXMT_DIR`, `../dxmt` or `../../forks/dxmt`, and needs the checkout to be
on `elite-mac` or a branch from it.

**The HDR path.**

- **ED-UP:**
  - writes PQ (absolute nits) in BT.2020 to an RGBA16F swapchain;
  - calls `SetColorSpace1(G2084_P2020)`;
  - sends HDR10 metadata: the content peak, and the display's peak with
    HDR highlights set to Auto;
  - sends a private reference white (scene white).
- **DXMT's present shader** (`dxmt_command.metal`, `fs_present_quad`):
  1. decodes PQ to nits;
  2. applies BT.2408's EETF to the metadata's peak, with the knee at or above
     the reference white;
  3. scales by macOS's EDR headroom;
  4. encodes back to PQ.
- **The window layer:** DXMT sets the CAMetalLayer's colour space to
  `ITUR_2100_PQ` and `wantsExtendedDynamicRangeContent`.

## Where things are written down

- **Current behaviour:**
  - `docs/fixes.md`, every feature and its setting;
  - `edup.ini`, every setting;
  - `docs/settings-menu.md`, the F8 menu;
  - `docs/troubleshooting.md`;
  - this file.
- **Design notes and investigations:** the other files in `docs/`, most of
  them dated. Each opens with a **Status** block, which is the current word on
  it; the journal below it is history. Much of it is from upstream's VR days
  and names VR paths this port does not run. Source comments name the note
  each piece of code belongs to.
- **History:** `git log`. The `feature/<name>` tags mark where each feature
  became complete.

## Reading a log

Logs are in the game folder, `edup_logs/edvr_gfx_*.log`. The first line names
the build (`git describe`): check it before attributing anything to a build.
`tools/edup_log.py` finds and filters them (`--list`, `--grep`, `--health`,
`--switches`, `--since`/`--until`). For any feature, tell apart four outcomes:

- **never ran:** no line for it;
- **refused:** it ran and declined, and the line gives the reason;
- **accepted:** it ran and reported treating frames;
- **correct output:** only a flight shows this.

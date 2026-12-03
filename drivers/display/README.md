# display

- **Hardware:** SDM660 MDSS/MDP5 (`0x0c901000`, `CTL0` `0x0c902000`) + DSI0 panel (`1080×2340`, 32-bit `BGRA8888`, stride 4320 bytes), handing off from ABL's continuous-splash framebuffer at `0x9d400000`.
- **Code:** `SweetFramebuffer.cpp` (`AppleCLCD` / `IOMobileFramebuffer`) and `SweetSurface.cpp` (`IOSurfaceRoot`), paired with `LavenderGPU.cpp` (Adreno 512 / Freedreno `FD512` via `sweetgl.dylib`).
- **Key lavender display patches:**
  - `0234`–`0235`: real `1080×2340` panel geometry and vsync pacing (`sweetfb_hz=60`).
  - `0719`–`0724`: Adreno GPU idle sync and CPU dcache invalidation on swap.
  - `0725`: `w30r` (`0x77333072`) surface layout support in `SweetSurface`.
  - `0727`: SDM660 MDP5 SSPP pipe probe + hardware double-buffered scanout via `CTL0` `CTL_FLUSH`.
  - `0728`: GPU idle + dcache flush in `directPresent()`, `fSurface` back-buffer copy fix, and 192 MiB early contiguous GPU pool.
  - `0729`: `waitCtlFlush()` before writing `backBuffer()`, front-buffer seeding on partial-rect / overlay swaps, and scatter-gather physical segment dcache invalidation for non-contiguous GPU surfaces.
- **Boot-args:** `sweetfb_hz=60` (default), `sweetfb_mdp=0` (optional fallback to single-buffer copy path), `sweetfb_noconsole=1` (hide kernel console text over GUI).

Mirrors: `SweetFramebuffer.cpp` and `SweetSurface.cpp` (synced with the patched XNU tree).

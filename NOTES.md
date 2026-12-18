# Denpa Men native port: status

Goal: one Windows program running The Denpa Men 1, 2 and 3 natively (no emulator).
Player supplies their own CXIs. Never commit ROM data, extracted assets or generated code
(`extracted/` is gitignored).

## Findings (2026-12-13)

| | Game 1 | Game 2 | Game 3 |
|---|---|---|---|
| Product code | CTR-N-JD8E | CTR-N-JD2E | CTR-N-JDRE |
| Process name | honolulu | kahara | oahuus |
| Decrypted | yes | yes | yes |
| ExeFS .code | LZ-compressed, unpacked OK to 0x1FE000 | 0x4B2000 | 0x497000 |
| RomFS | IVFC, 41 MB-ish | ~170 MB | ~213 MB |

Tools: `tools/ncch.py` (inspect and extract), `tools/blz.py` (.code decompression).

## Approach (same as the Sonic 3D port)

1. Translator: ARM11 code to C++ (static recompilation).
2. Runtime: HLE of 3DS SVCs and services (fs, gsp, hid, ndsp, apt), window, input.
3. PICA200 GPU renderer: replay GPU command lists on a native renderer. The biggest new piece.
4. Launcher that picks game 1/2/3.

## Next
- Verify the unpacked .code (disassemble and check the entry point).
- Parse RomFS and list the files.
- Build the ARM disassembler/lifter. Work out which SDK services each game imports.

## Game 1 findings (honolulu)
- .code verified: valid ARM at 0x00100000, entry is a run of `bl` (init, then main loop).
- Real SVCs used: 0x01,03,08,09,0a,0c,13,14,17-1f,20-23,25,27,28,2d,32(SendSyncRequest, 124 sites),35,37,3c. 137 IPC (TLS) sites.
- Services: srv:pm string seen; sound via `rom:/sound/sound.bcsar` (CSAR) plus CSTM streams. Need to confirm service list by walking IPC command headers.
- RomFS: 58 files, 42.7 MB (`tools/romfs.py`). 45 are hash-named files starting `05 00 00 00` (custom container, probably holds the game's models/textures/data), 7 DVLB shaders (PICA200 shader binaries), 2 CGFX, 2 CSTM, 1 CSAR.
- Tools: `tools/survey.py <n>` (needs `pip install capstone`).

## Next
1. Decode the `05 00 00 00` container (look at the header; try LZ/other compression).
2. Build the ARM lifter (ARM11 + VFP) and the SVC/IPC HLE layer.

## Game 1 asset containers (decoded)
- Hash-named RomFS files: 0x28+ byte header (u32 ver=5, id, count, ...; entry table to 0x7C in bigger files), then parts that are zip (deflate, one `*.arc`) or LZ10 (`10 sz24`, flag byte) wrapped.
- `tools/unpack1.py` handles zip and simple cases; `tools/scan1.py` brute-force scans for LZ10 blocks (heuristic, offsets not parsed yet).
- Scan result: 999 CGFX (models/textures/animations), 14 darc (Nintendo archives), 2 GMSG (text), plus 2 zip-wrapped darc. Output in `extracted/1/scan`, `extracted/1/unpacked` (gitignored).
- TODO: parse the entry table properly so parts keep names instead of offsets; many containers returned 0 blocks (maybe plain/other compression like LZ11 or inner offsets).

## Translator (stage 1) status
- `translator/lift.py <game#> build/genN`: ARM-mode + VFP lifter. One C++ function per 1024 instructions (`chunk_NNN.cpp`), a label per instruction, in-chunk branches are `goto`, others set `c.pc` and return to the dispatcher. No host recursion (calls/returns are just pc changes), so green threads are easy.
- `runtime/rt.h`: CPU struct, memory macros (`M` = base of an emulated 4 GB space), flag/shift/VFP helpers. Runtime must provide: `svc`, `unimpl`, `bad_pc`, `cp15_read`, `M`, dispatcher loop (`CHUNKS[(pc-TEXT_BASE)/CHUNK_BYTES]`; pc bit0 set = Thumb, not supported yet).
- Game 1: 474,774 words, 1,826 unhandled (almost all literal-pool data decoded as code, e.g. cdp/stc/mrc on garbage). Real gaps: a few neon `vmov.32`, `mrs`. All 464 chunks compile cleanly with MSVC /O1 (about 5 min with /MP).
- Next: runtime (loader for code/ro/data/bss + stack, dispatcher, SVC + IPC services: srv, fs, gsp, hid, apt, ndsp), then PICA200 renderer.

## Runtime input checks
- `runtime/main.cpp` now validates NCCH/CXI or NCSD/3DS magic, the IVFC RomFS section bounds and magic, and the extracted exheader/code pair before starting emulation. This makes unsupported CIA inputs fail early with a readable error.
- Input loading now checks file size and short reads, and exheader fields are decoded explicitly as little-endian values.
- Game 1 runtime target compiles successfully with MSVC. The renderer and full game boot are still unimplemented; a successful build does not mean the game is playable yet.

## Game 4 (The Denpa Men RPG FREE!)
- `tools/ncch.py` now handles NCSD cartridge images as well as standalone NCCH/CXI files. It selects a requested partition (or the first valid NCCH) and extracts its exheader and ExeFS. Game 4 was identified as product code `CTR-N-JF7J` in partition 0 of the user-provided local `.3ds` image.
- The runtime accepts either a standalone CXI or a `.3ds` image and locates the first valid NCCH partition for RomFS reads. Extracted files stay under ignored `extracted/4/`; the image itself is not copied into the project.
- `extracted/4/code.bin` was produced by BLZ-decompressing the game's `.code`. Static survey shows text at `0x00100000`, 857,411 ARM words, and 353 TLS IPC sites. The lifter now completes for Game 4 and generated 838 chunks; 6,737 instructions remain unsupported, including several ARM media/DSP families, so compile and runtime behavior still need work.
- Online strings found in Game 4 include `https://la1.denpamen.com/gameserver`, `https://la1.denpamen.com/ctr_ec/`, and `https://la1.denpamen.com/ctr_state/gs`. These are protocol leads, not a complete server specification. Capture or analyze request construction, authentication, and response formats before implementing a replacement service.
- Next: finish Game 4 instruction coverage, build and boot it with the local image, trace its HTTP flows, then scope a shared launcher and server compatibility layer across all four titles. The current prototype still has no PICA200 renderer and does not yet provide a playable four-game launcher.

## Audit 2026-12-17 (after the GPT session; state verified by running build\denpa4.exe)
- The earlier "no renderer / not bootable" notes are out of date. `runtime/main.cpp` (about 1,480 lines) now has: Thumb interpreter, a software PICA vertex/draw path, GSP command-queue handling, DSP audio mixer, a Win32 window with input, title BGM decode, and more services (APT, fs, hid, cfg, ndm, cecd, ...).
- Game 4 boots: the main thread passes service init and filesystem reads, 13 threads run, 1000+ vblanks, 5,000 GPU command lists, audio frames mixed. Frames captured so far (build\*.bmp) are still black or a flat dark fill: only 11 draw triggers in 17 s, so nothing visible is drawn yet.
- Game 1 `build\denpa1.exe` is from the first session (before Thumb/GPU work) and has not been rebuilt or re-run.
- Games 2 and 3 have not been lifted.
- The input for game 4 is the decrypted `.3ds` image. The `.cia` is a copy at `roms\` (gitignored); CIAs are not supported by the runtime (probably encrypted), the `.3ds` is the working input.
- `build\` holds many debug logs/bmps and old exes (denpa4-fast.exe is 90 MB); safe to prune.

## Game 4 black screen: progress (2026-12-17)
- Cause 1 (fixed): the game opens save data (fs archive 4, `/savedata.bin`); the old fs stub returned success with an invalid handle, so the game threw a fatal error via `err:f`. `runtime/main.cpp` now has a host-backed archive layer (`saves/<game>/a<archiveId>/`, gitignored): OpenArchive, OpenFile (not found = 0xC8804470 so the game creates its save), CreateFile, Read/Write/GetSize/Close, DeleteFile, CreateDirectory.
- Cause 2 (fixed): lifter mis-parsed `vmov sN, r9` because Capstone prints r9/r10 as `sb`/`sl`. Fixed in `translator/lift.py` (`reg()` now matches `[sd]\d+` only).
- Result: draw triggers went from 11 to 2,500+ in 20 s and the game runs past boot, but the top screen is still black.
- Cause 3 (open): the PICA200 path in `main.cpp` is a stub (`pica_draw_software`): only 8 shader opcodes, 128-step limit, no flow control, no texture units, no TEV/blend/depth/stencil, plus a hack that guesses a "rotated screen quad". Needs a real PICA200 implementation (full shader VM, texture formats incl. ETC1, TEV combiners, blending, depth/stencil, display transfer).

## OpenGL renderer (2026-12-17)
- New `runtime/pica_gl.cpp` (+ `pica_gl.h`, `glext_min.h`): hidden WGL 3.3 core context; CPU PICA vertex-shader interpreter (all common opcodes, CALL/IF/LOOP/JMP, MAD, address regs, CMP); proper attribute buffers (interleaved, aligned), float24 uniforms (decoding fixed in main.cpp: words arrive w,z,y,x), primitive list/strip/fan, indexed and array draws; fragment uber-shader with 3 texture units and 6 TEV stages (+ combiner buffer), alpha test; GL blend/depth/scissor/viewport/colour mask; textures RGBA8/RGB8/5551/565/4444/LA8/HILO8/L8/A8/LA4/L4/A4/ETC1/ETC1A4 with a content-hash cache; render targets are FBOs written back to guest memory (tiled RGBA8) on display transfer, DMA and texture copy, memory fills clear them. Falls back to the old software path with `DENPA_SOFTWARE=1`.
- Debug env vars: `DENPA_GL_TRACE=1` (dump the 150th draw), `DENPA_GL_DEBUG=1|2|3` (force red / texture / vertex colour), `DENPA_DUMP_FRAME=<bmp>` with `DENPA_DUMP_VBLANK=<n>`.
- LCD buffers start at the bottom-left; `display_update` now flips rows (text was upside down before).
- First real image: bottom screen shows a Japanese message dialog (build\first-image.png). Emulation runs about 2.5x slower than real time (hurts later testing).
- Known gaps: top screen still black; message box text is cut (only the last line shows) and the panel looks wider than the screen; no lighting, fog, stencil, geometry shaders, LITP, cube/shadow/proc textures; colour buffer formats other than RGBA8; face culling off.

## Game 4: boot to title screen (2026-12-17, later)
Game 4 now boots through its first-run dialogs to the title screen ("Start game" / "Settings"), all rendered correctly on the bottom screen.
Fixes on the way:
- Renderer: textures and colour buffers store the top row first (PICA t=1 / window top). Textures are now flipped on upload and render targets on read/write-back (text was sampled from the wrong half before).
- Renderer: top and bottom screens render to the same address (1f08ca00, 480x400 vs 240x320). Memory fills now only clear targets that fit the filled range, and a flush writes back only the most recently drawn target at that address.
- Display: GSP FrameBufferInfo was misread (active_fb chose between left/right eye, so the bottom screen got address 0). FCRAM physical addresses (0x2xxxxxxx) are now mapped to the linear heap.
- GX TextureCopy honours input/output line width and gap (used to capture the top screen into a 512-wide texture for fades).
- fs: SD card checks (0x817/0x818), RenameFile/Directory, DeleteDirectory(Recursively) (only inside saves/), OpenLinkFile for RomFS and host files, the game's own ExeFS through archive 3 ("icon"). OpenArchive returned the 64-bit handle in the wrong words; every archive used to fall back to the save root.
- cfg: region, language and country come from the product code (CTR-N-JF7J -> Japan/Japanese); block 0xD0000 reports the newest EULA as accepted (otherwise the game refuses SpotPass/StreetPass and launches the EULA applet); GetRegionCanadaUSA / GetSystemModel / GenHashConsoleUnique.
- APT: real IsRegistered (9); parameter queue for Receive/GlanceParameter; StartLibraryApplet (HLE: the applet closes at once, WakeupByExit, buffer echoed back).
- Thumb: high-register ADD/CMP/MOV with PC read the address word-aligned (must be address+4 unaligned; broke a putc callback pointer). ADD/MOV to PC stay in Thumb.
- Lifter: ARMv5TE halfword multiplies (SMLAxy, SMLAWy, SMULWy, SMLALxy, SMULxy), QADD/QSUB/QDADD/QDSUB, ARMv6 parallel add/sub (+GE, SEL), SSAT16/USAT16, (S|U)XT(A)B16, SMLAD/SMLSD/SMUAD/SMUSD/SMLALD/SMLSLD, SMMUL/SMMLA/SMMLS, USAD8/USADA8. Unhandled words fell from 6318 to 5285 (the rest look like data).
- gx_range accepts ranges that span several VirtualQuery regions.
New debug switches: DENPA_INPUT="700:A,900:DOWN" (scripted buttons, 8 vblanks each), DENPA_DUMP_VBLANK=a,b,c (several dumps), DENPA_TRACE_FRAME=n or a-b (every draw, with UVs; rejected draws too), DENPA_DUMP_TEX=<prefix> (textures used in traced frames as BMP), DENPA_WATCH=<hex> (GX commands writing an address), DENPA_WATCH_CPU=<hex> (guard page, reports the guest thread that touches it).
Open problems:
- Title top screen is only the teal backdrop: the game issues no top-screen draws apart from the fade/capture quads. Cause unknown (logic, missing asset, or an unsupported path such as geometry shaders in romfs/shaders/gs or procedural textures in romfs/proctex_files).
- "Start game" opens cam:u and y2r:u (catching Denpa Men with the camera). Both are stubs, so the game waits forever: needs camera HLE (fake or webcam frames) + Y2R conversion.
- ControlMemory MAP (op 4) copies memory instead of aliasing it; writes through one address are not seen at the other.
- Emulation is slower than real time while drawing (CPU vertex shading + per-transfer readback).

## Game 4 title top screen (2026-12-17, later) — parked to work on game 1
- Fixed: PICA command-buffer jumps (writes to 0x23C/0x23D continue parsing in the buffer set by 0x238-0x23B). Most 3D draws lived in jumped-to buffers.
- Fixed: cfg block 0x50005 (stereo display settings) returned zeros. The stereo camera (code 0x3558e0) divides by them -> NaN projection matrix -> all 3D vertices NaN. Now filled with retail values; also user name (0xA0000) and sound mode (0x70001).
- Added: fixed vertex attributes (regs 0x232-0x235, R[0x202] bits 16-27).
- Now visible: blue grid backdrop and clouds. Still missing: logo, Denpa Men, cloud lighting, "Ver." text.
- Open lead: those draws collapse to one point because their world matrix (uniforms c25-c27) has a correct translation but a 3x3 part scaled by ~9.6e-19 (~2^-60). Computed on the CPU (animation/scale). Next step was DENPA_FIND_FLOAT=lo,hi (scans guest memory at the traced frame) to find the source.
- Debug added: DENPA_PROBE=addr,... at lift time (`build.ps1 -Regen`) dumps r0-r14, s0-s31 and [r4] before those instructions; DENPA_VS_TRACE_DRAW=n traces the vertex shader, layout and indices of the n-th draw of a traced frame.
- Catching (all games): needs camera HLE (cam:u + y2r) and simulated Wi-Fi access points ("radio waves"); do this once the game is playable.

## Game 1 boots to the title screen (2026-12-17)
Rebuilt with the current runtime (`.\build.ps1 -Game 1 -Regen`). Fixes (all games share them):
- Thread handles: GetThreadId / GetThreadPriority / SetThreadPriority used the calling thread instead of the handle's thread; SetThreadPriority was ignored. DuplicateHandle(0xFFFF8000) returned the pseudo-handle itself, so "main thread" checks matched whichever thread asked. Real thread handles now (thread_of()).
  Symptom: a priority-50 worker never blocked, starved the main thread (it lowers itself to 58 while loading), only 9 draws in 36 s.
- CreateThread records the core (r4); core-1 threads get every 4th dispatch when both cores have work. Exheader of games 1/4: ideal core 0, affinity core 0 only.
- ExtSaveData (archive 6/7): one host folder per id under saves/<g>/a6/<path>; OpenArchive returns 0xC8A04478 until CreateExtSaveData (0x851); DeleteExtSaveData (0x852).
State: first-boot dialogs ("Found data from the demo version..." -> No -> delete demo data -> Yes), then title screen with 3D island, logo, NEW GAME. Not yet known why the demo-data dialog shows (no demo save exists; not the ExtSaveData check).
Problems: very slow (about 860 vblanks per 100 s wall while drawing the title: 7x slower than real time); lighting missing (island looks washed out).
Debug: report() prints per-thread SVC counts; DENPA_TRACE_WAITN=1 logs the first WaitSynchronizationN calls per thread with handle kinds.

## Textures / combiner fix (2026-12-17)
- Title surfaces were white because TEV sources 1/2 (fragment lighting primary/secondary) returned the vertex colour; with lighting on, games add the specular term (stage op ADD) -> saturated white. Now: lighting off -> 0; lighting on -> primary 1, secondary 0 (fully lit, no highlight) until fragment lighting is implemented.
- Combiner buffer now lags one stage like the hardware (stage i sees updates from stage i-2).
- Game 1 title now fully textured (logo, Denpa Men, island). Game 4 clouds shaded correctly; its logo/characters still missing (near-zero world matrix, see above).
- Next for looks: real fragment lighting (LUTs, light colours, normals from the vertex quaternion output).

## Audio (DSP source mixer) — game 1
- The game writes source configs into the region with the LOWER frame counter; the DSP model reads/writes that same
  region (configs +0x3D24, 24x192 B; statuses +0x0D00, 24x12 B; ADPCM coefs +0x4F24, 24x32 B; samples +0x0A80)
  and then sets its counter to max+1.
- Config layout: +0 dirty; +4 gain[3][4] floats; +0x34 rate multiplier; +0x38 u8 channels flag, +0x39 u8 format (2 = DSP-ADPCM);
  +0x4A buffer-queue dirty mask, +0x4C 4 x 20 B queue entries {phys, len, ps, yn1, yn2, dirty u8, loop u8, id u16};
  +0xA0 enable, +0xA2 sync, +0xA4 play position; embedded buffer: +0xAC phys, +0xB0 len,
  +0xB4 flags (bits 0-1 channels, 2-3 format), +0xB6 ps, +0xB8/+0xBA yn, +0xBC flags (bit 0 ADPCM state valid, bit 1 loop),
  +0xBE id (all u32 are half-swapped "dsp32").
- Dirty bits: 2 coefficients, 4 partial reset, 16 enable, 18 rate, 19 queue, 25-27 gains, 28 sync, 29 reset, 30 embedded buffer.
- ADPCM buffers are decoded lazily (the streamer keeps filling a buffer while it plays). Streams = two mono sources
  (L/R) fed 8192-byte blocks (14336 samples) from BGM_*.bcstm.
- Debug: DENPA_AUDIO_WAV=<file> writes everything mixed; DENPA_DSP_LOG=1 logs buffers and a smoothness ratio
  (music ~0.2-0.3, noise >1); DENPA_TRACE_READ=1 logs RomFS reads.
- Streaming music underruns because emulation is slower than real time (see speed work).

## Speed (game 1 title/new-game screen: ~10x slower than real time -> real time)
Profile with `DENPA_PROFILE=1` (wall time per area + hottest guest code) and `DENPA_SAMPLE=1` (samples the emulator
thread's RIP, resolves symbols through the PDB). Findings and fixes, biggest first:
- `gx_range()` called `VirtualQuery` (very slow on a 4 GB reservation) for every vertex attribute of every vertex and for
  every GX command: replaced by a per-4KB-page committed bitmap kept by `commit()` / decommit. ~46% of all time.
- Vertex attribute spans are validated once per draw instead of per vertex (86 us -> ~5 us per vertex).
- Textures: raw guest bytes are hashed and the uploaded GL texture reused (no decode/flip per draw).
- Uniform locations cached; display transfer uses a table-driven tiled index and a single-sample fast path;
  window messages/pad polling no longer run on every dispatch; runtime compiled /O2 with symbols; the scheduler runs a
  thread for up to 4 chunks while nothing can change (no SVC, no timer due).
- Result: 24.8 emulated s in 25 wall-clock s (1490 vblanks).
- Remaining cost: CPU vertex shading (Vm::basic) and flush/readback (glReadPixels per display transfer).

## Virtual camera, gyro, touch (game 1)
- `cam:u` is HLE'd with a generated panorama (sky, clouds, grid floor, coloured pillars every 90 degrees; `cam_render_yuyv`)
  at 30 fps while a port is capturing: SetReceiving (0x07) completes at the next camera tick, vsync event signalled each tick.
  No webcam is used (user decision). Right mouse button + drag turns the view (`cam_yaw`/`cam_pitch`).
- `y2r:u`: YUYV -> RGB24 (stored B,G,R like PICA RGB8) in the GPU's 8x8 tiled layout; event signalled at StartConversion.
- `hid:USER`: accelerometer (0x108) and gyroscope (0x158) entries are fed from the drag (gravity follows pitch, gyro =
  turn rate x 14.375 raw/dps); coefficient command 0x15 returns 14.375. Touch (0xA8) comes from the left mouse button on
  the bottom screen (window 400x480; the bottom screen is x 40..360, y 240..480) and sets KEY_TOUCH (bit 20).
- Verified headless: game 1 reaches its tutorial ("You can see me", "You have to move it around"), shows our panorama
  under the Denpa Man UI, and the direction arrows react to the camera turning.
- Headless test helpers: `DENPA_CAM_SWEEP=<vblank>` turns the camera continuously; `DENPA_TOUCH="vblank:x:y,..."`.
- Game 1 requested no Wi-Fi service (ac/nwm/uds) up to the tutorial. Next: see which service the "wave" mechanic uses.
- During the camera tutorial the bottom screen is not redrawn (all draws target the top screen): left black.

### Motion/IPC lessons (game 1)
- `reply({...})` writes the result code itself; the first value is the first DATA word. Replies of the form `reply({0, x})`
  put x in the second word (wrong) — this broke cam GetMaxLines/GetTransferBytes/IsFinishedReceiving and the gyro
  coefficient until fixed. Handle replies are `reply({0, handle}, 2)` (descriptor + handle).
- `DENPA_WATCH_HID=1` shows which HID shared-memory addresses the guest reads (page NOACCESS + single-step): the game
  reads accelerometer 0x108.. and gyroscope 0x158.., index at +0x10, entries at +0x20 (confirmed).
- With the replies fixed the tutorial's direction arrows follow the camera. Closed-loop hunting (turn toward the arrow, then
  catch) is not automated: test interactively. Debug knobs: DENPA_CAM_SWEEP, DENPA_TOUCH, DENPA_SHAKE, DENPA_GYRO_YAW/PITCH/YAWSIGN.
- Still no Wi-Fi service requested in the tutorial.

### Frame pacing + audio fixes (game 1)
- Pacing: `pace_vblank()` waits for an absolute QPC deadline after every vblank (high-resolution waitable timer, then spin),
  then paints synchronously (`UpdateWindow`). The old `GetTickCount64` (15.6 ms) throttle every 1024 dispatches made frames clump.
  Also opts out of Windows 11 power/timer throttling and uses ABOVE_NORMAL priority.
  Measure with `DENPA_FRAMESTATS=1` (stats are taken at the *present* point; `=2` lists frames >25 ms; add `DENPA_PROFILE=1`
  for a per-slow-frame time breakdown). `DENPA_HEADLESS=1 DENPA_PACE=1` paces without a window; `DENPA_MUTE=1` disables audio.
  Result: p50 16.67 ms, p95 17.05, p99 25 ms; ~1% of frames over 25 ms, nearly all in the intro (vblank 738-860).
- Speed: camera panorama is pre-rendered once (async at launch) and sampled; integer y2r fast path; display-transfer copy and GL
  write-back use per-column offset tables; vertex shading runs on a worker pool (`VsPool`, unique vertices, >= 64 per draw).
- Audio queue: 64 slots + 40 ms cushion, frames are no longer dropped under bursts.
- DSP format bug: slots reused for new sounds upload ADPCM coefficients (dirty bit 2) but never rewrite the format byte, so
  they were decoded as PCM8 = white noise (the "extremely loud capture screen"). Coefficient upload now implies ADPCM.
  Buffer format/channels are also resolved when playback starts, not when the buffer is queued.
- Diagnostics: `DENPA_DSP_LOG=1` prints per-source rms/peak/diff-abs (music ~0.2-0.4, noise ~0.8-1.0), raw buffer bytes, buffer
  end-of-play fill state. Known: the first stream buffer of a BGM is still empty when playback starts (streamer thread is late),
  so the first ~0.4 s of music is silent.

## Catching works (game 1): motion + radio waves
- Gyro calibration (hid cmd 0x16) must be {0, +6700, -6700} per axis (Citra's value); zeros broke the SDK scaling.
- HID motion rings as on hardware: accelerometer 8 entries @104 Hz, gyro 32 entries @101 Hz; header ticks change only when the index wraps.
- Axes: x right, y out of the back (camera direction), z up the screen. The game's camera uses the gyro x (pitch, sign -1) and z (yaw) *angles* and ignores y.
- The SDK's zero-drift correction learns a perfectly clean steady turn as bias and swings the view back: gyro samples get +-200 raw noise while turning (clean at rest).
- Radio waves = ac:u ScanAPs (0x1D): 52-byte entries {u32 ssid_len, ssid[32], bssid[6], pad, u16 channel, u8 strength, u8 security} in static buffer 0, count in reply word 2.
  The game drops results that arrive in under 1 s, so the reply sleeps the caller 1.5 s (ipc_delay_ns). APs are seeded by the date (DENPA_AP_SEED / DENPA_AP_COUNT override).
- Known issue: Denpa Man "Found" date shows 1/1/1900 (RTC/date source not provided yet).

## Audio: sample format and voices (game 1)
Music is sequenced: many short ADPCM instrument samples, usually a one-shot attack (embedded buffer) followed by a looped
sustain (queue entry). Format and channels come from the flags at +0xB4; the byte at +0x39 is the interpolation mode.
- A source that runs out of buffers must switch itself off (status enabled = 0, buffer update set, current id 0). Without
  that the game thinks the voice is still busy, runs out of its 24 voices in battles and drops notes and effects.
- Partial reset (dirty bit 4) must also stop the buffer that is playing, or a new sound waits for the old one to end (late notes).
- Same battle, vblanks 81294-83900: 2416 sounds started before the fix, 3432 after (looped ones 470 -> 1153).
- Save states made before the fix hold a wrong format, so it is guessed from the data until the game sets it again.
- Debug: DENPA_FMT_LOG=1 logs every sound start (DSPSTART) and queue entry. DENPA_FMT_MODE=2 forces the old guess.

## Save format (game 1), first findings
savedata.bin is a packed bit stream, not encrypted: UTF-16 names appear shifted left by 1 bit.
Header: 16 u32 section offsets. Hero name at 0x1739 (shift 1); caught Denpa Men names at 0x17F9 + 24*i
(12 UTF-16 chars each), i.e. a name array, other fields elsewhere. A copy of the save image lives in guest memory
at 0x08453FA0 (file offset 0 maps there). Live Denpa objects keep a name index into the message-file name table
(0x083B....), not the text. Next: find the game's bit-writer/serializer to get every field and its width.

## Save format (game 1): the FlagData schema
The game keeps section 1 of savedata.bin (file 0x98, 0x31AF bytes) packed in memory at 0x08454038 and reads/writes
it through a generic bit-field accessor (0x1B5D54: r0 = schema object 0x08441768, r1 = field, r2 = absolute bit).
The schema ("FlagData", 0x56 fields, table at 0x084098A0 in memory) is 8 bytes per field:
u32 bit offset, u16 count, u8 width*4, u8 inner count. Element (i, j) is at bit offset + (i*inner + j)*width,
relative to the start of the section. Denpa Men are 158 slots (slot 0 = hero):
  0x14 level (7)   0x15 exp? (9)   0x16 ? (7)   0x17 found date (24, 0 = 1/1/1900)   0x18 caught flag (1)
  0x19 ? (7)   0x1A 6 bytes (random for caught ones)   0x1B genome, 20 bytes   0x1C name, 12 x UTF-16
  0x1D 2 x u32   0x1E-0x21 four 10-bit fields (equipment?)
The genome is bytes 6..25 of the old QR editor's decrypted 53-byte QR record, so its bit table applies
(colour = byte 9 bits 3-7 + byte 18 bits 0-6, antenna = byte 8 bits 0-5 + byte 19 bit 6 (7 bits), ...).
Writing the editor's representative values works: patching the hero to Red + Cure:Poison and renaming him shows
"Testy", red, Antidote, Fire+2/Water-2 in the party screen (tools: build/flagdata.py, genome.py, statepatch.py).
Stats (HP, attack, ...) are derived by the game; party current HP/AP are fields 0x2A/0x2B (8 entries).

## Launcher and Denpa Man import (game 1)
- `launcher/` (C# WinForms, .NET 10): build with `dotnet build launcher -c Release -o build\launcher`, start with `Launcher.bat`.
  Game pictures come from each game's own home-menu banner at runtime (CBMD -> LZ11 -> CGFX texture `COMMON1`, ETC1A4,
  holds the logo); cached in `denpa\art\`. Nothing from the games ships with the launcher.
- Designer writes `denpa\library\*.denpa` (text: name, game, level, genome = 20 bytes as hex, plus the trait choices).
  "Send to game" copies it to `denpa\inbox\<game>\`.
- In the game window, Denpa Men > Import from launcher (runtime/denpa_import.cpp) fills the first free slot from 8 up
  (name empty and not caught) in the packed save section, raises fields 0x13 (owned) and 0x3E (caught total), and
  moves the file to `inbox\<game>\imported\`. The player then saves in game. Verified: an imported Denpa Man shows in
  the house and on its stats card with the right colour, antenna and today's date.
- Field 0x1D is the found time: s64 milliseconds since 2000-01-01, local time. Field 0x17 is not the date.
- Console clock: shared page DATETIME_0 (0x1FF81020) = ms since 1900-01-01 local + tick, refreshed every frame from the
  PC clock. Test override: DENPA_DATE_OFFSET_DAYS.

## Denpa Man faces (game 1), for the launcher preview
- Faces are a 64x64 texture the game composes from 7 small meshes, each sampling one cell of the `parts` atlas
  (romfs F216F48B -> 00_178.cgfx, 512x512 ETC1A4), in this order: cheeks, mouth, eyebrows, nose, eyes, hair, glasses.
  The antenna's icon comes from `antenna_01` (7BC0E50D -> 49_2d424.cgfx, 64x64 cells).
- Cells (designer list index -> atlas top-left), all confirmed against the running game with DENPA_UVLOG:
  eyes e: (e<16?0:32, e%16*32); mouth m (64 wide): (m<16?96:160, m%16*32); nose n: (224, n*32); eyebrows b: (256, b*32);
  cheeks c: (288, c*32); glasses g: (g<8?320:352, g%8*32); x=64 column = closed-eye (blink) frames.
  Face/hair: face shapes 1-9 all use (320,448); hair style h (0-22, 64x64): h<8 (384,h*64), h<16 (448,(h-8)*64),
  h<20 (256,256+(h-16)*64), else (320,256+(h-20)*64). The hair piece is white and tinted with the hair colour.
- Antenna icons: 1/13 (0,128), 2 (0,192), 5 (0,256), 6 (0,320), 7 (64,0), 17 (0,384), 36 (0,448), 38 (64,256),
  41 (64,128), 42 (64,448). The others are 3D models using effect textures (no single icon).
- Skin tones (designer order, from game renders): (248,216,200) (255,192,168) (255,216,128) (232,144,80) (208,104,72) (144,64,40).
- The launcher stores the meshes (vertex positions and atlas offsets recorded from the game) in launcher/DenpaArt.cs and
  reads the atlas pictures from the player's extracted files (cached in denpa\art\). Head shapes are 3D models; the
  preview draws three hood families (round, teardrop tip, knob) instead.
- Debug: DENPA_UVLOG=1 logs, per draw sampling a 512x512 ETC1A4 texture, each quad's screen box and atlas box
  (=2 adds every vertex); "VB <n>" lines mark frames.

## Games 2 and 3: translated, resources unpacked (parts catalogue status)
- `python translator\lift.py 2 build\gen2` and `... 3 build\gen3` both translate (911 / 1060 chunks). Not built or run yet.
- Game 2 RomFS containers are the same version-5 format as game 1 (`tools\unpack1.py`, `tools\scan1.py`). Denpa Man models are CGFX:
  69 `hum_head_*`, 114 `antenna_*`, ~200 `hum_base` patterns, 1 `hum_body` (+ `hum_N_face` atlas), unlike game 1's 5 bodies.
- Game 3 RomFS containers are **version 7**: header (ver=7, id, count), then `count` entries of 28 bytes
  `hash, type, size, offset, 6, 1, x`; each blob is LZ10/LZ11, mostly **BCH** (not CGFX) models/textures (`tools\unpack3.py`).
  Denpa Man parts found: `hum_head_*` (167 refs), `antenna_*` (221), `hum_base` patterns, `hum_N_face_*`, `*_body`. Needs a BCH reader.

## Areas of game 1 (for a warp menu)
- The game is menu driven: the **Island Map** (bottom screen) picks Antenna Tower (catching), Spirit Shrine (retrieve lost Denpa Men), Digitoll Cave (the dungeon: floors "B<n>F", random maps, battles) and the Denpa Men House. D-pad moves the selection, A enters. Each already reachable by scripted input (verified from the house state).
- Digitoll Cave: START asks "save and suspend?" and writes the dungeon state into `savedata.bin` (changed bytes cluster at file offsets 0x13cb9..0x16e7f); resuming restores it. The current floor is FlagData field 0x2f (see "Area warp").
- `FloorThread` (string at code offset 0x86d9c) is the dungeon's thread.
- Save states used to store absolute save paths (`saves/<n>/...`): loading one with `DENPA_SAVE_ROOT` set wrote to the player's real save. `remap_save_path()` now redirects them to the current save root.

## Stat data points (game 1, for the designer's stat display)
All at level 2, read from the party screen. Bill (Revive antenna, Water +2 / Earth -2): Max HP 28, Max AP 18, Attack 8, Defense 9, Speed 6, Evade 6. Same Bill with a Life Charm equipped: Max HP 48 (+20), others unchanged (equipment adds flat amounts). Monroe (no antenna) HP 27 / AP 0; Junior (no antenna) HP 30 / AP 0; Chandler (Antenna Root) HP 25 / AP 14. Stats are computed from the genome (colour, antenna, body) and level, not stored.
Rule from the user: a Denpa Man with no antenna has no AP (cannot cast skills) and has higher stats in general; having an antenna trades some stats for AP and a skill.
Stat cards (level 2; HP/AP/Atk/Def/Spd/Eva): Bill 28/18/8/9/6/6 (48 HP with a Life Charm), Revive, Water +2 Earth -2; Monroe 27/0/10/14/5/6, no antenna, Dark +2; Junior 30/0/12/15/5/3, no antenna, no element; Chandler 25/14/10/8/6/3, Antenna Root, Ice +2 Fire -2.
Body size (user): smaller body = lower HP/Attack/Defense, higher Evade. Evade is 6 for the smallest body and 0 for the biggest, and is the only stat that does not grow with level, so it comes from the body size alone (Bill, Monroe = 6; Junior, Chandler = 3). Bigger body = higher HP/Attack/Defense. The game has 5 body models (`hum_body_01..05`), which is probably the size.
Raw genome stat seeds of the four (from `build\genome.py`, field stats_1 / stats_2): Bill 7 / 9, Monroe 22 / 5, Junior 27 / 4, Chandler 29 / 4. These (and the body/size field) are what the game turns into the cards above; the formula is still to be read from the game code (the QR editor fields are raw dice values, not the final traits).
Stat model (user): stats depend on both body size and antenna, and each antenna changes the stats differently. Example: a small body with a Heal (all) antenna has very low HP/Atk/Def but high AP and high Evade; no antenna = no AP and higher stats.

## Area warp (game 1), `runtime/warp.cpp` (developer only: the file is gitignored and not in releases; build.ps1 compiles it only when present)
- FlagData fields: 0x2d dungeon index, 0x2f map id (32-bit hash, 0 = outside), 0x30 entrance index, 0x31 resume flag, 0x33 8 flags cleared on a map change, 0x34/0x35 party positions/angles, 0x3f progress per dungeon (index - 1; 0 = never entered, 1 = entered, 3 = cleared), 0x55 word 1+ = "event seen" bits (getter `0x1dc524`, setter `0x1e62f8`).
- Game routines: `0x1ca528(area, dungeon, map, entrance, [sp] flag)` enters a dungeon map, `0x292730(area, map, entrance)` changes map (0 = outside); `area` = `[0x2ef478] + 0x3fc`. Then `0x1df878(n)` stores the next scene at `0x2ef654` (3 = dungeon, 5 = Island Map); scenes take it with `0x1dc564` (-1 = none).
- The dungeon scene only polls `0x1dc564` while an event runs, so when the player just walks the warp steps in at the `0x1d8834` call (return address `0x278834`) and continues at `0x2787fc`, the scene's own "take the next scene" step. Battles are another scene: the warp waits until they end.
- A dungeon whose progress is 0 plays its intro on whatever floor is loaded and puts the hero at (0,0,-300), outside the walls on many floors. The warp sets progress to 1 first.
- Dungeon table: `[[0x2ec8d0] + 0x330]` = {count, 24, ?, ?, rows}; row +4 = entry hash in RomFS `A90C8038`, +16 = name text id. Rows 12+ are a duplicate and developer samples. Floor file: "261", floor count, records starting {map id, csvMap key, ...}, +24 s16 floor number, +45 = 0xFB; exits are 20 bytes {exit hash, destination map, destination exit hash, 4 bytes, s16 x, s16 y}.
- Main text table in memory: "GMSG", +12 count, +0x18 offsets, +0x1c strings (UTF-16).
- Testing: `DENPA_WARP=<vblank>:<dungeon>:<map hex>[,...]`, `DENPA_WARP_LIST=<vblank>` prints every area.

## Geometry shader (particle effects)
- Particle draws send one vertex per particle and have reg 0x229 = 2 (geometry shader on). Drawn without it, the particle centres were joined into huge triangles (hard-edged "light beams").
- The geometry shader unit has its own code (4096 words), operand descriptors and uniforms: regs 0x280-0x2AD, same layout as 0x2B0-0x2DD. While reg 0x244 bit 0 is 0, vertex shader uploads go to it too.
- Point mode (reg 0x252 & 3 = 0): the vertex shader outputs (mask 0x2BD, count 0x24A + 1) fill the inputs (count 0x289 + 1, mapped by 0x28B/0x28C); SETEMIT/EMIT build triangles; outputs are packed with mask 0x28D and use the usual 0x50.. semantics. Other modes print a note and are skipped.
- Save states: the unit is stored after the end marker, so older states still load.

### Audio cushion (crackling)
- Each audio slot is 160 frames (4.9 ms). Heavy battle frames make emulation fall 50-115 ms behind real time (measured with
  DENPA_AUDIO_LAG=1), and a 40 ms queue ran dry, which crackles. The cushion now starts at 8 slots and grows by half after every
  real dry spell (up to 30 slots, 147 ms). State loads and the first start do not count. DENPA_AUDIO_LOG=1 prints each refill.
- The real fix is speed: vertex shading is the biggest cost in battles (about 15 s of a 60 s test).

## Vertex shaders on the GPU (game 1)
- Each PICA vertex shader program is translated to GLSL (`VsGen` in pica_gl.cpp) and runs as a real GL vertex shader; the CPU
  interpreter is only the fallback (geometry shader draws, tracing, DENPA_UVLOG, DENPA_CPU_VS=1, programs the translator rejects).
  Result: vertex shading went from 7-12 s to about 1.5 s of a 26 s run; frames in Windy Forest / battles average 10 ms unthrottled
  (was 17-21 ms), and the CPU and GPU paths give pixel-identical battle frames.
- Translation rules: structured flow only (IF, LOOP, CALL, forward JMP; a jump past the end of a range ends the range). END inside a
  called function, backward jumps and EMIT/SETEMIT are rejected. Multiplies are plain (`DENPA_EXACT_MUL=1` restores 0 * inf = 0).
- Attributes are uploaded per unique vertex, packed, with attribute slot k = shader input register k, so the GLSL does not depend
  on the draw's attribute wiring. Programs are shared by the hash of the generated source: Windy Forest needs 5 programs, not 37.
- Compile cost was the cause of the stalls when entering a room (a big skinning program takes 0.1-3 s to compile): the driver
  compiles in the background (GL_KHR_parallel_shader_compile; draws use the CPU path until a program is ready) and linked binaries
  are cached in `shader_cache\` (ignored by git, tied to the GPU/driver and fragment shader). DENPA_NO_SHADER_CACHE=1 and
  DENPA_NO_PARALLEL_COMPILE=1 turn those off. DENPA_VS_DUMP=1 prints the generated GLSL.
- Diagnostics: DENPA_PROFILE=1 prints "SLOW DRAW" lines (draws over 40 ms, split into shading / textures / submit) and the
  GPU/CPU vertex split.

## Graphics options (all games), `runtime/options.cpp`, `pica_gl.cpp`
- Options > Graphics writes `[Graphics] Resolution=1..5, TextureFiltering=0..2, Fps60=0/1` to `config\<n>.ini`; the change is applied by the emulation
  thread at the next vblank (`apply_graphics_now`). Env overrides for tests: `DENPA_SCALE`, `DENPA_FILTER`, `DENPA_FPS60`.
- **Resolution:** every render target is created S times larger (viewport and scissor scaled). Guest memory still holds native-size pixels:
  before a write-back or display transfer the big target is blitted down (linear) to a native-size FBO (`Target::rfbo`). On each display
  transfer `pica_gl_capture` keeps the big image under the LCD buffer's address, rotated (the LCD is stored sideways; the flip bit of the transfer decides
  the mirror) into screen orientation. `pica_gl_present` then draws both screens from those textures into the window with no read-back: the GL context
  is created on the game window itself (a hidden window is used in headless runs), `SwapBuffers` with interval 0. If a capture is missing (for example a
  transfer with scaling) the window falls back to CPU composition (`hires_pixels`, nearest-enlarged native pixels). Dumps: `DENPA_DUMP_HIRES=1`.
  Cost: 3x is within 1 ms per frame on an RTX 2080 Super; 5x with the smoothest textures about 4 ms.
- **Texture filtering** applies only to 3D draws (vertex-shader flag in R[0x107]), so 2D menus and fonts keep the game's own sampling.
  Level 2 adds mipmaps (generated once per texture) and 16x anisotropic where available.
- **60 fps patch (game 1):** the engine reads a target frame rate byte (object+0x11a, 60 or 30). In battles and dungeons it is 30 and the frame
  function (0x104914) spins on `GetSystemTick` until the vblank counter at object+0x130 differs from the current one, so a frame takes two vblanks.
  The patch (`g_fps_loop_lr` in the SVC 0x28 handler) flips that stored counter as soon as the loop starts, so the next frame starts at the next vblank.
  Setting the byte to 60 instead was tried: it switches the engine to its 60 fps pipeline and stops controller polling in dungeons.
  Speed fix: the engine also keeps a nominal frame time (float at object+0x114, 1/30 s with the 30 fps byte). Hero walking and the battle swirl advance by
  speed x that value per logic frame, so with frames twice as often they ran 2x too fast. The same hook halves it to 1/60 (and puts it back when the
  option is switched off). Verified: dungeon walk positions match the 30 fps run (mean image difference about 12 vs 48 without the fix); the battle
  swirl and enemy entrance match in pace. Found with `DENPA_MEMDUMP=<vblanks>` (heap dumps to build\heap_<vb>.bin), `DENPA_VWATCH=<addr>` (report which
  code block changes a guest word) and `DENPA_SKIP=<pcs>` (skip a guest function on odd vblanks). Still to check: attack animations, damage numbers, menus, cutscenes.
- `runtime/warp.cpp` is developer only: gitignored, not in releases (build.ps1 compiles it only if the file exists; without it `warp.h` supplies empty stubs).


### 60 fps: which scenes (game 1)
- The hook only acts while the scene manager (0x10258c) holds a scene whose vtable is in `g_fps_scene_vt` (game 1: dungeon walking, 0x2de754). Battle is vtable 0x2dea90.
  Found with `DENPA_SCENE_LOG=1`. Outside the allowed scenes the game keeps its 30 fps loop and nominal frame time 1/30.
- Battle at 60 fps (tested, 18 Dec): the swirl was fine after the frame-time fix, but enemy attack sequences and their messages ran about 2x too fast (frame-counted
  timers inside the battle scene), so battle stays at 30 fps until those timers are found. Other test helpers: `DENPA_PEEK=<addr>:<words>`.

### Battle at 60 fps: findings (18 Dec)
- Test: battle allowed at 60 (`DENPA_FPS_SCENE=2dea90`) runs 2.0x too fast (`build\map.py`-style frame matching against the 30 fps run). Skipping each main-loop subsystem on odd frames
  (`DENPA_SKIP`) changes nothing except the scene manager `0x10258c` (whole battle logic) and `0x10318c` (partly, 1.5x). So the frame-counted timers are inside the battle scene code
  behind the manager's virtual calls; no small fix exists. Needs the battle scene decompiled (see below). Battle stays at 30 fps.

## Gradual decompilation scaffolding (decomp/ is local only)
- `runtime/override.h/.cpp`: `DECOMP(<guest address>, Name) { ...; DECOMP_RETURN; }` registers hand-written C++ that runs instead of the translated function. `DENPA_NO_OVERRIDE=1` turns all overrides off (A/B test),
  `DENPA_OVERRIDE_STATS=1` prints call counts at exit. build.ps1 compiles `decomp\game<N>\*.cpp` when the folder exists. `tools/guestdis.py <game> <addr> [n] [--callers]` disassembles from `extracted\<game>\code.bin`.
- The `decomp/` folder is gitignored because it contains game code. First function: `0x20d830` (frame rate test), 1317 calls in a battle run, frames pixel-identical to the translated code.

### Game 1 resource packs (found for the standalone decompilation)
- RomFS file `XXXXXXXX` (hex pack id): `u32 5, u32 id, u32 count`, then `count` x 28-byte entries (id, kind, stored size, file offset, compression, -1, unpacked size rounded up to 4).
  Compression 1 = zip entry (stored/deflate), 6 = LZ77 (0x10/0x11), 2 = RLE, 3-4 Huffman, 5 LZ77, 7/8 buffered codecs (unused by game 1's data). Loader 0x209098, decode switch 0x208ed8.
  The game opens the RomFS image as one file and parses RomFS level 3 itself (reads header 0x28, the four tables, then whole files by offset). `DENPA_TRACE_READ=1` (+`DENPA_TRACE_READ_ALL=1` for small reads) prints those reads.
  `tools/dis.py` was renamed `tools/guestdis.py` (it shadowed Python's `dis` module and broke capstone).

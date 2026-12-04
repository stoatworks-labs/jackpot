# jackpot

The casino floor for Resolume Arena/Avenue, as two FFGL plugins from one core:
`SW Jackpot` (`JP01`, source: a one-armed bandit, a roulette wheel, the money wheel, a
craps table or the lottery drum, with chips and coins showering on a win) and
`SW Jackpot Over` (`JP02`, effect: the same over the clip, which can also be a reel
symbol). C++/GLSL, CMake MODULE → two universal `.bundle`s (macOS) + Windows `.dll`s
(built by CI, MSVC). MIT. Bundle ids `com.stoatworks.ffgl.jackpot` and
`com.stoatworks.ffgl.jackpot.over`.

Read `AGENTS.md` before touching a planner, the paint shift of any game, the
shader's mirrored constants, or the harness's readbacks.

## Commands (CMake)
- Configure: `cmake -B build -DCMAKE_BUILD_TYPE=Release`
- Fast dev build: add `-DCMAKE_OSX_ARCHITECTURES=arm64`
- Build: `cmake --build build`
- Install to Resolume: `cmake --install build` (never from `~/Projects`)
- One play to rest: `./build/jptest --out /tmp/jackpot.png`
- The effect on the harness's card: `./build/jptest --over --out /tmp/o.png`
- List parameters: `./build/jptest --list` (`--over` for the effect's)
- Set anything by name, text and file parameters too:
  `./build/jptest --set "Game=Roulette" --set "Result=Fixed" --set "Fixed Number=17"`
  An option takes its element's name or its index, and is set to that element's
  value as a host does: Font's are `FontValue`, made from the family names.
- Press Play on frame N: `--play N` (repeatable; default frame 0). `--frames N`
  renders exactly N frames instead of one play to rest.
- Film: `./build/jptest --film 600 --size 1280x720 --play 10 --set "Game=Craps" | ffmpeg -f rawvideo -pix_fmt rgba -s 1280x720 -r 60 -i - -c:v libx264 -pix_fmt yuv420p craps.mp4`
- A clip through the effect: `ffmpeg -i in.mov -f rawvideo -pix_fmt rgba - | ./build/jptest --over --pipe --size WxH | ffmpeg …`
  A cue line is `frame  Parameter Name  value` (`#` starts a comment), in the same
  units as `--set`, numbers only. Values interpolate linearly between a name's cues
  and hold before the first and after the last, so a press of Play is three cues
  (0, 1, 0). Frame *n* is clocked at n / 60 s. An unknown name exits 2 before any
  frame; a partial frame at EOF ends the stream with exit 0; a reader that hangs up
  ends `--pipe`/`--film` with exit 1 (SIGPIPE is ignored), never a silent 141.
- Every program as the plugin compiles it, and through this Mac's driver:
  `./build/jptest --shaders --out DIR`

## Verify
- Everything: `tools/verify.sh` (~5 min: reserved words and reversed smoothsteps,
  glslc, the pin, a fresh universal build, both bundles through lipo/plist/codesign/
  oxbow probe+selftest, the programs through the driver, every check, "Host facts"
  (`--alpha --glstate --clock --worker --construct`, each its own process), "Repeat
  draws" (a 300-frame film of a jackpot and its shower in ms, drawn once and
  `--repeat 3`, `cmp`'d, both plugins), `--offline`, the dice tables across three
  builds, the `--pipe` format, the negative controls, the mutants, the sweep, "Arena
  presets", the bench)
- **The x86_64 half of "Tables across builds" needs Rosetta.** v0.2.1's last verify
  (after the presets) ran a scratch copy without it, as Rosetta on this Mac had stopped
  starting new x86_64 binaries; the full run before it passed. Its "ok ... x86_64" line
  in such a copy is an unchanged echo, not a comparison.
- **The results**: `--slots`, `--roulette`, `--wheel`, `--craps`, `--lottery`;
  out of the pixels: `--slots-readback`, `--roulette-readback`, `--wheel-readback`.
- **Wheel files** (jackpot#1, v0.2.0): `--wheel-file` (what a file becomes, the
  fallbacks, a non-ASCII path), `--wheel-draw` (In Order, Random, Short File, the draw
  holding between spins), `--wheel-custom` (every Result on 2-54 segments, only marked
  segments win, C_P), `--wheel-geometry` (GL: equal segments, labels inside their own).
  Fixtures in `tools/fixtures/`; a wheel by hand:
  `./build/jptest --set "Game=Money Wheel" --set "Wheel File=$PWD/tools/fixtures/showcase.txt" --set Segments=12 --set "Lines=In Order"`
- **The physics**: `--nearmiss`, `--blur`, `--shower`, `--pile` (the pile clears,
  stays on the table, never stalls the pool, leaves the table flat: jackpot#3),
  `--duration`, and the C37/C54 identities, the departure and the clapper inside
  `--roulette`/`--wheel`.
- **The plugin**: `--defaults`, `--names` (also: Game and Play in no group, every
  group one run of ids: jackpot#2), `--determinism`, `--over-check`, `--resize`,
  `--fonts`, `--state`.
- **What Resolume does to a plugin** (v0.2.1, all GL but `--construct`): `--alpha`
  (the source's output on Backdrop None, read as straight, against the Over's
  premultiplied on a clear clip: no edge darkened), `--glstate` (a dirtied host state
  through InitGL, ten draws and DeInitGL, both plugins: every item back, the picture a
  clean context's), `--clock` (three draws an instant on four hosts: ms, ms with late
  repeats, seconds, no SetTime; the unit vote; a pull across the switch), `--worker`
  (one PlanWorker thread, superseded and cancelled plays, the destructor's join),
  `--construct` (constructors in µs, no folder made, the log through a quoted path:
  **its own process**, as it must time the process's first constructor).
- `--repeat N` (any render or film) draws every instant N times at one SetTime;
  `--host-ms` sends SetTime in ms from 88,113,550 and leaves the unit to the vote, the
  wall clock paced by the rig (`SetWallClockForTest`). **The Rig otherwise forces
  seconds** (`SetClockScaleForTest(1)`), so the vote and repeat draws are only
  exercised with `--host-ms`.
- **The checks can fail**: `--negative` (37 wrong models), `tools/mutate.sh`
  (four GLSL and thirteen C++ one-character mutants). The v0.2.1 checks add no
  negative control there; each was shown failing on 0.2.0's code instead.
- What CI runs: `--offline` (the checks that need no GL context, and their
  negative controls; says loudly that the pixel checks were not run) and
  `tools/glslc.sh`.
- The browser demo's copies (GLSL, the .wasm's inputs, the example wheel file):
  `python3 demo/tools/check_shaders.py` (in verify.sh).
- No dead controls: `python3 tools/sweep.py` (50 parameters, both plugins;
  `--no-context` empties the context table to show what it holds up).
- Cost: `--bench` (720p/1080p/4K for every game; the planners' ms).
- The Arena presets are current: verify.sh's "Arena presets" step runs the kit's
  `arena_presets.py build . --check` (kit path overridable with `ARENA_PRESETS_KIT`;
  skipped loudly without the backend checkout).

## Arena presets
- Ten, all Arena-only (there is no Preset control): SW Jackpot
  (`presets/arena/Sources/SW Jackpot/`) has Classic Casino, High Roller Gold, Midnight
  Blue, Cash Rain Overlay and Neon Burst; SW Jackpot Over
  (`presets/arena/Video Effects/SW Jackpot Over/`) has Table Over Clip, Clip Jackpot,
  Cash Rain Over, Gold Shower Over and Neon Over. One ledger, `JP01`, for both
  (`arena_presets_embed(jackpot_core … JP01)`): the core is shared.
- **`presets/arena.json` is hand-written.** Edit it, then
  `python3 ~/Projects/infrastructure/stoatworks-backend/resolume-presets/arena_presets.py build <worktree>`
  for `presets/arena/**.xml`, compiled in by `cmake/ArenaPresets.cmake`. Commit both:
  the build only embeds the XML. Choices are by option NAME, looked up in
  `presets/arena-schema.json`.
- They set the look only (Backdrop, Felt and Accent colours, Lights, Display, Light
  Angle, Tilt, Symbols, the shower). `keep`: Game, Spin Time, Land On, Result, Fixed
  Number, Seed, Auto Play, Interval, the rules (Reels, Strip, Wheel, Segments, Lines,
  Short File, Balls, Draw), the feel (Blur, Reel Bounce, Rotor Speed, Deflectors,
  Clapper, Pyramids, Puck, Air), Font, Zoom; the Over's also Mix and Opacity (Arena's
  own). Wheel File, Font File and Font Name are never carried (Arena keeps no file or
  text in a preset); an unnamed control goes back to its default.
- `presets/arena-schema.json` is `arena_presets.py harvest <worktree>` against a
  running Arena; redo it when a control changes. `check` and `shots` need Arena
  restarted on the new build (it reads the preset folder once, at startup).
- `source/ArenaPresets.{h,cpp}` and `cmake/ArenaPresets.cmake` are vendored by the
  kit's `sync.sh`; edit the master. The constructor calls `installBundled`, which
  writes only inside Arena/Avenue, once per process, and never deletes: keep preset
  names stable once shipped. The demo links `demo/wasm/arena_presets_stub.cpp`
  instead (a no-op), and `check_shaders.py` leaves `ArenaPresets.cpp` out of the
  manifest as it does the two registrations.

## Notes
- **Units are metres, kilograms, seconds** in the games; the shower's world is in
  frame heights and scales its physics by the piece's real size.
- **The shower's pile ages** (0.1.1): every piece fades `Shower::kLinger` (12 s) after
  it is thrown, the cap fades the oldest past 90% of the 900-piece pool, |z| past the
  table is culled, and the height field is rebuilt whenever a piece at rest goes. No
  control; never clear it on a Pieces change. AGENTS.md "The pile, and how it goes".
- **Game and Play are in no parameter group**; the Game group starts at Spin Time.
  Resolume groups each run of consecutive ids, so a group must stay one run (`--names`).
  A new control goes INSIDE its group's run and the ids after it move: Arena stores
  values by name (Controls.h says why; jackpot#1 moved Pyramids onwards up four).
- **The money wheel's face** (jackpot#1): the Big Six or a Wheel File's lines, built in
  `WheelFace.cpp` on the render thread when its inputs change and painted at rest. At
  54 segments with no file the shader runs v0.1.1's own path (`Custom == 0`), proved
  byte-identical; anything else reads its labels from a texture (AGENTS.md "Wheel files").
- **Files by path go through `files::ReadFileBytes`** (radar's): UTF-16 on Windows, as a
  narrow `fopen` cannot open a non-ASCII path there. Wheel File and Font File both.
- **Every game draws its result by turning paint, never the physics.** Roulette's
  frets and the money wheel's pegs see only the FRACTIONAL part of their angle in
  pockets/segments; whole ones are invisible by construction, which is what makes
  the shift exact (`--roulette`, `--wheel` hold the paths bit-identical).
- **The planners run on one `PlanWorker` thread per instance** (v0.2.1; it was a
  `std::async` per Play), except the slot machine's, which is a schedule
  (microseconds). The thread starts with the first play planned off the render thread,
  never in a constructor, and the destructor cancels and joins it. One job slot: a new
  Play replaces a queued job and cancels the one being planned, whose play `Take`
  never hands over (tickets). If the thread won't start, `Submit` returns 0 and the
  play is planned on the render thread. A play starts on the frame its plan is ready,
  back-dated to the press so Land On still lands. The harness plans on the render
  thread (`SetSynchronousForTest`).
- **The shader's constants are mirrored from the C++** (roulette's profile, the
  money wheel's geometry, the craps table, the lottery drum, the text spans): each
  block says `= mirrored in`. The readbacks are what catches a drift.
- **One list of programs**: `shaders::Programs()`. The plugin compiles exactly it,
  `tools/glslc.sh` reads it from the source text, `jptest --shaders` writes it.
- **The clip is premultiplied** (Resolume's DXV clips with alpha are) and is
  un-premultiplied before it is lit in linear.
- **The source writes STRAIGHT alpha, the Over premultiplied** (v0.2.1): Resolume reads
  a source's output as straight. `finish()` in the shader makes it so. Anything drawn
  over the source must be combined there, in the game pass (the shower's pieces come in
  on unit 5 as `ShowerPieces`, switched on by `ShowerOver`), never blended on top
  afterwards; only the Over's shower is a blended composite pass (`CompositeShower`).
  `--alpha` holds it.
- **`HostGLState` (`GLState.h`) wraps InitGL, ProcessOpenGL and DeInitGL** (v0.2.1):
  the host's state saved on entry and put back on every return (framebuffers, viewport,
  clear colour and depth, blend/depth/scissor/cull/point size, depth func and mask,
  program, VAO, array buffer, renderbuffer, pack/unpack buffers and pixel store, units
  0-5), and blend, depth, scissor and cull off, unit 0 active, no pixel buffer bound
  for the passes. **Draw into `HostGLState::drawFramebuffer`, not `pgl->HostFBO`**
  (the demo passes 0). `--glstate` dirties all of it first.
- **Repeat draws:** Resolume draws every instant 2+ times at one SetTime.
  `IsRepeatDraw`, before `UpdateClock`: a step under `kRepeatSeconds` (0.0005; before
  the unit is settled, any change of the raw number is a new instant) moves no clock
  and not the vote's baseline, for up to `kMaxRepeats` (8) in a row; more is a stopped
  clock and every draw counts again. **On a repeat `Tick` still runs (a press is acted
  on) but skips the shower's update**: no step, no cull, and a Shower Now waits for the
  next counted draw.
- **The unit vote runs between counted draws only**, so it always settles; up to 0.2.0
  repeats late in a frame shortened the wall interval and it never voted.
- **Never call `diag::init` from the constructor**: InitGL calls it, and the folder is
  made by mkdir(2) one component at a time (never a shell: a quote in the path ended
  `mkdir -p`'s quoting). The constructor makes no folder outside Resolume, but it is
  not free of the disk: the first one reads the installed fonts' names (~12 ms, once
  per process), and inside Resolume it runs `installBundled`, whose logger
  (`presetLog`) calls `diag::init` itself. The reel symbols' atlas is painted once per
  process by the first InitGL (`SharedSymbols`), not per constructor (that was 73-75 ms).
- `smoothstep` with edge0 >= edge1 is undefined in GLSL: use `sstep`. verify.sh
  greps for both orders.
- **`near` and `far`** are macros under windef.h and GLSL reserved words; `noise1`–
  `noise4` are GLSL built-ins. verify.sh greps for all of them.
- **Arena addresses parameters by name**, lower case, spaces removed: names must
  be unique that way (`--names`) and must not contain `/`.
- Option parameters arrive as the element's value; `OptionIndex()` clamps.
- Override `SetTextParameter` to return FF_SUCCESS for the About block, or no
  host can instantiate the plugin.
- `jackpot_core` is an OBJECT library: the registrations are file-scope
  constructors nothing references.
- Randomness is PCG integer hashing, never `fract(sin(...))`; draws are Lemire's
  unbiased multiply-shift.
- Public at github.com/stoatworks-labs/jackpot: a `v*` tag runs `release.yml`, and
  CI runs because the repo is public (the fleet's rule for Actions minutes). Released
  v0.2.0 (2026-10-15); v0.2.1 next (fonts by name, the host fixes, the Arena presets).

## Browser demo
- `demo/` is https://jackpot-demo.stoatworks-labs.com (Worker `jackpot-demo`, a ROUTE on a
  proxied AAAA 100:: record -- the zone's custom domains are full; deleting the record takes
  the page dark with a green deploy). `deploy.yml` redeploys it on a push to main; by hand:
  `cf-run npx wrangler deploy`.
- It runs the plugin's C++ (Jackpot.cpp and everything it calls, plus the FFGL SDK's
  plugin/param/shader classes) as `demo/jackpot-core.wasm`, COMMITTED. **After changing
  anything under `source/`, run `demo/tools/build-wasm.sh`** (emscripten: `brew install
  emscripten`); verify.sh fails until you do (`demo/wasm/inputs.sha256`).
- `demo/shaders.js` is GENERATED: `python3 demo/tools/check_shaders.py --write` (it also
  holds the plugin's `shaders::Programs()` list). `demo/showcase.txt` is
  `tools/fixtures/showcase.txt`, copied; check_shaders.py holds it byte for byte.
- The page's own parts: `demo/wasm/glue.cpp` (the host), `demo/wasm/gl_shim.cpp`
  (glShaderSource, PROGRAM_POINT_SIZE), `demo/plugin.js` (panel, units, files, the Example
  wheel file, the status line, and since v0.2.1 the host's framebuffer: the plugin draws
  into one of the page's, and a present pass copies it to the canvas, premultiplying the
  source's straight output and copying the Over's as it is).
- `demo/wasm/arena_presets_stub.cpp` replaces `source/ArenaPresets.cpp` in the .wasm
  (there's no preset folder in a browser); `check_shaders.py` leaves `ArenaPresets.cpp`
  out of the manifest, as it does the two registrations. After any edit under `demo/`,
  run `python3 demo/tools/check_shaders.py` (it checks the .wasm's hash too).
- Against jptest, frame for frame: serve `demo/` (any static server), then
  `python3 demo/tools/crosscheck/crosscheck.py --jptest build/jptest --url http://127.0.0.1:PORT/`
  (Chrome, headless, over a pipe). Results must match; pictures are measured (AGENTS.md).
- `demo/vendor/` is the shared kit: never edit it, re-vendor with
  `stoatworks-backend/resolume-demo/sync.sh`.

## Not done yet
- In Resolume: two plays on this Mac (2026-10-09), and the Windows gate (19/19 at v0.2.0,
  2026-10-15; no play pressed); no OpenFX port, no Preset control (the ten presets are
  Arena-only). v0.2.1 in Arena 7.29 on this Mac only through REST (2026-11-29): loaded,
  all ten presets listed and recalled exactly (`arena_presets.py check`) and drawn as
  stills for a contact sheet (`shots`), never watched moving; its fixes are the
  harness's. v0.2.1 on Windows: Arena 7.27.1 on win-lab (Mesa llvmpipe) loaded both plugins with every control as declared and listed and recalled all 10 presets exactly; the gate passed 13 checks and failed none (2 skipped), though the gate couldn't exercise the controls (nothing loaded into Wheel File, Font File). The browser demo runs this code
  in WebGL2, not in Resolume, and verifies nothing about a host. The 0.1.1 pile fix
  (jackpot#3) was run in Arena on Windows, 2026-10-12 (Shower Only); Play's place (jackpot#2) has not been looked at.
- **Left on purpose:** DrawShowerPieces and DrawLottery still allocate a vector a frame
  (up to 43 KB and about 9 KB); one instance drawn at two sizes in turn while a shower
  falls would reallocate the shower framebuffer every draw (not seen or checked in
  Arena).
- **Wheel files (jackpot#1, v0.2.0)**: in Arena on Windows only, 2026-10-15 (an MSVC build:
  the hand checks in the README's Status, and plugin-bench's gate 19/19 with
  `arena/fixtures/jackpot-wheel.txt`, 30 values so Lines and Short File can act). Never on a
  Mac, and a saved composition's restore of the renumbered controls not watched.

## Diagnostics

`source/Diag.{h,cpp}` is a log file only, with no crash handler (this runs inside
Resolume). It records the GL vendor/renderer, a shader that failed to compile, the
font in use (and a named font that is not installed), and every play's result,
warp and kind (win, jackpot, near miss). The folder and file are made by the first
line logged (InitGL's, or the preset installer's inside Resolume), never by the
constructor otherwise.

    ~/Library/Logs/jackpot/jackpot.YYYY-MM-DD.log

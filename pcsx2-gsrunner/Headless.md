# Windowless game sessions

Run the Python client from this directory. It needs Python 3.10 or newer and Pillow.
The client launches the runner with Windows `CREATE_NO_WINDOW`, creates a temporary
PCSX2 profile with a copy of the selected BIOS and its companion files, and
removes it on exit. Memory cards and PINE are opt-in. Speaker output is disabled. The renderer
still needs a working graphics device.

## One capture

Choose a new directory for each capture. Omit the game path to boot the BIOS.

```powershell
py -3.11 headless.py --bios "C:\path\bios.bin" --frames 540 --out capture "E:\path\game.iso"
```

The directory gets `audio.wav` and, once a video frame exists, `frame.png`.

## Agent loop

```python
from headless import Session

with Session(r"C:\path\bios.bin", r"E:\path\game.iso") as game:
    image, pcm, rate = game.step(540)
    image, pcm, rate = game.step(8, "start")
    image, pcm, rate = game.step(20)  # release Start
    image, pcm, rate = game.step(4, ["cross", "r1"], left=(255, 127))
```

Each step holds the supplied player-one controls for 1–600 video frames.
The VM waits between calls. Stick coordinates range from 0 to 255, with
(127, 127) at rest and positive Y pointing down. See `BUTTONS` in
[headless.py](headless.py) for the accepted names.

The return values are the last frame as a Pillow RGB image (or `None` before
video starts), signed 16-bit little-endian interleaved stereo PCM, and its
sample rate in Hz. The mixer sends blocks of 64 stereo frames. A partial block
carries over into the next step. A step can return empty audio during startup.

## Checkpoints and persistent storage

```python
from headless import Session

with Session(bios, game_path, storage="profile", pine_port=28011) as game:
    game.step(540)
    game.save_state("before_boss.p2s")
    game.save_state(2)
    game.step(30, "cross")
    game.load_state("before_boss.p2s")
    game.load_state(2)
    game.reset()
    game.reboot()
```

File saves are synchronous. A path outside the temporary profile persists
across sessions. Use the same game and a compatible PCSX2 build to restore it.
Numbered slots (0–255) follow PCSX2's game serial and CRC naming. Wait for
the game to boot before using them. A restore returns the VM to a paused state.
PCSX2 can reset the VM if loading a damaged state file fails.

With `storage`, PCSX2 uses `memcards/Mcd001.ps2` for player one and `sstates`
for slots under that directory. PCSX2 creates a new 8 MiB card when needed.
Format a new card in the game or BIOS. Use a separate directory per active
session. Without `storage`, numbered slots expire when the process exits.
`reset()` resets the VM in place. `reboot()` launches a fresh process, which
clears debugger stops and closes PINE connections.

Set `pine_port` to enable the native PINE server. On Windows connect to
`127.0.0.1` on that port. Requests run on the CPU thread between pipe
commands, so a request can wait for a frame batch to finish. The CLI accepts
`--storage` and `--pine-port` as well.

## Debugging

```python
with Session(bios, game_path) as game:
    game.step(540)
    registers = game.get_registers()
    pc = registers["pc"]
    print(game.disassemble(pc, 5))
    original = game.read_memory(0x00300000, 4)
    game.write_memory(0x00300000, original)
    game.set_breakpoint(pc)
    print(game.run_until_breakpoint(max_frames=60))
    game.remove_breakpoint(pc)
    print(game.step_instruction())
    print(game.trace(8))
    game.set_watchpoint(0x00300000, 4, access="write")
    print(game.run_until_breakpoint(30))
    game.remove_watchpoint(0x00300000, 4)
    game.clear_breakpoints()
```

Select `cpu="ee"` (default) or `cpu="iop"` on memory, register, disassembly,
breakpoint, watchpoint, step and trace calls. Memory transfers and watchpoints
use physical main RAM offsets, normally 32 MiB for EE and 2 MiB for IOP.
Transfers are limited to 32 MiB. Register values are unsigned bit patterns.
EE groups are `gpr`, `cp0`, `fpr`, `fcr`, `vu0f`, `vu0i` and `gs`. IOP exposes
`gpr`. Disassembly takes an aligned CPU address and 1–4096 instructions.

Watchpoints use `read`, `write` or `both` with PCSX2's recompilers.
`clear_breakpoints()` clears all breakpoints and watchpoints on both CPUs.
`run_until_breakpoint()` keeps the previous pad state for up to 600 frames.
It returns both PCs and a stop reason. The reason `frames` means the frame
budget elapsed. A watchpoint reports the watched address and size. Call
`status()` to inspect the latest stop, including after an interrupted `step()`.

Instruction stepping follows PCSX2's step-into behavior. A branch and its
delay slot form one step. If the predicted target is unreachable, the step
raises after two frames. `trace(n)` collects up to 4096 disassembly lines by
stepping and stops early on a breakpoint or watchpoint.

## Windows build

Use an x64 MSVC developer shell with CMake, Ninja, and PCSX2's Windows
dependencies extracted under `deps`. From the repository root run

```powershell
cmake -S . -B build -G Ninja "-DCMAKE_PREFIX_PATH=$PWD/deps" -DCMAKE_BUILD_TYPE=Release -DENABLE_QT_UI=OFF -DENABLE_TESTS=OFF -DENABLE_GSRUNNER=ON
cmake --build build --target pcsx2-gsrunner
Copy-Item bin/resources build/pcsx2-gsrunner -Recurse -Force
Get-ChildItem deps/bin/*.dll | Where-Object { $_.Name -notmatch '^Qt|^kddock' } | Copy-Item -Destination build/pcsx2-gsrunner
```

The Python client looks for `build/pcsx2-gsrunner/pcsx2-gsrunner.exe`.
Use `--runner` or the `runner=` argument for another build. Keep the runner
in a directory free of PCSX2 portable mode markers.

## Binary protocol

Launch `pcsx2-gsrunner -headless <data-parent> [-storage <absolute-dir>] [-pine <slot>] [game]` with redirected pipes.
Put the BIOS under `<data-parent>/PCSX2/bios`. The runner sends the four
bytes `50 53 32 01` after boot. All integers use little-endian byte order.

* Write a 16-bit unsigned frame count and 18 bytes of PCSX2 PadData recording
  data. See `action()` in the Python client for the button and stick layout.
* Read four unsigned 32-bit integers for width, height, sample rate, and total
  number of individual audio samples across both channels.
* Read width × height × 4 bytes of RGBA pixels followed by sample count × 2
  bytes of PCM. Read the entire response before issuing the next request.
* Close stdin to shut the VM down. Boot errors go to stderr.

Control packets reserve frame count `0xffff`. Python's struct layout
`<HBBIII` encodes that marker, command ID (see `_Command`), CPU (1 EE, 2 IOP),
address or slot, count, and payload length. The payload follows immediately.
The response uses `<II` for status (0 success, 1 error) and byte length, then
that many bytes of response data or UTF-8 error text. See `Session._control`
and the public methods for each command's arguments and response format.

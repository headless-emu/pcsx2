# Windowless game sessions

Run the Python client from this directory. It needs Python 3.10 or newer and Pillow.
The client launches the runner with Windows `CREATE_NO_WINDOW`, creates a temporary
PCSX2 profile with a copy of the selected BIOS and its companion files, and
removes it on exit. Memory cards and speaker output are disabled. The renderer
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

Launch `pcsx2-gsrunner -headless <data-parent> [game]` with redirected pipes.
Put the BIOS under `<data-parent>/PCSX2/bios`. The runner sends the four
bytes `50 53 32 01` after boot. All integers use little-endian byte order.

* Write a 16-bit unsigned frame count and 18 bytes of PCSX2 PadData recording
  data. See `action()` in the Python client for the button and stick layout.
* Read four unsigned 32-bit integers for width, height, sample rate, and total
  number of individual audio samples across both channels.
* Read width × height × 4 bytes of RGBA pixels followed by sample count × 2
  bytes of PCM. Read the entire response before issuing the next request.
* Close stdin to shut the VM down. Boot errors go to stderr.

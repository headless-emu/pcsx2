"""Run a windowless PCSX2 session and exchange controller actions for video and audio."""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import wave

from PIL import Image


ROOT = Path(__file__).resolve().parents[1]
RUNNER = ROOT / "build" / "pcsx2-gsrunner" / "pcsx2-gsrunner.exe"
# Bit order and pressure order in PCSX2's 18-byte PadData recording format.
BUTTONS = ("select", "l3", "r3", "start", "up", "right", "down", "left",
           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square")
PRESSURES = ("right", "left", "up", "down", "triangle", "circle", "cross",
             "square", "l1", "r1", "l2", "r2")


def action(frames, buttons, left, right):
    if not 1 <= frames <= 600:
        raise ValueError("A step takes 1 to 600 video frames")
    if isinstance(buttons, str):
        buttons = [buttons]
    pressed = set(buttons)
    unknown = pressed.difference(BUTTONS)
    if unknown:
        raise ValueError(f"Unknown buttons: {sorted(unknown)}")
    mask = sum(1 << BUTTONS.index(name) for name in pressed)
    pressure = bytes(255 if name in pressed else 0 for name in PRESSURES)
    return struct.pack("<HH4B", frames, 0xffff ^ mask, *right, *left) + pressure


class Session:
    """Use as a context manager. Each step holds a complete player-one pad state."""

    def __init__(self, bios, game=None, runner=RUNNER):
        self.bios = Path(bios).resolve(strict=True)
        self.game = Path(game).resolve(strict=True) if game else None
        self.runner = Path(runner).resolve(strict=True)

    def __enter__(self):
        self.directory = tempfile.TemporaryDirectory(prefix="pcsx2-")
        self.process = None
        try:
            root = Path(self.directory.name)
            target = root / "PCSX2" / "bios"
            target.mkdir(parents=True)
            shutil.copyfile(self.bios, target / self.bios.name)
            for ext in (".NVM", ".MEC", ".ROM1", ".ROM2", ".EROM"):
                companion = self.bios.with_suffix(ext)
                if companion.is_file():
                    shutil.copyfile(companion, target / companion.name)

            command = [self.runner, "-headless", root]
            if self.game:
                command.append(self.game)
            self.process = subprocess.Popen(
                command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0,
            )
            if self._read(4) != b"PS2\x01":
                raise RuntimeError("Incompatible headless runner")
            return self
        except BaseException:
            self.close()
            raise

    def _read(self, size):
        data = self.process.stdout.read(size)
        if len(data) != size:
            raise RuntimeError(f"Runner closed the pipe after {len(data)} of {size} bytes")
        return data

    def step(self, frames=1, buttons=(), left=(127, 127), right=(127, 127)):
        """Return a PIL image (None before video starts), stereo PCM16 bytes and rate."""
        self.process.stdin.write(action(frames, buttons, left, right))
        self.process.stdin.flush()
        width, height, rate, samples = struct.unpack("<4I", self._read(16))
        if width * height > 4096 * 4096 or samples > 30 * 48000 * 2 or samples % 2:
            raise RuntimeError("Invalid observation header")
        image = None
        if width and height:
            rgba = self._read(width * height * 4)
            image = Image.frombytes("RGBA", (width, height), rgba).convert("RGB")
        return image, self._read(samples * 2), rate

    def close(self):
        try:
            if self.process:
                self.process.stdin.close()
                self.process.stdout.close()
                try:
                    self.process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait()
        finally:
            self.directory.cleanup()

    def __exit__(self, exc_type, exc, traceback):
        self.close()
        if exc_type is None and self.process.returncode:
            raise RuntimeError(f"Runner exited with status {self.process.returncode}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bios", required=True, type=Path)
    parser.add_argument("--runner", type=Path, default=RUNNER)
    parser.add_argument("--frames", type=int, default=300)
    parser.add_argument("--button", action="append", choices=BUTTONS, default=[])
    parser.add_argument("--out", type=Path, required=True, help="New capture directory")
    parser.add_argument("game", nargs="?", type=Path, help="Omit to boot the BIOS")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    with Session(args.bios, args.game, args.runner) as session:
        image, pcm, rate = session.step(args.frames, args.button)
    if image is not None:
        image.save(args.out / "frame.png")
    else:
        print("No frame available yet")
    with wave.open(str(args.out / "audio.wav"), "wb") as output:
        output.setparams((2, 2, rate, 0, "NONE", "not compressed"))
        output.writeframes(pcm)


if __name__ == "__main__":
    main()

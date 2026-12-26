"""Run a windowless PCSX2 session and exchange controller actions for video and audio."""

import argparse
from enum import IntEnum
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import threading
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


class _Command(IntEnum):
    SAVE = 1
    LOAD = 2
    READ = 3
    WRITE = 4
    REGISTERS = 5
    DISASSEMBLE = 6
    ADD_BREAKPOINT = 7
    REMOVE_BREAKPOINT = 8
    WATCH_READ = 9
    WATCH_WRITE = 10
    WATCH_BOTH = 11
    REMOVE_WATCH = 12
    CLEAR = 13
    RUN = 14
    STEP_INTO = 15
    STATUS = 16
    RESET = 17


def _status(data):
    event, ee, iop = data.decode().split()
    fields = event.split(":")
    state = {"reason": fields[0], "cpu": fields[1] if len(fields) > 1 else None,
             "ee": int(ee), "iop": int(iop)}
    if state["reason"] == "watchpoint":
        state.update(address=int(fields[2]), size=int(fields[3]))
    return state


class Session:
    """Use as a context manager. Each step holds a complete player-one pad state."""

    def __init__(self, bios, game=None, runner=RUNNER, *, storage=None, pine_port=None):
        self.bios = Path(bios).resolve(strict=True)
        self.game = Path(game).resolve(strict=True) if game else None
        self.runner = Path(runner).resolve(strict=True)
        self.storage = Path(storage).resolve() if storage is not None else None
        if pine_port is not None and not 1 <= pine_port <= 65535:
            raise ValueError("Invalid PINE port")
        self.pine_port = pine_port
        self._lock = threading.RLock()
        self.process = None
        self.directory = None

    def __enter__(self):
        if self.process is not None and self.process.poll() is None:
            raise RuntimeError("Session already open")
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
            if self.storage:
                self.storage.mkdir(parents=True, exist_ok=True)
                command.extend(["-storage", self.storage])
            if self.pine_port is not None:
                command.extend(["-pine", str(self.pine_port)])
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
        with self._lock:
            return self._step(frames, buttons, left, right)

    def _step(self, frames, buttons, left, right):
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

    def _control(self, command, address=0, count=0, payload=b"", cpu="ee"):
        if cpu not in ("ee", "iop"):
            raise ValueError("cpu must be 'ee' or 'iop'")
        if not 0 <= address <= 0xffffffff or not 0 <= count <= 0xffffffff:
            raise ValueError("Address and count must be unsigned 32-bit integers")
        if len(payload) > 32 * 1024 * 1024:
            raise ValueError("Command payload exceeds 32 MiB")
        header = struct.pack("<HBBIII", 0xffff, command, 1 if cpu == "ee" else 2,
                             address, count, len(payload))
        with self._lock:
            self.process.stdin.write(header)
            self.process.stdin.write(payload)
            self.process.stdin.flush()
            failed, size = struct.unpack("<II", self._read(8))
            if size > 32 * 1024 * 1024:
                raise RuntimeError("Invalid control reply size")
            data = self._read(size)
        if failed:
            raise RuntimeError(data.decode("utf-8", errors="replace"))
        return data

    def _state(self, command, target):
        if isinstance(target, int):
            self._control(command, target)
        else:
            path = Path(target).resolve()
            if path.suffix.lower() != ".p2s":
                raise ValueError("Expected a .p2s file or a slot number")
            if command == _Command.SAVE:
                path.parent.mkdir(parents=True, exist_ok=True)
            self._control(command, payload=str(path).encode("utf-8"))

    def save_state(self, target):
        """Save synchronously to a .p2s file or numbered PCSX2 slot."""
        self._state(_Command.SAVE, target)

    def load_state(self, target):
        """Restore a .p2s file or numbered slot and stay paused."""
        self._state(_Command.LOAD, target)

    def read_memory(self, address, size, cpu="ee"):
        return self._control(_Command.READ, address, size, cpu=cpu)

    def write_memory(self, address, data, cpu="ee"):
        data = memoryview(data).tobytes()
        self._control(_Command.WRITE, address, len(data), data, cpu)

    def get_registers(self, cpu="ee", group="gpr"):
        """Return raw register bits as integers, including full 128-bit EE GPRs."""
        groups = ("gpr", "cp0", "fpr", "fcr", "vu0f", "vu0i", "gs")
        data = self._control(_Command.REGISTERS, groups.index(group.lower()), cpu=cpu)
        registers = {}
        for line in data.decode().splitlines():
            name, value = line.rsplit(" ", 1)
            registers[name.strip()] = int(value, 16)
        return registers

    def disassemble(self, address, count=1, cpu="ee"):
        data = self._control(_Command.DISASSEMBLE, address, count, cpu=cpu)
        return data.decode().splitlines()

    def set_breakpoint(self, address, cpu="ee"):
        self._control(_Command.ADD_BREAKPOINT, address, cpu=cpu)

    def remove_breakpoint(self, address, cpu="ee"):
        self._control(_Command.REMOVE_BREAKPOINT, address, cpu=cpu)

    def set_watchpoint(self, address, size=1, access="write", cpu="ee"):
        commands = {"read": _Command.WATCH_READ, "write": _Command.WATCH_WRITE,
                    "both": _Command.WATCH_BOTH}
        if access not in commands:
            raise ValueError("access must be read, write or both")
        self._control(commands[access], address, size, cpu=cpu)

    def remove_watchpoint(self, address, size=1, cpu="ee"):
        self._control(_Command.REMOVE_WATCH, address, size, cpu=cpu)

    def clear_breakpoints(self):
        """Remove all execution and memory breakpoints on both processors."""
        self._control(_Command.CLEAR)

    def status(self):
        return _status(self._control(_Command.STATUS))

    def run_until_breakpoint(self, max_frames=600):
        """Continue with the last controller state for at most 1–600 frames."""
        return _status(self._control(_Command.RUN, count=max_frames))

    def step_instruction(self, cpu="ee"):
        return _status(self._control(_Command.STEP_INTO, cpu=cpu))

    def trace(self, count, cpu="ee"):
        """Collect executed debugger steps, stopping early on a breakpoint."""
        if cpu not in ("ee", "iop"):
            raise ValueError("cpu must be 'ee' or 'iop'")
        if not 1 <= count <= 4096:
            raise ValueError("Expected 1 to 4096 steps")
        with self._lock:
            state = self.status()
            lines = []
            for _ in range(count):
                lines.extend(self.disassemble(state[cpu], 1, cpu))
                state = self.step_instruction(cpu)
                if state["reason"] != "step":
                    break
            return lines

    def reset(self):
        self._control(_Command.RESET)

    def reboot(self):
        """Restart the runner with the same BIOS, game and storage options."""
        with self._lock:
            self.close()
            self.__enter__()

    def close(self):
        with self._lock:
            self._close()

    def _close(self):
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
            if self.directory:
                self.directory.cleanup()
            self.directory = None

    def __exit__(self, exc_type, exc, traceback):
        self.close()
        if exc_type is None and self.process and self.process.returncode:
            raise RuntimeError(f"Runner exited with status {self.process.returncode}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bios", required=True, type=Path)
    parser.add_argument("--runner", type=Path, default=RUNNER)
    parser.add_argument("--storage", type=Path, help="Persistent memory card and save slot directory")
    parser.add_argument("--pine-port", type=int, help="Enable PINE on this slot")
    parser.add_argument("--frames", type=int, default=300)
    parser.add_argument("--button", action="append", choices=BUTTONS, default=[])
    parser.add_argument("--out", type=Path, required=True, help="New capture directory")
    parser.add_argument("game", nargs="?", type=Path, help="Omit to boot the BIOS")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    with Session(args.bios, args.game, args.runner, storage=args.storage, pine_port=args.pine_port) as session:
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

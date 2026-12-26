#!/usr/bin/env python3
"""Exercise the headless frontend without game files or an active display."""

import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main(executable):
    env = os.environ.copy()
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    env["QT_QPA_PLATFORM"] = "invalid-for-headless-test"

    with tempfile.TemporaryDirectory(prefix="azahar headless ") as tmp:
        root = Path(tmp)
        data = root / "user data"
        game = root / "テスト.3dsx"

        # A minimal 3DSX with one ARM instruction (branch to itself), no relocations.
        header = struct.pack("<4sHH6I", b"3DSX", 32, 8, 0, 0, 4, 4, 4, 0)
        game.write_bytes(header + bytes(24) + struct.pack("<3I", 0xEAFFFFFE, 0, 0))

        def check(code, *args, output=b""):
            proc = subprocess.run(
                [executable, "--headless", "--user-dir", data, *args],
                cwd=root, env=env, capture_output=True, timeout=30,
            )
            if proc.returncode != code or output not in proc.stdout:
                raise RuntimeError(f"{args}: exit {proc.returncode}, "
                                   f"stdout={proc.stdout!r}, stderr={proc.stderr!r}")

            return proc.stdout

        help_text = check(0, "--help", output=b"--frames")
        check(2, "--renderer")
        check(2, "--renderer", "invalid", game)
        check(2)
        check(2, "--windowed", game)
        check(2, game, game)
        for count in ("0", "-1", "1x", "18446744073709551616"):
            check(2, "--frames", count, game)
        check(1, "--frames", "1", "missing.3dsx")
        started = check(0, "--frames", "3", "--unthrottled", game,
                        output=b"Stopped after 3 frames")
        default = b"Vulkan" if b"vulkan (default)" in help_text else b"software"
        if b"Headless emulation started (" + default + b")" not in started:
            raise RuntimeError("Unexpected default renderer")
        for name, label in (("vulkan", b"(Vulkan)"), ("software", b"(software)")):
            if name.encode() in help_text:
                check(0, "--renderer", name, "--frames", "2", game,
                      output=label)
        check(0, "--frames", "1", "--", game, output=b"Stopped after 1 frame")
        if not (data / "log" / "azahar_headless_log.txt").is_file():
            raise RuntimeError("No log in the isolated data directory")
        print("Headless smoke tests passed")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())

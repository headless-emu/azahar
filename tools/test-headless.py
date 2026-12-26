#!/usr/bin/env python3
"""Exercise the headless frontend without game files or an active display."""

import os
import signal
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "dist/scripting"))
from AzaharRPC import AzaharRPC, RequestType


def check_debugger(client):
    regs = client.get_registers(0)
    base = regs["pc"]
    if base != 0x100000 or not regs["pid"]:
        raise RuntimeError(f"Unexpected boot context: {regs}")
    for operation in (lambda: client.get_registers(99),
                      lambda: client.add_breakpoint(0, base + 1),
                      lambda: client.add_watchpoint(regs["sp"] - 1, 4),
                      lambda: client.set_register(0, 15, 0),
                      lambda: client.step_instructions(0, 0)):
        try:
            operation()
        except ValueError:
            continue
        raise RuntimeError("Invalid debugger request accepted")

    client.set_register(0, 5, 0xabc)
    arm = client.add_breakpoint(0, base + 4)
    if client.advance_frames(2) != 0 or client.debug_status()["id"] != arm:
        raise RuntimeError("Failed to stop mid-block at the ARM breakpoint")
    regs = client.get_registers()
    if (regs["pc"], regs["r0"], regs["r5"]) != (base + 4, 1, 0xabc):
        raise RuntimeError("Breakpoint did not stop before the add")
    if client.save_state(1) or client.load_state(1):
        raise RuntimeError("Checkpoint allowed mid-frame")
    client.step_instructions(0)
    if client.get_registers()["r0"] != 2 or client.debug_status()["executed"] != 1:
        raise RuntimeError("Failed to step past the add")
    watch = client.add_watchpoint(regs["sp"] - 4, 4)
    thumb = client.add_breakpoint(0, base + 26)
    if len(client.debug_points()) != 3 or not client.remove_point(arm):
        raise RuntimeError("Point management failed")
    client.step_instructions(0, 3)
    stop = client.debug_status()
    if (stop["reason"], stop["id"], stop["new"], stop["executed"]) != ("watch", watch, 2, 1):
        raise RuntimeError(f"Expected watch after the store: {stop}")
    if (stop["access"], stop["pc"], stop["next_pc"], stop["opcode"]) != (
            "write", base + 8, base + 12, "04 00 0d e5"):
        raise RuntimeError(f"Wrong ARM triggering instruction: {stop}")
    client.advance_frames()
    regs = client.get_registers()
    if client.debug_status()["id"] != thumb or not regs["cpsr"] & 32 or regs["r3"] != 9:
        raise RuntimeError("Thumb breakpoint failed")
    try:
        import capstone
    except ImportError:
        print("Skipping optional Capstone decoding")
    else:
        if (client.disassemble()[0]["mnemonic"] != "adds" or
                client.disassemble(address=base, mode="arm")[0]["mnemonic"] != "mov"):
            raise RuntimeError("Incorrect ARM or Thumb decoding")
    client.step_instructions()
    if client.get_registers()["r3"] != 10:
        raise RuntimeError("Thumb step failed")
    addr = regs["sp"] - 4

    def transfer(offset, access, width, value, point):
        if client.advance_frames() != 0:
            raise RuntimeError("Watch did not stop before the next frame")
        hit = client.debug_status()
        actual = (hit["reason"], hit["id"], hit["pc"], hit["next_pc"], hit["access"],
                  hit["address"], hit["size"], hit["value"], hit["mode"], hit["pid"])
        expected = ("watch", point, base + offset, base + offset + 2, access,
                    addr, width, value, "thumb", regs["pid"])
        if actual != expected or client.get_registers()["pc"] != hit["next_pc"]:
            raise RuntimeError(f"Wrong memory transfer: {hit}, expected {expected}")
        if hit["opcode"] != client.debug_read(base + offset, 2).hex(" "):
            raise RuntimeError("Wrong instruction bytes")
        return hit

    same = transfer(28, "write", 4, 2, watch)
    if same["old"] != 2 or same["new"] != 2:
        raise RuntimeError("Same-value store did not trigger")
    transfer(30, "read", 4, 2, watch)
    if client.get_registers()["r4"] != 2:
        raise RuntimeError("Watch interrupted a load before it completed")
    transfer(32, "write", 1, 10, watch)
    transfer(34, "write", 1, 2, watch)
    client.remove_point(watch)

    # Ignore the following read. Watch the high byte of a wider store instead.
    write = client.add_watchpoint(addr + 3, 1, access="write")
    transfer(38, "write", 4, 2, write)
    client.remove_point(write)
    read = client.add_watchpoint(addr, 2, access="read")
    client.debug_read(addr, 4)
    transfer(40, "read", 4, 2, read)
    client.remove_point(read)

    # Pausing after an exclusive read must preserve the reservation. Only the
    # first STREX succeeds. The failed attempt must not trigger a write stop.
    atomic = client.add_watchpoint(addr, access="rw")
    for offset, kind, value in ((48, "read", 2), (56, "write", 3), (64, "read", 3)):
        client.advance_frames()
        hit = client.debug_status()
        if (hit.get("id"), hit.get("pc"), hit.get("access"), hit.get("value")) != (
                atomic, base + offset, kind, value):
            raise RuntimeError(f"Unexpected exclusive sequence at offset {offset}: {hit}")
    client.remove_point(atomic)
    client.add_watchpoint(addr, access="read")
    client.advance_frames()
    hit = client.debug_status()
    if (hit.get("pc"), hit.get("next_pc"), client.get_registers()["pc"]) != (
            base + 76, base + 84, base + 84):
        raise RuntimeError(f"Wrong PC after pop into PC: {hit}")
    loop = client.add_breakpoint(0, base + 84)
    if client.finish_frame() != 1 or client.finish_frame() != 1:
        raise RuntimeError("Finishing consumed an unexpected number of frames")
    if client.advance_frames() != 1 or client.debug_status()["id"] != loop:
        raise RuntimeError("Finish failed to preserve points")
    if client.clear_points() != 3 or client.debug_points():
        raise RuntimeError("Failed to clear points")


def check_cached_watches(client):
    # The loop is already cached without watches. Arm it, run without a hit,
    # then change the watched ranges while reusing the instrumented blocks.
    base = 0x100000
    sp = client.get_registers(0)["sp"]
    fetch = client.add_watchpoint(base + 84, access="read")
    if client.advance_frames() != 9:
        raise RuntimeError("Instruction fetch triggered a data watch")
    # The frame boundary can fall between the store and load. Arm the read
    # only after observing a complete store.
    for access, address, offset, reg in (("write", sp - 8, 92, "r5"), ("read", sp - 4, 96, "r6")):
        point = client.add_watchpoint(address, access=access)
        if access == "write":
            client.remove_point(fetch)
        client.advance_frames()
        hit = client.debug_status()
        regs = client.get_registers(0)
        pc = base + offset
        if (hit.get("id"), hit.get("pc"), hit.get("next_pc"), hit.get("value"),
                regs["pc"]) != (point, pc, pc + 4, regs[reg], pc + 4):
            raise RuntimeError(f"Wrong cached transfer or resume PC: {hit}")
        if access == "write":
            if client.debug_read(sp - 8, 8) != struct.pack("<II", regs["r5"], regs["r6"]):
                raise RuntimeError("Stopped before the second store completed")
        elif (regs["r7"], regs["r8"]) != (regs["r5"], regs["r6"]):
            raise RuntimeError("Stopped before both loads completed")
    client.clear_points()


def check_stepping(executable, root, data, game, env, renderer):
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    log = root / "stepping.log"
    with log.open("wb") as output:
        proc = subprocess.Popen(
            [executable, "--headless", "--renderer", renderer, "--user-dir", data,
             "--rpc", "--start-paused", game], cwd=root, env=env, stdout=output,
            stderr=subprocess.STDOUT, creationflags=flags,
        )
    client = AzaharRPC(timeout=10)
    try:
        deadline = time.monotonic() + 30
        while b"Headless emulation started" not in log.read_bytes():
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError(f"Stepping startup failed: {log.read_bytes()!r}")
            time.sleep(0.05)

        if client.get_frame() != 0 or not client.process_list():
            raise RuntimeError("Expected a loaded guest at frame zero")
        for args in ((60001, 0), (1, 1)):
            if client._request(RequestType.StepFrames, struct.pack("<II", *args), resend=False):
                raise RuntimeError(f"Invalid step accepted: {args}")
        check_debugger(client)
        client.set_input(buttons=("A",), touch=(50, 80), circle_pad=(-100, 25))
        if client.advance_frames(7) != 8:
            raise RuntimeError("Multi-frame step failed")
        client.set_input()
        time.sleep(0.1)
        first = client.screenshot(1)
        if first != client.screenshot(1) or client.get_frame() != 8:
            raise RuntimeError("Capture or idle time changed the paused frame")
        check_cached_watches(client)
        if client.advance_frames() != 10:
            raise RuntimeError("Step after capture failed")
        proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
        if proc.wait(timeout=15) or b"Stopped after 10 frames" not in log.read_bytes():
            raise RuntimeError(f"Unexpected shutdown: {log.read_bytes()!r}")
    finally:
        client.socket.close()
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main(executable):
    env = os.environ.copy()
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    env["QT_QPA_PLATFORM"] = "invalid-for-headless-test"

    with tempfile.TemporaryDirectory(prefix="azahar headless ") as tmp:
        root = Path(tmp)
        data = root / "user data"
        game = root / "テスト.3dsx"

        # ARM sets [sp-4] to 2, points r1 at it and switches to Thumb.
        # Thumb repeats the store, loads it, changes/restores the low byte, then
        # alternates loads and stores at the same address and returns to ARM.
        # LDREX, ADD, STREX, STREX, LDR, then push/pop a branch target and loop.
        # The final loop increments r5, sets r6 to r5+1 and transfers both
        # registers via STMDB/LDMDB without changing sp.
        code = struct.pack("<6I12H14I", 0xE3A00001, 0xE2800001, 0xE50D0004, 0xE24D1004,
                           0xE28F2001, 0xE12FFF12, 0x2309, 0x3301, 0x6008, 0x680C,
                           0x700B, 0x7008, 0x680C, 0x6008, 0x680C, 0x46C0, 0x4778, 0x46C0,
                           0xE1912F9F, 0xE2822001, 0xE1813F92, 0xE1813F92, 0xE5914000,
                           0xE28F0008, 0xE52D0004, 0xE49DF004, 0xE3A01077,
                           0xE2855001, 0xE2856001, 0xE90D0060, 0xE91D0180, 0xEAFFFFFA)
        header = struct.pack("<4sHH6I", b"3DSX", 32, 8, 0, 0, len(code), 4, 4, 0)
        game.write_bytes(header + bytes(24) + code + bytes(8))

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
        check(2, "--start-paused", game)
        check(2, "--rpc", "--start-paused", "--frames", "1", game)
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
                if b"--start-paused" in help_text:
                    check_stepping(executable, root, data, game, env, name)
        check(0, "--frames", "1", "--", game, output=b"Stopped after 1 frame")
        if not (data / "log" / "azahar_headless_log.txt").is_file():
            raise RuntimeError("No log in the isolated data directory")
        print("Headless smoke tests passed")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())

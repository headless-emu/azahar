# Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
# Licensed under GPLv2 or any later version
# Refer to the license.txt file included.

import struct
import random
import enum
import socket

CURRENT_REQUEST_VERSION = 2
MAX_REQUEST_DATA_SIZE = 32 * 1024
HEADER_SIZE = 0x10
MAX_PACKET_SIZE = MAX_REQUEST_DATA_SIZE + HEADER_SIZE

class RequestType(enum.IntEnum):
    ReadMemory = 1,
    WriteMemory = 2,
    ProcessList = 3,
    SetGetProcess = 4,
    TakeScreenshot = 5,
    ReadScreenshot = 6,
    GetPerfStats = 7,
    SetFreeCam = 8,
    SaveState = 9,
    LoadState = 10,
    SetInput = 11,
    StepFrames = 12,
    Debug = 13,


class DebugOp(enum.IntEnum):
    Registers = 0
    SetRegister = 1
    Break = 2
    Watch = 3
    Points = 4
    Delete = 5
    Clear = 6
    Step = 7
    Finish = 8
    Status = 9
    Read = 10
    WatchInfo = 11

class ScreenshotResult(enum.IntEnum):
    Success = 0,
    Unsupported = 1,
    Busy = 2,
    Timeout = 3,
    EncodeFailed = 4,
    InvalidArgument = 5,

SCREENSHOT_FLAG_SECONDARY_WINDOW = 1 << 0
SCREENSHOT_FLAG_RAW_RGB = 1 << 1

PERF_STATS_FIELDS = ("system_fps", "game_fps", "time_vblank_interval", "time_hle_svc",
                     "time_hle_ipc", "time_gpu", "time_swap", "time_remaining",
                     "emulation_speed", "artic_transmitted", "artic_events")

# HID pad bits for set_input
BUTTONS = {"A": 1 << 0, "B": 1 << 1, "SELECT": 1 << 2, "START": 1 << 3, "RIGHT": 1 << 4,
           "LEFT": 1 << 5, "UP": 1 << 6, "DOWN": 1 << 7, "R": 1 << 8, "L": 1 << 9,
           "X": 1 << 10, "Y": 1 << 11, "ZL": 1 << 14, "ZR": 1 << 15}
INPUT_FLAG_HOME = 1 << 0
INPUT_FLAG_POWER = 1 << 1
INPUT_FLAG_TOUCH = 1 << 2
INPUT_FLAG_CIRCLE_PAD = 1 << 3
CIRCLE_PAD_MAX = 0x9A

CITRA_PORT = 45987

class AzaharRPC:
    def __init__(self, address="127.0.0.1", port=CITRA_PORT, timeout=None, retries=3):
        """
        UDP may drop packets, and a lost request or reply would block forever.
        When connecting over a network, pass a timeout (in seconds) and requests are
        resent up to retries times. Screenshot and frame advance requests are never resent.
        """
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.timeout = timeout
        self.retries = retries
        # Adjust socket buffer sizes to the max packet size
        for option in (socket.SO_SNDBUF, socket.SO_RCVBUF):
            if self.socket.getsockopt(socket.SOL_SOCKET, option) < MAX_PACKET_SIZE * 2:
                self.socket.setsockopt(socket.SOL_SOCKET, option, MAX_PACKET_SIZE * 2)
        self.address = address
        self.port = port
        self.max_data_size = MAX_REQUEST_DATA_SIZE

    def is_connected(self):
        return self.socket is not None

    def _generate_header(self, request_type, data_size):
        request_id = random.getrandbits(32)
        return (struct.pack("IIII", CURRENT_REQUEST_VERSION, request_id, request_type, data_size), request_id)

    def _read_and_validate_header(self, raw_reply, expected_id, expected_type):
        reply_version, reply_id, reply_type, reply_data_size = struct.unpack("IIII", raw_reply[:HEADER_SIZE])
        if (CURRENT_REQUEST_VERSION == reply_version and
            expected_id == reply_id and
            expected_type == reply_type and
            reply_data_size == len(raw_reply[HEADER_SIZE:])):
            return raw_reply[HEADER_SIZE:]
        return None

    def _request(self, request_type, request_data, timeout=None, resend=True):
        # Sends a request and returns the reply data, which is empty if the request failed.
        timeout = self.timeout if (timeout is None) else timeout
        attempts = self.retries + 1 if (timeout is not None and resend) else 1
        request, request_id = self._generate_header(request_type, len(request_data))
        self.socket.settimeout(timeout)
        for _ in range(attempts):
            self.socket.sendto(request + request_data, (self.address, self.port))
            try:
                while True:
                    raw_reply = self.socket.recv(MAX_PACKET_SIZE)
                    reply_data = self._read_and_validate_header(raw_reply, request_id, request_type)
                    if reply_data is not None:
                        return reply_data
            except socket.timeout:
                continue
        raise TimeoutError("No reply from the server after {} attempts".format(attempts))

    def process_list(self):
        processes = {}
        read_processes = 0
        while True:
            reply_data = self._request(RequestType.ProcessList,
                                       struct.pack("II", read_processes, 0x7FFFFFFF))
            if not reply_data:
                break
            read_count = struct.unpack("I", reply_data[0:4])[0]
            reply_data = reply_data[4:]
            if read_count == 0:
                break
            read_processes += read_count
            for i in range(read_count):
                proc_data = reply_data[i * 0x14 : (i + 1) * 0x14]
                proc_id, title_id, proc_name = struct.unpack("<IQ8s", proc_data)
                proc_name = proc_name.rstrip(b"\x00").decode("ascii")
                processes[proc_id] = (title_id, proc_name)
        return processes

    def get_process(self):
        reply_data = self._request(RequestType.SetGetProcess, struct.pack("II", 0, 0))
        if reply_data:
            return struct.unpack("I", reply_data)[0]
        else:
            return None

    def set_process(self, process_id):
        self._request(RequestType.SetGetProcess, struct.pack("II", 1, process_id))

    def read_memory(self, read_address, read_size):
        """
        >>> c.read_memory(0x100000, 4)
        b'\\x07\\x00\\x00\\xeb'
        """
        result = bytearray()
        while read_size > 0:
            temp_read_size = min(read_size, self.max_data_size)
            reply_data = self._request(RequestType.ReadMemory,
                                       struct.pack("II", read_address, temp_read_size))
            if reply_data:
                result += reply_data
                read_size -= len(reply_data)
                read_address += len(reply_data)
            else:
                return None

        return bytes(result)

    def write_memory(self, write_address, write_contents):
        """
        >>> c.write_memory(0x100000, b"\\xff\\xff\\xff\\xff")
        True
        >>> c.read_memory(0x100000, 4)
        b'\\xff\\xff\\xff\\xff'
        >>> c.write_memory(0x100000, b"\\x07\\x00\\x00\\xeb")
        True
        >>> c.read_memory(0x100000, 4)
        b'\\x07\\x00\\x00\\xeb'
        """
        write_size = len(write_contents)
        while write_size > 0:
            temp_write_size = min(write_size, self.max_data_size - 8)
            request_data = struct.pack("II", write_address, temp_write_size)
            request_data += write_contents[:temp_write_size]
            reply_data = self._request(RequestType.WriteMemory, request_data)

            if None != reply_data:
                write_address += temp_write_size
                write_size -= temp_write_size
                write_contents = write_contents[temp_write_size:]
            else:
                return False
        return True

    def _take_screenshot(self, res_scale, flags):
        # Do not resend, as a missed reply would return busy, instead wait long enough
        # for the server to time out.
        reply_timeout = None if self.timeout is None else max(self.timeout, 30)
        reply_data = self._request(RequestType.TakeScreenshot, struct.pack("II", res_scale, flags),
                                   timeout=reply_timeout, resend=False)
        if not reply_data:
            return None

        result, width, height, data_size = struct.unpack("IIII", reply_data[:16])
        if result != ScreenshotResult.Success:
            raise RuntimeError("Screenshot failed: {}".format(ScreenshotResult(result).name))

        chunks = []
        received = 0
        while received < data_size:
            temp_read_size = min(data_size - received, self.max_data_size)
            reply_data = self._request(RequestType.ReadScreenshot,
                                       struct.pack("II", received, temp_read_size))
            if not reply_data:
                return None
            chunks.append(reply_data)
            received += len(reply_data)

        return width, height, b"".join(chunks)

    def screenshot(self, res_scale=0, secondary_window=False):
        """
        Captures the current frame in stepped mode, otherwise the next frame, as a PNG.
        res_scale == 0 uses the current internal resolution.
        Raises RuntimeError on error.

        >>> c.screenshot()[:8]
        b'\\x89PNG\\r\\n\\x1a\\n'
        """
        flags = SCREENSHOT_FLAG_SECONDARY_WINDOW if secondary_window else 0
        result = self._take_screenshot(res_scale, flags)
        if result is None:
            raise RuntimeError("Screenshot request failed")
        return result[2]

    def screenshot_raw(self, res_scale=0, secondary_window=False):
        """
        Like screenshot(), but returns (width, height, data) with data holding
        the raw RGB888 pixels. Skips PNG encoding on the server side, which is
        is much faster than the extra data to transfer when connected locally.

        >>> width, height, data = c.screenshot_raw()
        >>> len(data) == width * height * 3
        True
        """
        flags = SCREENSHOT_FLAG_RAW_RGB
        if secondary_window:
            flags |= SCREENSHOT_FLAG_SECONDARY_WINDOW
        return self._take_screenshot(res_scale, flags)

    def save_screenshot(self, path, res_scale=0, secondary_window=False):
        """
        Captures the next rendered frame and saves it as a PNG file at path.
        Raises RuntimeError on error.

        >>> import os, tempfile
        >>> tmp = tempfile.TemporaryDirectory()
        >>> path = os.path.join(tmp.name, "screenshot.png")
        >>> c.save_screenshot(path)
        True
        >>> with open(path, "rb") as f:
        ...     f.read(8)
        b'\\x89PNG\\r\\n\\x1a\\n'
        >>> tmp.cleanup()
        """
        png = self.screenshot(res_scale, secondary_window)
        if png is None:
            return False
        with open(path, "wb") as f:
            f.write(png)
        return True

    def perf_stats(self, reset=False):
        """
        Returns the emulator performance statistics as a dict, or None if not available.
        By default returns the stats last computed by the frontend (Qt and Android refresh
        them every few seconds). With reset=True, computes the stats since the previous
        reset and starts a new interval (makes the frontend's own display skip that interval).
        
        >>> sorted(c.perf_stats().keys()) == sorted(PERF_STATS_FIELDS)
        True
        """
        reply_data = self._request(RequestType.GetPerfStats, struct.pack("II", 1 if reset else 0, 0))
        if len(reply_data) < 0x54:
            return None
        return dict(zip(PERF_STATS_FIELDS, struct.unpack("<10dI", reply_data[:0x54])))

    def _save_load_state(self, request_type, slot):
        timeout = 20.0 if self.timeout is None else max(self.timeout, 20.0)
        reply_data = self._request(request_type, struct.pack("II", slot, 0), timeout, resend=False)
        return len(reply_data) >= 4 and struct.unpack("I", reply_data[:4])[0] != 0

    def save_state(self, slot):
        """
        Requests a savestate in the given slot (0 to 10, slot 0 is hidden in the Qt menus).
        Returns True if the request was accepted. The state is written shortly after the reply,
        on the emulation thread.
        """
        return self._save_load_state(RequestType.SaveState, slot)

    def load_state(self, slot):
        """
        Requests loading the savestate in the given slot (0 to 10). Returns True if the request
        was accepted. Loading restarts the RPC server, so requests sent right after may need to
        be retried.
        """
        return self._save_load_state(RequestType.LoadState, slot)

    def _step_frames(self, count, timeout=None):
        reply = self._request(RequestType.StepFrames, struct.pack("<II", count, 0),
                              timeout=timeout, resend=False)
        if len(reply) != 8:
            raise RuntimeError("Frame stepping requires --headless --rpc --start-paused")
        return struct.unpack("<Q", reply)[0]

    def get_frame(self):
        """Return the session display frame count, which does not rewind on a state load."""
        return self._step_frames(0)

    def advance_frames(self, count=1, timeout=None):
        """Run count display frames with the current input and return the new paused count.

        A debugger point can stop the run early. Check debug_status() for the reason.
        Use --headless --rpc --start-paused. Set timeout in seconds for long runs.
        On timeout, query get_frame() before deciding whether to advance again.
        """
        if not isinstance(count, int) or not 1 <= count <= 60000:
            raise ValueError("Expected 1..60000 frames")
        return self._step_frames(count, timeout)

    def _debug(self, op, a=0, b=0, c=0, timeout=None, *, flags=0):
        if any(not isinstance(x, int) or not 0 <= x <= 0xffffffff for x in (a, b, c)):
            raise ValueError("Expected unsigned 32-bit debug arguments")
        result = self._request(RequestType.Debug, struct.pack("<5I", op, a, b, c, flags),
                               timeout=timeout, resend=False)
        if not result:
            raise ValueError(f"{op.name} rejected. Check stepped build, core, mapping and arguments")
        return result

    def debug_status(self):
        """For a watch, pc identifies the accessing instruction and next_pc is the resume PC."""
        fields = ("reason", "core", "pc", "id", "old", "new", "executed", "partial", "cores")
        status = dict(zip(fields, struct.unpack("<9I", self._debug(DebugOp.Status))))
        status["reason"] = ("frame", "break", "watch", "step", "limit", "unmapped")[status["reason"]]
        status["partial"] = bool(status["partial"])
        if status["reason"] == "watch":
            info = self._debug(DebugOp.WatchInfo)
            pid, tid, access, addr, size, lo, hi, thumb, opcode, resume = struct.unpack("<10I", info)
            mode = "thumb" if thumb else "arm"
            length = 2 if thumb and (opcode & 0xf800) < 0xe800 else 4
            raw = opcode.to_bytes(4, "little")[:length]
            status.update(pid=pid, tid=tid, access={1: "read", 2: "write"}[access],
                          address=addr, size=size, value=lo | (hi << 32), next_pc=resume,
                          mode=mode, opcode=raw.hex(" "), instruction=None)
            try:
                lines = self._decode(raw, status["pc"], mode, 1)
            except ImportError:
                lines = []
            if lines:
                status["instruction"] = (lines[0]["mnemonic"] + " " + lines[0]["operands"]).strip()
        return status

    def get_registers(self, core=0):
        """Inspect the current ARM11 context. Idle cores can contain stale registers."""
        values = struct.unpack("<20I", self._debug(DebugOp.Registers, core))
        regs = {f"r{i}": v for i, v in enumerate(values[3:19])}
        regs.update(pid=values[0], tid=values[1], state=("idle", "running", "ready")[values[2]],
                    cpsr=values[19], pc=values[18], sp=values[16], lr=values[17])
        return regs

    def set_register(self, core, index, value):
        """Write r0 through r14 on a running core or its ready boot thread."""
        self._debug(DebugOp.SetRegister, core, index, value)

    def add_breakpoint(self, core, address):
        """Stop before a PC on one core. Supply an even address for Thumb."""
        return struct.unpack("<I", self._debug(DebugOp.Break, core, address))[0]

    def add_watchpoint(self, address, size=4, pid=None, access="rw"):
        """Stop after the first overlapping ARM11 data access (read, write, or rw)."""
        mask = {"r": 1, "read": 1, "w": 2, "write": 2, "rw": 3}.get(access.lower())
        if mask is None:
            raise ValueError("Watch access must be read, write or rw")
        data = self._debug(DebugOp.Watch, self._debug_pid(pid), address, size, flags=mask)
        return struct.unpack("<I", data)[0]

    def debug_points(self):
        data = self._debug(DebugOp.Points)
        count, = struct.unpack_from("<I", data)
        points = []
        for i in range(count):
            key, addr, owner, size, value = struct.unpack_from("<5I", data, 4 + 20*i)
            point = dict(id=key, address=addr, kind="watch" if size else "break")
            if size:
                point.update(pid=owner, size=size, access={1: "read", 2: "write", 3: "rw"}[value])
            else:
                point.update(core=owner)
            points.append(point)
        return points

    def remove_point(self, point_id):
        return bool(struct.unpack("<I", self._debug(DebugOp.Delete, point_id))[0])

    def clear_points(self):
        return struct.unpack("<I", self._debug(DebugOp.Clear))[0]

    def step_instructions(self, core=0, count=1, timeout=None):
        """Step up to count instructions or 60 frames. Check debug_status() for executed."""
        data = self._debug(DebugOp.Step, core, count, timeout=timeout)
        return struct.unpack("<Q", data)[0]

    def finish_frame(self, timeout=None):
        """Complete a partial frame ignoring points. At a frame boundary this is a no-op."""
        return struct.unpack("<Q", self._debug(DebugOp.Finish, timeout=timeout))[0]

    def _debug_pid(self, pid):
        if pid is not None:
            return pid
        processes = self.process_list()
        if len(processes) != 1:
            raise ValueError("Specify a guest PID from process_list()")
        return next(iter(processes))

    def debug_read(self, address, size, pid=None):
        """Read 1..256 mapped guest bytes without changing the selected RPC process."""
        data = self._debug(DebugOp.Read, self._debug_pid(pid), address, size)
        if len(data) != size:
            raise ValueError("Read crosses an unmapped guest page")
        return data

    def disassemble(self, core=0, count=1, address=None, mode=None, pid=None):
        """Decode up to 32 ARM or Thumb instructions from mapped guest code with Capstone."""
        if not 1 <= count <= 32 or mode not in (None, "arm", "thumb"):
            raise ValueError("Expected 1..32 instructions and arm or thumb")
        regs = self.get_registers(core)
        if address is None:
            if regs["state"] == "idle":
                raise ValueError("Idle core. Supply an explicit code address or select a running core")
            address = regs["pc"]
        if mode is None:
            mode = "thumb" if regs["cpsr"] & 0x20 else "arm"
        if address % (2 if mode == "thumb" else 4):
            raise ValueError(f"Misaligned {mode} address")
        if pid is None and regs["pid"]:
            pid = regs["pid"]
        data = self._debug(DebugOp.Read, self._debug_pid(pid), address, count * 4)
        try:
            lines = self._decode(data, address, mode, count)
        except ImportError as exc:
            raise RuntimeError("Install Python capstone for ARM and Thumb disassembly") from exc
        if not lines:
            raise ValueError("No complete instruction decoded at that address")
        return lines

    @staticmethod
    def _decode(data, address, mode, count):
        import capstone as cs
        decoder = cs.Cs(cs.CS_ARCH_ARM, cs.CS_MODE_THUMB if mode == "thumb" else cs.CS_MODE_ARM)
        return [dict(address=ins.address, bytes=bytes(ins.bytes), mnemonic=ins.mnemonic,
                     operands=ins.op_str, mode=mode) for ins in decoder.disasm(data, address, count)]

    def set_input(self, buttons=(), home=False, power=False, touch=None, circle_pad=None):
        """
        Sets input that the emulator applies, combined with its configured
        input devices. buttons is a tuple of names from BUTTONS, touch an (x, y)
        position of the bottom screen in pixels (320x240), circle_pad an (x, y) position in
        raw HID units (-CIRCLE_PAD_MAX to CIRCLE_PAD_MAX). With no arguments, releases everything.
        The input is held, so to clear it call set_input with no argument.

        >>> c.set_input()
        """
        mask = 0
        for name in buttons:
            mask |= BUTTONS[name.upper()]
        flags = 0
        if home:
            flags |= INPUT_FLAG_HOME
        if power:
            flags |= INPUT_FLAG_POWER
        touch_x = touch_y = 0
        if touch is not None:
            flags |= INPUT_FLAG_TOUCH
            touch_x, touch_y = touch
        circle_x = circle_y = 0
        if circle_pad is not None:
            flags |= INPUT_FLAG_CIRCLE_PAD
            circle_x, circle_y = circle_pad
        self._request(RequestType.SetInput,
                      struct.pack("<IIHHhh", mask, flags, touch_x, touch_y, circle_x, circle_y))

if "__main__" == __name__:
    import doctest
    doctest.testmod(extraglobs={'c': AzaharRPC()})

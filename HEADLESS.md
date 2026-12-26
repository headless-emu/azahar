# Headless Azahar

Run a local title from PowerShell without a display, Qt application, speakers or microphone. The default renderer is Vulkan. It runs guest GPU commands on the selected device without a host window, surface or swapchain.

~~~powershell
$azahar = ".\build-headless\bin\Release\azahar.exe"
& $azahar --headless --help
& $azahar --headless --frames 600 --unthrottled --user-dir ".\build-headless\test-data" "D:\games\example.cxi"
~~~

Omit `--frames` for continuous operation. Press Ctrl+C to stop and flush saves. Windows console process groups can also use Ctrl+Break. A Windows console build can be launched with the process creation flag `CREATE_NO_WINDOW` for a background job.

| Option | Effect |
| --- | --- |
| `--renderer NAME` | Select `vulkan` or `software`. Use `--renderer software` on a machine without a working Vulkan driver. |
| `--frames N` | Stop after N emulated display refreshes, including startup and repeated images. N must be a positive integer. |
| `--unthrottled` | Disable the host speed limit. The default is 100%. |
| `--user-dir PATH` | Use an isolated data root for NAND, SD card, saves and logs. The directory is created if needed. |
| `--rpc` | Start the scripting server on IPv4 loopback port 45987 over UDP when built with scripting. Disabled by default. |
| `--start-paused` | Wait at frame zero and run only requested frames, without speed limiting. Requires `--rpc` and `ENABLE_SCRIPTING_SYNC`. Incompatible with `--frames`. |
| `--` | Treat the remaining argument as a file path, even if it starts with a dash. |

The frontend uses core defaults, deterministic scheduling for asynchronous operations and default applet handlers. It does not load Qt preferences or poll physical controllers. The startup message reports the active renderer. A Vulkan initialization error stops the run with code 1. The frontend never switches to software silently. Desktop launch options such as `--fullscreen` and `--dump-video` are unsupported here.

Without `--user-dir`, Azahar uses its usual data path, including an existing portable `user` directory beside the executable on Windows. Give independent sessions separate data directories. The log is `log/azahar_headless_log.txt` under the selected root. Exit codes are 0 for a normal stop, 1 for a launch or emulation failure and 2 for invalid arguments.

## Scripting

~~~powershell
& $azahar --headless --rpc --user-dir ".\build-headless\automation" "D:\games\example.cxi"
~~~

After the startup message, use the bundled client from the repository root in another process.

~~~python
import sys
import time
sys.path.insert(0, "dist/scripting")
from AzaharRPC import AzaharRPC

client = AzaharRPC(timeout=5)
print(client.process_list())
client.save_screenshot("screens.png")
client.set_input(buttons=("A",))
time.sleep(0.15)
client.set_input()
~~~

Capture combines both screens in a single 400×480 image at native scale. Both renderers compose the display image only on request. Vulkan uses an offscreen framebuffer for capture. Secondary-window capture is unavailable. Only one local server can use the port at once. Other local processes can control the guest when RPC is enabled.

### Frame stepping

Add `--start-paused` to the RPC command above. Ordinary `--rpc` sessions keep running continuously. In a stepped session the core waits between commands and serves captures, input, memory and state requests without advancing the guest.

```python
from AzaharRPC import AzaharRPC

client = AzaharRPC(timeout=10)
print(client.get_frame())                  # 0
print(client.advance_frames(180))          # 180
client.set_input(buttons=("A",))
try:
    print(client.advance_frames(2))        # 182
finally:
    client.set_input()
print(client.advance_frames())             # 183, one neutral frame
client.save_screenshot("paused.png")       # still 183
```

Count emulated display refreshes, including repeated images. Input remains set until released. A release takes no frames. Advance at least one neutral frame between taps. The session count stays cumulative across checkpoint loads. Save and load requests can be rejected while guest I/O is pending. Advance one frame and retry. As in continuous mode, loading a state restarts RPC. Wait for reconnection before issuing more commands.

RPC v2 request `StepFrames` (12) carries a little-endian 32-bit count and a reserved 32-bit zero. Use zero to query or 1 through 60000 to advance. The reply is the 64-bit completed count after the last requested frame. An empty reply indicates rejection. Frame steps are never automatically resent. For a long run pass `timeout=90` to `advance_frames` or split the run. If a reply is lost, check `get_frame()` before continuing.

### ARM11 debugging

Use the same `--headless --rpc --start-paused` command. Register inspection, instruction stepping and points run on the emulation thread. The Python client uses Capstone 5 to decode ARM and Thumb instructions. Install it for decoding with `python -m pip install "capstone>=5,<6"`.

```python
from AzaharRPC import AzaharRPC

client = AzaharRPC(timeout=30)
regs = client.get_registers(0)
print(regs)
print(client.disassemble(0, count=5))
point = client.add_breakpoint(0, regs["pc"])
client.advance_frames(10)
print(client.debug_status())
client.step_instructions(0, 1)
print(client.get_registers(0))
client.remove_point(point)
client.finish_frame()
```

Use `debug_status()["cores"]` for the core count. At boot, `get_registers` can report the ready thread before dispatch. Idle core registers may be stale. `set_register(core, index, value)` accepts r0 through r14 on an active context. For disassembly away from PC use `disassemble(core, count, address, mode, pid)` with `arm` or `thumb` and a guest PID if needed. `debug_read(address, size, pid)` checks the mapping for 1 to 256 bytes.

Execution breakpoints match the virtual PC on one core before execution. Use `debug_points()`, `remove_point(id)` and `clear_points()` to manage up to 64 points.

#### Memory access watchpoints

```python
watch = client.add_watchpoint(0x0FFFFFFC, size=4, access="write")
try:
    client.advance_frames(5)
    hit = client.debug_status()
    if hit["reason"] == "watch" and hit["id"] == watch:
        print(hex(hit["pc"]), hit["mode"], hit["opcode"], hit["instruction"])
        print(hit["access"], hex(hit["address"]), hit["size"], hex(hit["value"]))
        print("Resume at", hex(hit["next_pc"]))
finally:
    client.remove_point(watch)
```

Use a mapped guest virtual address, a naturally aligned size of 1, 2 or 4 bytes, and `access="read"`, `"write"` or `"rw"` (default). Supply `pid=` when several guest processes are present. Any overlap triggers, including same-value stores and successful exclusive writes. Dynarmic runs linked JIT blocks and checks for a stop at the end of each memory instruction. Accesses to watched pages use callbacks, so a frequently accessed page can slow emulation even when the exact range is rarely touched. Adding the first watch or removing the last one clears the JIT cache. Instruction fetches, debugger memory operations, HLE services and DMA are excluded.

The CPU finishes the instruction and stops before executing its successor. `pc` identifies the triggering instruction. `next_pc` is the resume address. The report includes the guest `pid`, `tid`, `mode`, captured instruction bytes in `opcode` and Capstone text in `instruction` when available. Transfer fields `address`, `size` and `value` describe the first matching access in a multi-transfer instruction. `old` and `new` refer to the watched range for that transfer. A missing mapping produces an `unmapped` stop.

Frame and instruction requests can stop early. Inspect `debug_status()` for `reason`, `core`, `pc`, point `id`, `old`, `new`, `executed` instruction count and `partial`. Instruction steps are bounded by 100000 instructions and 60 frames. A `limit` stop can indicate an idle core. A partial stop requires `finish_frame()` before a checkpoint. This ignores points for the remainder of the frame. Points persist across loads within the session. The v2 `Debug` request (13) uses five little-endian 32-bit words, with the operation followed by three arguments and a flags word. Watch uses flags 1 for read, 2 for write and 3 or 0 for both. `WatchInfo` (11) supplies the details for the last watch stop. See `DebugOp` in `dist/scripting/AzaharRPC.py` for the client methods.

## Build and verify

The desktop executable accepts `--headless` when built with `ENABLE_HEADLESS` and at least one of `ENABLE_VULKAN` or `ENABLE_SOFTWARE_RENDERER`. All three default to on for desktop builds. Software-only builds default to software. The standalone console build below also accepts a game path directly. Use a C++20 toolchain, CMake and Ninja. On Windows run from a Visual Studio x64 developer shell.

~~~sh
git submodule update --init --recursive
cmake -S . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_HEADLESS=ON -DENABLE_QT=OFF -DENABLE_QT_TRANSLATION=OFF -DENABLE_SOFTWARE_RENDERER=ON -DENABLE_OPENGL=OFF -DENABLE_VULKAN=ON -DENABLE_SDL2=OFF -DENABLE_CUBEB=OFF -DENABLE_OPENAL=OFF -DENABLE_LIBUSB=OFF -DENABLE_ROOM=OFF -DENABLE_WEB_SERVICE=OFF -DENABLE_TESTS=OFF
cmake --build build-headless --target citra_meta
python tools/test-headless.py build-headless/bin/Release/azahar.exe
~~~

For CMake 4, pass `"-DCMAKE_POLICY_VERSION_MINIMUM=3.5"` during configuration for bundled dependencies. On Linux omit the `.exe` suffix. The Python smoke test creates a tiny ARM and Thumb test 3DSX and temporary data directories. With synchronous scripting it also checks debugger stops, paused stepping and captures on each renderer, requiring a free UDP port 45987. It tests each compiled headless renderer and needs a working Vulkan driver when Vulkan is enabled. No game dump or display server is required.

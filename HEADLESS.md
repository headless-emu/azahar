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

## Build and verify

The desktop executable accepts `--headless` when built with `ENABLE_HEADLESS` and at least one of `ENABLE_VULKAN` or `ENABLE_SOFTWARE_RENDERER`. All three default to on for desktop builds. Software-only builds default to software. The standalone console build below also accepts a game path directly. Use a C++20 toolchain, CMake and Ninja. On Windows run from a Visual Studio x64 developer shell.

~~~sh
git submodule update --init --recursive
cmake -S . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_HEADLESS=ON -DENABLE_QT=OFF -DENABLE_QT_TRANSLATION=OFF -DENABLE_SOFTWARE_RENDERER=ON -DENABLE_OPENGL=OFF -DENABLE_VULKAN=ON -DENABLE_SDL2=OFF -DENABLE_CUBEB=OFF -DENABLE_OPENAL=OFF -DENABLE_LIBUSB=OFF -DENABLE_ROOM=OFF -DENABLE_WEB_SERVICE=OFF -DENABLE_TESTS=OFF
cmake --build build-headless --target citra_meta
python tools/test-headless.py build-headless/bin/Release/azahar.exe
~~~

For CMake 4, pass `"-DCMAKE_POLICY_VERSION_MINIMUM=3.5"` during configuration for bundled dependencies. On Linux omit the `.exe` suffix. The Python smoke test creates a tiny looping 3DSX and temporary data directories. It tests each compiled headless renderer and needs a working Vulkan driver when Vulkan is enabled. No game dump or display server is required.

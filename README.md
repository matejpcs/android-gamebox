# Android Gamebox

Android Gamebox is a native C++17/GTKmm desktop tool for creating and starting
Android Virtual Devices (AVDs), installing a single APK, and launching it on a
running emulator. It uses Google's Android SDK tools installed in a
user-writable folder. It does not include the Android Emulator, system images,
Play Store, or game APKs.

## Build

Build requirements are CMake, a C++17 compiler, pkg-config, and GTKmm 3
development files. On Arch Linux, install them with
`sudo pacman -S cmake gcc pkgconf gtkmm3`; on Debian or Ubuntu, use
`sudo apt install cmake g++ pkg-config libgtkmm-3.0-dev`. Runtime setup also
uses `curl`, `unzip`, `sha256sum`, and the Android SDK command-line tools.
Running an AVD requires [scrcpy](https://github.com/Genymobile/scrcpy) on
`PATH`; install it with `sudo pacman -S scrcpy` on Arch or
`sudo apt install scrcpy` on Debian or Ubuntu. To run the unit suite before building the app:

```sh
cmake -S . -B build-cpp
cmake --build build-cpp --target gamebox_tests
ctest --test-dir build-cpp --output-on-failure
cmake --build build-cpp --target AndroidGamebox
```

Run `build-cpp/AndroidGamebox`. The test target exercises every public function
in `gamebox_core.cpp`, including both successful and invalid-input paths.
Local builds and personal APKs under `dist/` are excluded from source releases;
the project does not ship emulator images or game APKs.

## Android setup

Choose a user-owned SDK folder in the app. Review and accept Google's license
before using the SDK installation or image installation buttons; acceptance is
saved in the app settings. SDK setup detects installed tools and skips its
confirmation when the full toolchain is already available. If pieces are
missing, it offers only those components. Command-line tools downloaded by the
app are checked against Google's published SHA-256 digest.
**Install image** downloads the selected system image. **Create AVD** creates a
Google Play x86_64 virtual device. Image installation shows download stages and
percent progress in the Activity log and progress bar. First image downloads
can take several GB.

The selected SDK, AVD folder, image package, selected device, keyboard setting,
Google SDK license acceptance, display options, and Quick Launch app package IDs are saved in
`$XDG_CONFIG_HOME/android-gamebox/settings.json` (normally
`~/.config/android-gamebox/settings.json`). AVD operations use the configured
AVD folder. In Quick Launch, enter an app's Android package ID (such as
`com.mojang.mcpe`) to add it; each saved entry can be launched, edited, or
deleted. Launch starts the selected AVD if needed and opens the app after
Android finishes booting. The app must already be installed on that AVD.
The Settings menu saves 720p/1080p display resolution, a 30/60/90 FPS stream
cap, screen orientation, physical keyboard input, and low-latency video mode.
These settings apply the next time the AVD starts. Gamebox fixes Android's
display rotation to the chosen orientation and tells Android to ignore app
orientation requests that conflict with it. It refreshes the default Home
screen after applying the settings so its layout uses the new orientation.
The virtual display keeps a 720 dp short edge at either resolution, which keeps
Android controls the same logical size and gives the home screen a landscape
layout instead of a narrow, portrait letterbox.

Starting a device applies the saved display resolution, orientation, frame
rate cap, keyboard, and video latency settings. It also marks hardware
navigation keys as present so
Android omits its on-screen Back/Home/Recents bar, and disables the AVD device
frame. Gamebox assigns a free emulator port, then waits for that exact AVD and
checks its Android API level before opening scrcpy. This prevents scrcpy or APK
installation from silently attaching to another already-running emulator. The
emulator runs without its own window, and scrcpy opens the live device in a
1280×720 landscape window (or 720×1280 in portrait). The mirror is capped at
1024 pixels for a 720p AVD and 1280 pixels for a 1080p AVD. The AVD still
renders at the selected resolution; scrcpy downsizes the 1080p image before
encoding to reduce load. The stream defaults to 60 FPS, uses H.264, and the
low-latency option disables video buffering. If 1080p gameplay still lags, try
30 FPS or 720p; 1080p requires more emulator rendering work. scrcpy
emulates a physical UHID mouse and keyboard so Android apps can recognize
them as connected peripherals. On first use, configure the physical keyboard
layout in Android's Physical keyboard settings (scrcpy's Alt+K shortcut opens
it). Mouse clicks, including Shift+right-click, are forwarded to Android.
Gamebox
checks for KVM before launch, requires KVM plus host GPU rendering, and gives
the AVD 4 GB RAM. It reports when KVM is unavailable instead of silently running the very
slow software CPU emulator.
Android 12 (API 31) is the default system image. It supports scrcpy audio
forwarding without Android 11's screen-unlock-at-start requirement, while
remaining a good compatibility and performance balance. Install that image or
a newer one, create the AVD, and select it. Closing the scrcpy
window (including under Hyprland) or clicking **Stop** sends `emu kill` to the
exact AVD, then terminates its owned process group. APK installation checks
and installs the newest available Build Tools package before reading the APK
manifest. Pressing **Ctrl+C** in the terminal shuts down all
emulator AVDs visible through ADB and force-stops remaining Android Emulator
or QEMU processes if ADB cannot reach them. If scrcpy is missing, Gamebox
explains the runtime dependency before starting the emulator.

## Distribution and limits

The app is source-only; do not publish SDK components or APKs with it. The
emulator still exposes local ADB and console interfaces and has network access.
An AVD booting does not guarantee Minecraft Bedrock or Education Edition will
run; availability and launch depend on ABI, Play licensing, Play Integrity, and
device features.

## License

Android Gamebox is released into the public domain under the [Unlicense](LICENSE).

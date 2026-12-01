# ai-rpi-touch-kiosk

Fullscreen system-stats kiosk for a Raspberry Pi 5 with the AI HAT+ 2
(Hailo-10H) and a Pimoroni HyperPixel 4.0 Touch (800x480). Native C++ against
the GTK4 / libadwaita C API, one process, no browser, no interpreter.

Cards: CPU (total, per core, clock, load), VideoCore GPU (utilisation, clock,
buffer memory, CMA pool), temperature with fan RPM and throttling state, memory
and swap, storage, network IP and throughput, the Hailo NPU (utilisation,
on-module CPU, temperature, module RAM free), uptime and process count, each
with a rolling one-second graph.

The **Desktop** button drops out of fullscreen and minimises the kiosk so the
normal desktop is usable. The taskbar entry or the "Pi Stats Kiosk" launcher
brings it back; launching it again while it runs just re-raises the window.
The window-manager close button hides the kiosk rather than quitting it; the
menu in the top right has the real Quit.

## Install

```sh
git clone https://github.com/ai-pipestream/ai-rpi-touch-kiosk.git
cd ai-rpi-touch-kiosk
./install.sh
```

The installer pulls the build dependencies (`build-essential cmake pkg-config
libgtk-4-dev libadwaita-1-dev`), builds with CMake, installs `rpi-kiosk` to
`~/.local/bin`, adds a desktop launcher and puts the kiosk in
`~/.config/labwc/autostart` so it comes up fullscreen at login.
`./install.sh --remove` undoes all of that.

HailoRT is optional at build time. If the HailoRT CMake package is present
(it is with the Pi's `hailo-h10-all`), the NPU card is compiled in and the
`hailo_stats` helper is built too. Without it the NPU card says so and
everything else works.

Set `KIOSK_OUTPUT` to pick the output the kiosk goes fullscreen on when more
than one is connected (default `DPI-1`, the HyperPixel).

## Where the numbers come from

- **CPU** `/proc/stat` deltas, cpufreq sysfs, `getloadavg`.
- **GPU** The v3d driver's `gpu_stats` sysfs file gives per-queue busy time;
  utilisation is the busy fraction over the sample interval, taking the busiest
  of the bin, render and compute queues. The Pi 5 GPU has no dedicated memory:
  "GPU buffers" is what v3d has allocated from system RAM right now (debugfs
  `bo_stats`, readable by the `sudo` group on Raspberry Pi OS) and CMA is the
  fixed contiguous pool the display pipeline uses. The clock comes from
  `clk_summary`; the driver's `measure_clock` file is avoided because it sleeps
  about a second inside the kernel on every read.
- **Throttling** `vcgencmd get_throttled`, run once every five seconds. It is
  the only external command; `/dev/vcio` is root-only so the mailbox cannot be
  read directly.
- **NPU** `libhailort` is linked in and polled on a worker thread every two
  seconds with `Device::query_performance_stats()` and
  `get_chip_temperature()`. That call exists in the C++ API of HailoRT 5.1.1
  (the Python binding of that version lacks it). The RAM figure is the memory
  the on-module OS reports, about 5.8 GiB of the 8 GB LPDDR4X.

## hailo_stats helper

`build/hailo_stats [interval_ms]` opens the Hailo device once and prints one
JSON line per interval, for scripts or debugging:

```
{"ok":true,"arch":"HAILO10H","fw":"5.1.1","temp":43.8,"nnc_util":100.0,"cpu_util":12.5,"ram_total":6087196,"ram_used":130064}
```

## Display setup used with this

Raspberry Pi OS (Debian 13) on a Pi 5, labwc/Wayland desktop.

- `/boot/firmware/config.txt`: `dtoverlay=vc4-kms-dpi-hyperpixel4`
- Rotation to landscape is done in the compositor: `transform 270` on `DPI-1`
  in `~/.config/kanshi/config` (what Screen Configuration writes).
- The Goodix touch controller reports a frame rotated 90 degrees from the
  picture once the output is rotated, so a libinput calibration matrix is set
  by udev. See `extras/99-hyperpixel-touch.rules`; copy it to
  `/etc/udev/rules.d/`. The matrix was derived from corner touches; if you
  rotate the screen differently, re-measure.

# ai-rpi-touch-kiosk

Fullscreen system-stats kiosk for a Raspberry Pi 5 with a Pimoroni HyperPixel
4.0 Touch (800x480). Native GTK4 / libadwaita app, no browser.

Shows CPU (total, per core, clock, load), VideoCore GPU (utilisation from the
v3d driver's `gpu_stats`, clock, buffer memory and CMA pool), temperature with
fan RPM and throttling state, memory and swap, storage, network IP and
throughput, the Hailo NPU on the AI HAT (architecture, firmware, temperature,
and utilisation / RAM when HailoRT 5.3 or newer is installed), uptime and
process count, with rolling one-second graphs.

The GPU has no dedicated memory on a Pi 5: "GPU buffers" is what the v3d
driver currently has allocated from system RAM (read from debugfs, which
Raspberry Pi OS makes readable to the `sudo` group), and the CMA line is the
fixed contiguous pool the display pipeline draws from. The Hailo device is
polled on a background thread every two seconds, opened and released each
time so the kiosk never holds it while an inference app needs it; HailoRT
5.1.1 (current in the Pi repo) has no utilisation API, so that field shows
a note until the runtime is upgraded.

The **Desktop** button drops out of fullscreen and minimises the kiosk so the
normal desktop is usable. The taskbar entry or the "Pi Stats Kiosk" launcher
brings it back; launching it again while it runs just re-raises the window.
The window-manager close button hides the kiosk rather than quitting it; use
the menu in the top right to quit for real.

## Install

```sh
git clone https://github.com/ai-pipestream/ai-rpi-touch-kiosk.git
cd ai-rpi-touch-kiosk
./install.sh
```

The installer pulls `python3-gi python3-gi-cairo gir1.2-gtk-4.0 gir1.2-adw-1 python3-psutil`,
installs a desktop launcher and adds the kiosk to `~/.config/labwc/autostart`
so it comes up fullscreen at login. `./install.sh --remove` undoes the
launcher and autostart entry.

Run it by hand with `./kiosk.py`. Set `KIOSK_OUTPUT` to pick the output it
goes fullscreen on when more than one is connected (default `DPI-1`, the
HyperPixel).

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

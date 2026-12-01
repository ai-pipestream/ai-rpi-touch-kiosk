#!/usr/bin/env python3
"""Touchscreen system-stats kiosk for a Raspberry Pi 5 on an 800x480 display.

Runs fullscreen under a Wayland desktop (labwc / wlroots). The "Desktop"
button drops out of fullscreen and minimises the window so the normal desktop
is usable; the taskbar entry or launcher brings the kiosk back.

Dependencies (Debian/Raspberry Pi OS):
    python3-gi python3-gi-cairo gir1.2-gtk-4.0 gir1.2-adw-1 python3-psutil
"""

import collections
import glob
import os
import shutil
import socket
import subprocess
import sys
import threading
import time

os.environ.setdefault("GTK_A11Y", "none")  # no accessibility bus on this desktop

import cairo  # noqa: F401  (registers the cairo.Context converter for draw funcs)
import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
gi.require_version("Gdk", "4.0")
gi.require_foreign("cairo")
from gi.repository import Adw, Gdk, GLib, Gtk  # noqa: E402

import psutil  # noqa: E402

APP_ID = "io.github.ai_pipestream.rpi_touch_kiosk"
HISTORY = 90          # samples kept per sparkline (1 per second)
REFRESH_MS = 1000
PREFERRED_CONNECTOR = os.environ.get("KIOSK_OUTPUT", "DPI-1")

CSS = b"""
window { background-color: #101418; }
.kiosk-header { background-color: #161b22; padding: 2px 8px; }
.kiosk-title { font-size: 17px; font-weight: 700; color: #e6edf3; }
.kiosk-sub { font-size: 13px; color: #8b949e; }
.kiosk-clock { font-size: 20px; font-weight: 600; color: #e6edf3; font-feature-settings: "tnum"; }
.stat-card { background-color: #161b22; border-radius: 12px; padding: 8px 10px; border: 1px solid #262c36; }
.card-title { font-size: 12px; font-weight: 700; color: #8b949e; letter-spacing: 1px; }
.big-value { font-size: 30px; font-weight: 700; color: #e6edf3; font-feature-settings: "tnum"; }
.big-unit { font-size: 16px; font-weight: 500; color: #8b949e; margin-bottom: 5px; }
.mid-value { font-size: 21px; font-weight: 700; color: #e6edf3; font-feature-settings: "tnum"; }
.small-value { font-size: 13px; color: #c9d1d9; font-feature-settings: "tnum"; }
.dim { color: #8b949e; }
.warn { color: #f0b429; }
.bad { color: #ff5c5c; }
.good { color: #3fb950; }
.desktop-button { font-size: 15px; font-weight: 700; padding: 6px 16px; border-radius: 10px; }
levelbar block { min-height: 10px; border-radius: 4px; }
levelbar block.filled { background-color: #4493f8; border-color: #4493f8; }
levelbar.hot block.filled { background-color: #f0b429; border-color: #f0b429; }
levelbar.crit block.filled { background-color: #ff5c5c; border-color: #ff5c5c; }
levelbar trough { background-color: #21262d; border-color: #21262d; border-radius: 4px; }
"""


# --------------------------------------------------------------------------- #
# Data collection
# --------------------------------------------------------------------------- #
def read_int(path, default=None):
    try:
        with open(path) as fh:
            return int(fh.read().strip())
    except (OSError, ValueError):
        return default


def find_hwmon(name):
    for p in glob.glob("/sys/class/hwmon/hwmon*"):
        try:
            with open(os.path.join(p, "name")) as fh:
                if fh.read().strip() == name:
                    return p
        except OSError:
            pass
    return None


def find_v3d_card():
    """Return (sysfs device dir, drm minor) of the v3d render GPU, or (None, None)."""
    for card in sorted(glob.glob("/sys/class/drm/card[0-9]*")):
        if "-" in os.path.basename(card):
            continue  # connectors like card1-HDMI-A-1
        try:
            with open(os.path.join(card, "device", "uevent")) as fh:
                if "DRIVER=v3d" in fh.read():
                    return os.path.join(card, "device"), os.path.basename(card)[4:]
        except OSError:
            pass
    return None, None


def read_gpu_stats(path):
    """Parse v3d gpu_stats: {queue: (timestamp_ns, jobs, runtime_ns)}."""
    out = {}
    try:
        with open(path) as fh:
            next(fh)
            for line in fh:
                parts = line.split()
                if len(parts) == 4:
                    out[parts[0]] = (int(parts[1]), int(parts[2]), int(parts[3]))
    except (OSError, ValueError, StopIteration):
        pass
    return out


def read_meminfo_kb(*keys):
    vals = {}
    try:
        with open("/proc/meminfo") as fh:
            for line in fh:
                k, v = line.split(":", 1)
                if k in keys:
                    vals[k] = int(v.split()[0])
    except (OSError, ValueError):
        pass
    return vals


def default_interface():
    """Interface that carries the default route, or None."""
    try:
        with open("/proc/net/route") as fh:
            next(fh)
            for line in fh:
                fields = line.split()
                if len(fields) > 3 and fields[1] == "00000000" and int(fields[3], 16) & 2:
                    return fields[0]
    except (OSError, StopIteration, ValueError):
        pass
    return None


def interface_ipv4(iface):
    if not iface:
        return None
    for addr in psutil.net_if_addrs().get(iface, []):
        if addr.family == socket.AF_INET:
            return addr.address
    return None


def human_bytes(n, suffix="B"):
    n = float(n)
    for unit in ("", "K", "M", "G", "T"):
        if abs(n) < 1024.0:
            return f"{n:.1f} {unit}{suffix}" if unit else f"{n:.0f} {suffix}"
        n /= 1024.0
    return f"{n:.1f} P{suffix}"


def human_rate(bps):
    return human_bytes(bps, "B/s")


def human_duration(seconds):
    seconds = int(seconds)
    days, rem = divmod(seconds, 86400)
    hours, rem = divmod(rem, 3600)
    minutes, _ = divmod(rem, 60)
    if days:
        return f"{days}d {hours}h {minutes}m"
    if hours:
        return f"{hours}h {minutes}m"
    return f"{minutes}m"


HAILO_POLL_S = 2.0


class HailoPoller:
    """Polls the Hailo NPU on a background thread.

    Opens and releases the device on every poll so the kiosk never holds it
    while an inference app wants it. Uses query_performance_stats() when the
    installed HailoRT has it (5.3+); older runtimes only give temperature.
    """

    def __init__(self):
        self.lock = threading.Lock()
        self.state = {"present": os.path.exists("/dev/hailo0"), "error": None}
        self.util_hist = collections.deque(maxlen=HISTORY)
        if self.state["present"]:
            threading.Thread(target=self._run, name="hailo-poll", daemon=True).start()

    def snapshot(self):
        with self.lock:
            return dict(self.state)

    def _run(self):
        try:
            from hailo_platform import Device  # noqa: WPS433  (optional dependency)
        except Exception as exc:  # pragma: no cover - depends on installed SDK
            with self.lock:
                self.state.update(error=f"hailo_platform unavailable: {exc}")
            return
        while True:
            result = {"present": True, "error": None}
            try:
                dev = Device()
                try:
                    ctrl = dev.control
                    ident = ctrl.identify()
                    result["arch"] = str(getattr(ident, "device_architecture", "")).split(".")[-1]
                    fw = getattr(ident, "firmware_version", None)
                    result["fw"] = ".".join(
                        str(getattr(fw, k)) for k in ("major", "minor", "revision") if hasattr(fw, k)
                    ) or None
                    temp = ctrl.get_chip_temperature()
                    t0 = getattr(temp, "ts0_temperature", None)
                    t1 = getattr(temp, "ts1_temperature", None)
                    temps = [t for t in (t0, t1) if t is not None]
                    result["temp"] = max(temps) if temps else None
                    if hasattr(ctrl, "query_performance_stats"):
                        try:
                            st = ctrl.query_performance_stats(sampling_period_ms=100)
                        except TypeError:
                            st = ctrl.query_performance_stats()
                        def pick(name):
                            v = getattr(st, name, -1)
                            return None if v is None or v < 0 else v
                        result["util"] = pick("nnc_utilization")
                        result["cpu_util"] = pick("cpu_utilization")
                        result["dsp_util"] = pick("dsp_utilization")
                        result["ram_used_kb"] = pick("ram_size_used")
                        result["ram_total_kb"] = pick("ram_size_total")
                    else:
                        result["util"] = None
                        result["util_note"] = "util needs HailoRT 5.3+"
                finally:
                    dev.release()
            except Exception as exc:
                result["error"] = str(exc).splitlines()[0][:60]
            self.util_hist.append(result.get("util") or 0.0)
            with self.lock:
                self.state = result
            time.sleep(HAILO_POLL_S)


THROTTLE_BITS = {
    0: "under-voltage",
    1: "freq capped",
    2: "throttled",
    3: "soft temp limit",
}


class Stats:
    """Collects one snapshot per tick and keeps rolling history."""

    def __init__(self):
        self.cpu_hist = collections.deque(maxlen=HISTORY)
        self.temp_hist = collections.deque(maxlen=HISTORY)
        self.rx_hist = collections.deque(maxlen=HISTORY)
        self.tx_hist = collections.deque(maxlen=HISTORY)
        self.fan_path = None
        fan_dir = find_hwmon("pwmfan")
        if fan_dir:
            self.fan_path = os.path.join(fan_dir, "fan1_input")
        self.vcgencmd = shutil.which("vcgencmd")
        self.gpu_hist = collections.deque(maxlen=HISTORY)
        self.gpu_dev, gpu_minor = find_v3d_card()
        self.gpu_stats_path = os.path.join(self.gpu_dev, "gpu_stats") if self.gpu_dev else None
        self.gpu_bo_path = f"/sys/kernel/debug/dri/{gpu_minor}/bo_stats" if gpu_minor else None
        self._last_gpu = read_gpu_stats(self.gpu_stats_path) if self.gpu_stats_path else {}
        self.hailo = HailoPoller()
        self.hostname = socket.gethostname()
        self.kernel = os.uname().release
        self._last_net = None
        self._last_t = None
        psutil.cpu_percent(percpu=True)  # prime the counters

    def throttled(self):
        if not self.vcgencmd:
            return None, []
        try:
            out = subprocess.run(
                [self.vcgencmd, "get_throttled"], capture_output=True, text=True, timeout=1
            ).stdout
            value = int(out.strip().split("=")[1], 16)
        except (OSError, ValueError, IndexError, subprocess.TimeoutExpired):
            return None, []
        now = [label for bit, label in THROTTLE_BITS.items() if value & (1 << bit)]
        past = [label for bit, label in THROTTLE_BITS.items() if value & (1 << (bit + 16))]
        return now, past

    def vc_clock_mhz(self, name):
        if not self.vcgencmd:
            return None
        try:
            out = subprocess.run(
                [self.vcgencmd, "measure_clock", name], capture_output=True, text=True, timeout=1
            ).stdout
            return int(out.strip().split("=")[1]) / 1e6
        except (OSError, ValueError, IndexError, subprocess.TimeoutExpired):
            return None

    def gpu_sample(self):
        """GPU busy percent per queue since the last call, plus memory figures."""
        g = {"util": None, "queues": {}, "bo_kb": None, "clock_mhz": None}
        if self.gpu_stats_path:
            cur = read_gpu_stats(self.gpu_stats_path)
            for q, (ts, _jobs, rt) in cur.items():
                prev = self._last_gpu.get(q)
                if prev and ts > prev[0]:
                    g["queues"][q] = 100.0 * (rt - prev[2]) / (ts - prev[0])
            self._last_gpu = cur
            busy = [g["queues"].get(q, 0.0) for q in ("bin", "render", "csd")]
            g["util"] = max(busy) if busy else None
        if self.gpu_bo_path:
            try:
                with open(self.gpu_bo_path) as fh:
                    for line in fh:
                        if "bo size" in line:
                            g["bo_kb"] = int(line.split(":")[1])
            except (OSError, ValueError):
                pass  # debugfs not readable by this user
        g["clock_mhz"] = self.vc_clock_mhz("v3d")
        mem = read_meminfo_kb("CmaTotal", "CmaFree")
        g["cma_total_kb"] = mem.get("CmaTotal")
        g["cma_free_kb"] = mem.get("CmaFree")
        return g

    def sample(self):
        now = time.monotonic()
        s = {}

        s["gpu"] = self.gpu_sample()
        self.gpu_hist.append(s["gpu"]["util"] or 0.0)

        per_core = psutil.cpu_percent(percpu=True)
        s["cpu_per_core"] = per_core
        s["cpu"] = sum(per_core) / max(len(per_core), 1)
        self.cpu_hist.append(s["cpu"])
        freq = read_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq")
        s["cpu_mhz"] = freq / 1000 if freq else None
        s["load"] = os.getloadavg()

        temp_m = read_int("/sys/class/thermal/thermal_zone0/temp")
        s["temp"] = temp_m / 1000 if temp_m is not None else None
        self.temp_hist.append(s["temp"] or 0.0)
        s["fan_rpm"] = read_int(self.fan_path) if self.fan_path else None
        s["throttle_now"], s["throttle_past"] = self.throttled()

        vm = psutil.virtual_memory()
        sw = psutil.swap_memory()
        s["mem"] = vm
        s["swap"] = sw

        s["disk_root"] = psutil.disk_usage("/")
        try:
            s["disk_boot"] = psutil.disk_usage("/boot/firmware")
        except OSError:
            s["disk_boot"] = None

        iface = default_interface()
        s["iface"] = iface
        s["ip"] = interface_ipv4(iface)
        counters = psutil.net_io_counters(pernic=True).get(iface) if iface else None
        rx = tx = 0.0
        if counters and self._last_net and self._last_t:
            dt = max(now - self._last_t, 1e-3)
            rx = max(counters.bytes_recv - self._last_net.bytes_recv, 0) / dt
            tx = max(counters.bytes_sent - self._last_net.bytes_sent, 0) / dt
        self._last_net = counters
        self._last_t = now
        s["rx"], s["tx"] = rx, tx
        self.rx_hist.append(rx)
        self.tx_hist.append(tx)

        s["uptime"] = time.time() - psutil.boot_time()
        s["procs"] = len(psutil.pids())
        return s


# --------------------------------------------------------------------------- #
# Widgets
# --------------------------------------------------------------------------- #
class Sparkline(Gtk.DrawingArea):
    """Filled line graph of a deque of floats, scaled to a fixed or auto max."""

    def __init__(self, history, color=(0.27, 0.58, 0.97), fixed_max=None, height=46):
        super().__init__()
        self.history = history
        self.color = color
        self.fixed_max = fixed_max
        self.set_content_height(height)
        self.set_hexpand(True)
        self.set_vexpand(True)
        self.set_draw_func(self._draw)

    def _draw(self, _area, cr, width, height):
        data = list(self.history)
        if not data:
            return
        top = self.fixed_max if self.fixed_max else max(max(data), 1e-9)
        top *= 1.05
        n = len(data)
        step = width / max(HISTORY - 1, 1)
        x0 = width - (n - 1) * step  # newest sample at the right edge
        r, g, b = self.color

        cr.set_source_rgba(1, 1, 1, 0.05)
        for frac in (0.25, 0.5, 0.75):
            y = height - frac * height
            cr.move_to(0, y)
            cr.line_to(width, y)
        cr.set_line_width(1)
        cr.stroke()

        cr.move_to(x0, height)
        for i, v in enumerate(data):
            y = height - min(v / top, 1.0) * (height - 2) - 1
            cr.line_to(x0 + i * step, y)
        cr.line_to(width, height)
        cr.close_path()
        cr.set_source_rgba(r, g, b, 0.25)
        cr.fill()

        for i, v in enumerate(data):
            y = height - min(v / top, 1.0) * (height - 2) - 1
            if i == 0:
                cr.move_to(x0, y)
            else:
                cr.line_to(x0 + i * step, y)
        cr.set_source_rgba(r, g, b, 1.0)
        cr.set_line_width(2)
        cr.stroke()


class Card(Gtk.Box):
    def __init__(self, title):
        super().__init__(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        self.add_css_class("stat-card")
        self.set_hexpand(True)
        self.set_vexpand(True)
        lbl = Gtk.Label(label=title.upper(), xalign=0)
        lbl.add_css_class("card-title")
        self.append(lbl)

    @staticmethod
    def big(value_text, unit_text=""):
        box = Gtk.Box(spacing=4)
        value = Gtk.Label(label=value_text, xalign=0)
        value.add_css_class("big-value")
        unit = Gtk.Label(label=unit_text, xalign=0, valign=Gtk.Align.END)
        unit.add_css_class("big-unit")
        box.append(value)
        box.append(unit)
        return box, value, unit

    @staticmethod
    def small(text="", css=("small-value",)):
        lbl = Gtk.Label(label=text, xalign=0)
        for c in css:
            lbl.add_css_class(c)
        lbl.set_ellipsize(3)  # Pango.EllipsizeMode.END
        return lbl

    @staticmethod
    def bar():
        bar = Gtk.LevelBar()
        bar.set_min_value(0)
        bar.set_max_value(100)
        bar.set_hexpand(True)
        return bar


def set_heat_class(widget, value, warn, crit):
    for c in ("hot", "crit", "warn", "bad", "good"):
        widget.remove_css_class(c)
    if value >= crit:
        widget.add_css_class("crit" if isinstance(widget, Gtk.LevelBar) else "bad")
    elif value >= warn:
        widget.add_css_class("hot" if isinstance(widget, Gtk.LevelBar) else "warn")


# --------------------------------------------------------------------------- #
# Window
# --------------------------------------------------------------------------- #
class KioskWindow(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Pi Stats")
        self.set_default_size(800, 480)
        self.stats = Stats()

        root = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self.set_content(root)

        # Header -------------------------------------------------------------
        header = Gtk.Box(spacing=10)
        header.add_css_class("kiosk-header")
        root.append(header)

        title_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        title = Gtk.Label(label=self.stats.hostname, xalign=0)
        title.add_css_class("kiosk-title")
        self.header_sub = Gtk.Label(label="", xalign=0)
        self.header_sub.add_css_class("kiosk-sub")
        title_box.append(title)
        title_box.append(self.header_sub)
        header.append(title_box)

        self.clock = Gtk.Label(label="", hexpand=True)
        self.clock.add_css_class("kiosk-clock")
        header.append(self.clock)

        self.mode_button = Gtk.Button(label="Desktop")
        self.mode_button.add_css_class("suggested-action")
        self.mode_button.add_css_class("desktop-button")
        self.mode_button.connect("clicked", self.on_mode_clicked)
        header.append(self.mode_button)

        menu_button = Gtk.MenuButton(icon_name="open-menu-symbolic")
        menu_button.set_valign(Gtk.Align.CENTER)
        popover = Gtk.Popover()
        menu_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        menu_box.set_margin_top(6)
        menu_box.set_margin_bottom(6)
        menu_box.set_margin_start(6)
        menu_box.set_margin_end(6)
        quit_btn = Gtk.Button(label="Quit kiosk")
        quit_btn.add_css_class("destructive-action")
        quit_btn.connect("clicked", lambda *_: app.quit())
        menu_box.append(quit_btn)
        popover.set_child(menu_box)
        menu_button.set_popover(popover)
        header.append(menu_button)

        # Grid ---------------------------------------------------------------
        grid = Gtk.Grid(column_spacing=8, row_spacing=8)
        grid.set_margin_top(8)
        grid.set_margin_bottom(8)
        grid.set_margin_start(8)
        grid.set_margin_end(8)
        grid.set_column_homogeneous(True)
        grid.set_row_homogeneous(True)
        grid.set_vexpand(True)
        root.append(grid)

        grid.attach(self.build_cpu_card(), 0, 0, 1, 1)
        grid.attach(self.build_gpu_card(), 1, 0, 1, 1)
        grid.attach(self.build_thermal_card(), 2, 0, 1, 1)
        grid.attach(self.build_memory_card(), 3, 0, 1, 1)
        grid.attach(self.build_disk_card(), 0, 1, 1, 1)
        grid.attach(self.build_network_card(), 1, 1, 1, 1)
        grid.attach(self.build_npu_card(), 2, 1, 1, 1)
        grid.attach(self.build_system_card(), 3, 1, 1, 1)

        self.connect("notify::fullscreened", self.on_fullscreen_changed)
        self.connect("close-request", self.on_close_request)

        self.refresh()
        GLib.timeout_add(REFRESH_MS, self.refresh)

    # Cards ------------------------------------------------------------------
    def build_cpu_card(self):
        card = Card("CPU")
        box, self.cpu_value, _ = Card.big("0", "%")
        card.append(box)
        self.core_bars = []
        cores = Gtk.Box(spacing=4)
        for _ in range(psutil.cpu_count() or 4):
            bar = Card.bar()
            self.core_bars.append(bar)
            cores.append(bar)
        card.append(cores)
        self.cpu_detail = Card.small()
        card.append(self.cpu_detail)
        card.append(Sparkline(self.stats.cpu_hist, fixed_max=100))
        return card

    def build_gpu_card(self):
        card = Card("GPU")
        box, self.gpu_value, _ = Card.big("--", "%")
        card.append(box)
        self.gpu_detail = Card.small()
        card.append(self.gpu_detail)
        self.gpu_mem = Card.small()
        card.append(self.gpu_mem)
        self.gpu_cma = Card.small(css=("small-value", "dim"))
        card.append(self.gpu_cma)
        card.append(Sparkline(self.stats.gpu_hist, color=(0.98, 0.65, 0.25), fixed_max=100))
        return card

    def build_thermal_card(self):
        card = Card("Temperature")
        box, self.temp_value, _ = Card.big("--", "°C")
        card.append(box)
        self.fan_label = Card.small()
        card.append(self.fan_label)
        self.throttle_label = Card.small()
        card.append(self.throttle_label)
        card.append(Sparkline(self.stats.temp_hist, color=(0.94, 0.45, 0.33), fixed_max=90))
        return card

    def build_memory_card(self):
        card = Card("Memory")
        box, self.mem_value, _ = Card.big("0", "%")
        card.append(box)
        self.mem_bar = Card.bar()
        card.append(self.mem_bar)
        self.mem_detail = Card.small()
        card.append(self.mem_detail)
        self.swap_detail = Card.small(css=("small-value", "dim"))
        card.append(self.swap_detail)
        card.append(Gtk.Box(vexpand=True))
        return card

    def build_disk_card(self):
        card = Card("Storage")
        box, self.disk_value, _ = Card.big("0", "%")
        card.append(box)
        self.disk_bar = Card.bar()
        card.append(self.disk_bar)
        self.disk_detail = Card.small()
        card.append(self.disk_detail)
        self.boot_detail = Card.small(css=("small-value", "dim"))
        card.append(self.boot_detail)
        card.append(Gtk.Box(vexpand=True))
        return card

    def build_network_card(self):
        card = Card("Network")
        self.net_ip = Card.small(css=("mid-value",))
        card.append(self.net_ip)
        self.net_rates = Card.small()
        card.append(self.net_rates)
        graphs = Gtk.Box(spacing=6)
        graphs.append(Sparkline(self.stats.rx_hist, color=(0.25, 0.73, 0.31)))
        graphs.append(Sparkline(self.stats.tx_hist, color=(0.69, 0.50, 0.97)))
        card.append(graphs)
        return card

    def build_npu_card(self):
        card = Card("NPU (Hailo)")
        box, self.npu_value, _ = Card.big("--", "%")
        card.append(box)
        self.npu_detail = Card.small()
        card.append(self.npu_detail)
        self.npu_temp = Card.small()
        card.append(self.npu_temp)
        self.npu_note = Card.small(css=("small-value", "dim"))
        card.append(self.npu_note)
        card.append(Sparkline(self.stats.hailo.util_hist, color=(0.36, 0.78, 0.86), fixed_max=100))
        return card

    def build_system_card(self):
        card = Card("System")
        box, self.uptime_value, _ = Card.big("--", "")
        card.append(box)
        self.load_detail = Card.small()
        card.append(self.load_detail)
        self.proc_detail = Card.small()
        card.append(self.proc_detail)
        self.kernel_detail = Card.small(css=("small-value", "dim"))
        card.append(self.kernel_detail)
        card.append(Gtk.Box(vexpand=True))
        return card

    # Refresh ----------------------------------------------------------------
    def refresh(self):
        try:
            s = self.stats.sample()
        except Exception as exc:  # keep the UI alive on any collector hiccup
            print(f"sample failed: {exc}", file=sys.stderr)
            return True

        self.clock.set_label(time.strftime("%a %d %b  %H:%M:%S"))
        self.header_sub.set_label(
            f"{s['ip'] or 'no network'}  ·  {s['iface'] or ''}".rstrip(" ·")
        )

        self.cpu_value.set_label(f"{s['cpu']:.0f}")
        for bar, pct in zip(self.core_bars, s["cpu_per_core"]):
            bar.set_value(pct)
            set_heat_class(bar, pct, 70, 90)
        mhz = f"{s['cpu_mhz']:.0f} MHz" if s["cpu_mhz"] else ""
        self.cpu_detail.set_label(f"{mhz}   load {s['load'][0]:.2f}")

        g = s["gpu"]
        if g["util"] is not None:
            self.gpu_value.set_label(f"{g['util']:.0f}")
            set_heat_class(self.gpu_value, g["util"], 70, 90)
            q = g["queues"]
            clock = f"{g['clock_mhz']:.0f} MHz   " if g["clock_mhz"] else ""
            self.gpu_detail.set_label(f"{clock}render {q.get('render', 0):.0f}%")
        else:
            self.gpu_value.set_label("n/a")
            self.gpu_detail.set_label("no v3d stats")
        self.gpu_mem.set_label(
            f"GPU buffers {human_bytes(g['bo_kb'] * 1024)}" if g["bo_kb"] is not None else "GPU buffers n/a"
        )
        if g["cma_total_kb"]:
            self.gpu_cma.set_label(
                f"CMA {human_bytes((g['cma_free_kb'] or 0) * 1024)} free / {human_bytes(g['cma_total_kb'] * 1024)}"
            )

        if s["temp"] is not None:
            self.temp_value.set_label(f"{s['temp']:.1f}")
            set_heat_class(self.temp_value, s["temp"], 70, 80)
        fan = f"Fan {s['fan_rpm']} rpm" if s["fan_rpm"] is not None else "Fan n/a"
        self.fan_label.set_label(fan)
        if s["throttle_now"] is None:
            self.throttle_label.set_label("")
        elif s["throttle_now"]:
            self.throttle_label.set_label("NOW: " + ", ".join(s["throttle_now"]))
            self.throttle_label.remove_css_class("good")
            self.throttle_label.add_css_class("bad")
        elif s["throttle_past"]:
            self.throttle_label.set_label("Earlier: " + ", ".join(s["throttle_past"]))
            self.throttle_label.remove_css_class("good")
            self.throttle_label.add_css_class("warn")
        else:
            self.throttle_label.set_label("No throttling")
            self.throttle_label.remove_css_class("warn")
            self.throttle_label.remove_css_class("bad")
            self.throttle_label.add_css_class("good")

        vm, sw = s["mem"], s["swap"]
        self.mem_value.set_label(f"{vm.percent:.0f}")
        self.mem_bar.set_value(vm.percent)
        set_heat_class(self.mem_bar, vm.percent, 75, 90)
        self.mem_detail.set_label(f"{human_bytes(vm.used)} / {human_bytes(vm.total)}")
        self.swap_detail.set_label(
            f"Swap {human_bytes(sw.used)} / {human_bytes(sw.total)}" if sw.total else "No swap"
        )

        d = s["disk_root"]
        self.disk_value.set_label(f"{d.percent:.0f}")
        self.disk_bar.set_value(d.percent)
        set_heat_class(self.disk_bar, d.percent, 80, 92)
        self.disk_detail.set_label(f"/  {human_bytes(d.free)} free / {human_bytes(d.total)}")
        b = s["disk_boot"]
        self.boot_detail.set_label(
            f"boot  {human_bytes(b.free)} free" if b else ""
        )

        h = self.stats.hailo.snapshot()
        if not h.get("present"):
            self.npu_value.set_label("n/a")
            self.npu_detail.set_label("no Hailo device")
        elif h.get("error"):
            self.npu_value.set_label("--")
            self.npu_detail.set_label(h["error"])
        else:
            if h.get("util") is not None:
                self.npu_value.set_label(f"{h['util']:.0f}")
                set_heat_class(self.npu_value, h["util"], 70, 90)
            else:
                self.npu_value.set_label("--")
            arch = h.get("arch") or "Hailo"
            fw = f"  fw {h['fw']}" if h.get("fw") else ""
            self.npu_detail.set_label(f"{arch}{fw}")
            self.npu_temp.set_label(
                f"{h['temp']:.1f} °C" if h.get("temp") is not None else "temp n/a"
            )
            if h.get("ram_total_kb"):
                self.npu_note.set_label(
                    f"RAM {human_bytes((h.get('ram_used_kb') or 0) * 1024)} / "
                    f"{human_bytes(h['ram_total_kb'] * 1024)}"
                )
            else:
                self.npu_note.set_label(h.get("util_note", ""))

        self.net_ip.set_label(s["ip"] or "offline")
        self.net_rates.set_label(f"↓ {human_rate(s['rx'])}    ↑ {human_rate(s['tx'])}")

        self.uptime_value.set_label(human_duration(s["uptime"]))
        l1, l5, l15 = s["load"]
        self.load_detail.set_label(f"Load {l1:.2f}  {l5:.2f}  {l15:.2f}")
        self.proc_detail.set_label(f"{s['procs']} processes")
        self.kernel_detail.set_label(self.stats.kernel)

        for child in self.iter_sparklines():
            child.queue_draw()
        return True

    def iter_sparklines(self):
        stack = [self.get_content()]
        while stack:
            w = stack.pop()
            if isinstance(w, Sparkline):
                yield w
            c = w.get_first_child()
            while c is not None:
                stack.append(c)
                c = c.get_next_sibling()

    # Mode -------------------------------------------------------------------
    def on_mode_clicked(self, _btn):
        if self.is_fullscreen():
            self.unfullscreen()
            self.minimize()
        else:
            self.go_fullscreen()

    def on_fullscreen_changed(self, *_):
        self.mode_button.set_label("Desktop" if self.is_fullscreen() else "Kiosk")

    def on_close_request(self, *_):
        # The window-manager close button should hide, not kill, the kiosk.
        self.unfullscreen()
        self.minimize()
        return True

    def go_fullscreen(self):
        monitor = self.pick_monitor()
        if monitor is not None:
            self.fullscreen_on_monitor(monitor)
        else:
            self.fullscreen()

    def pick_monitor(self):
        display = Gdk.Display.get_default()
        if display is None:
            return None
        monitors = display.get_monitors()
        chosen = None
        for i in range(monitors.get_n_items()):
            m = monitors.get_item(i)
            if m.get_connector() == PREFERRED_CONNECTOR:
                return m
            if chosen is None:
                chosen = m
        return chosen


class KioskApp(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID)
        self.window = None

    def do_startup(self):
        Adw.Application.do_startup(self)
        Adw.StyleManager.get_default().set_color_scheme(Adw.ColorScheme.FORCE_DARK)
        provider = Gtk.CssProvider()
        provider.load_from_data(CSS)
        Gtk.StyleContext.add_provider_for_display(
            Gdk.Display.get_default(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
        )

    def do_activate(self):
        # A second launch (taskbar, launcher) re-raises the running instance.
        if self.window is None:
            self.window = KioskWindow(self)
        self.window.present()
        self.window.go_fullscreen()


def main():
    app = KioskApp()
    return app.run(sys.argv)


if __name__ == "__main__":
    sys.exit(main())

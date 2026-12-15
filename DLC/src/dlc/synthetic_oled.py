"""A synthetic EMISSIVE panel for tests: the four things an OLED does that a backlit LCD does not.

Wraps :class:`~dlc.measure_loop.SyntheticPanel` (which supplies the transfer, the primaries and the
XYZ of an ideal panel) and applies, per read:

1. **A power limiter (ABL).** The picture's power is its light times the share of the screen it
   covers (``window_area_pct``). Above ``power_limit`` (the full-field white over the small-window
   peak) the whole picture is scaled down: a full white reads the peak in a 10 % window and
   ``power_limit`` of it full-field. Sub-additive, as on a QD-OLED; on a WRGB panel
   (``subpixel="rgbw"``) saturated colours also top out below the white's level, because the white
   subpixel carries part of every neutral's light.
2. **Light that FALLS with heat.** The panel warms toward the power it is asked for and loses
   ``heat_droop`` of its light when fully warm: luminance drift with (nearly) no change of balance,
   which a channel-balance drift watch cannot see.
3. **Static dimming.** A picture that has not changed for ``static_after_s`` seconds is dimmed
   toward ``static_floor`` (TPC / ASBL): the panel punishes a long hold of one patch.
4. **Wear.** ``ledger`` counts what a run did to the panel: every read, the highest power asked
   for, the light-seconds accumulated, the longest hold of one picture, and what was on screen
   when nothing was being measured (``park``).

Deterministic; time comes from the injected ``clock`` (seconds), one tick per read by default.
"""

from __future__ import annotations

from typing import Any, Callable, Optional

from .engine.patches import Transfer
from .measure_loop import MeasurePatch, Reading, SyntheticPanel

__all__ = ["OledSyntheticPanel"]


class OledSyntheticPanel:
    def __init__(self, *, transfer: Transfer, peak_nits: float = 800.0, power_limit: float = 0.25,
                 window_area_pct: float = 100.0, subpixel: str = "rgbw", white_boost: float = 0.35,
                 heat_droop: float = 0.05, thermal_rate: float = 0.05,
                 static_after_s: Optional[float] = None, static_floor: float = 0.7,
                 static_rate: float = 0.1, read_seconds: float = 1.0,
                 clock: Optional[Callable[[], float]] = None) -> None:
        self.transfer = transfer
        self.peak_nits = float(peak_nits)
        self.power_limit = float(power_limit)
        self.window_area_pct = float(window_area_pct)
        self.subpixel = subpixel
        self.white_boost = float(white_boost)
        self.heat_droop = float(heat_droop)
        self.thermal_rate = float(thermal_rate)
        self.static_after_s = static_after_s
        self.static_floor = float(static_floor)
        self.static_rate = float(static_rate)
        self.read_seconds = float(read_seconds)
        self._clock = clock
        self._t = 0.0
        self.temp = 0.0
        self._ideal = SyntheticPanel(
            transfer=transfer, start_temp=1.0, cold_blue_gain=1.0,
            **({"native_white_nits": self.peak_nits} if transfer.kind == "pq" else {"white_nits": self.peak_nits}))
        self._held_rgb: Optional[tuple[int, int, int]] = None
        self._held_since = 0.0
        self._static_scale = 1.0
        self.ledger: dict[str, Any] = {"reads": 0, "max_power": 0.0, "max_cv": 0, "light_seconds": 0.0,
                                       "longest_hold_s": 0.0, "limited_reads": 0, "static_dimmed_reads": 0}

    # -- time ---------------------------------------------------------------
    def _now(self) -> float:
        if self._clock is not None:
            return float(self._clock())
        self._t += self.read_seconds
        return self._t

    # -- the panel ------------------------------------------------------------
    def window_fraction(self) -> float:
        return max(0.0, min(1.0, self.window_area_pct / 100.0))

    def __call__(self, patch: MeasurePatch) -> Reading:
        now = self._now()
        ideal = self._ideal(patch)
        x, y, z = ideal.xyz
        # 1a. a WRGB panel's saturated colours stop short of the white's level
        if self.subpixel == "rgbw":
            top, low = max(patch.signal), min(patch.signal)
            saturation = (top - low) / top if top > 0 else 0.0
            colour_scale = 1.0 - (self.white_boost / (1.0 + self.white_boost)) * saturation
            x, y, z = x * colour_scale, y * colour_scale, z * colour_scale
        # 1b. the power limiter
        power = (y / self.peak_nits) * self.window_fraction() if self.peak_nits > 0 else 0.0
        scale = 1.0
        if power > self.power_limit > 0.0:
            scale = self.power_limit / power
            self.ledger["limited_reads"] += 1
        # 2. heat: toward the power actually emitted, and the light falls with it
        emitted = min(power, self.power_limit) / self.power_limit if self.power_limit > 0 else 0.0
        self.temp += (emitted - self.temp) * self.thermal_rate
        scale *= 1.0 - self.heat_droop * max(0.0, min(1.0, self.temp))
        # 3. static dimming
        rgb = tuple(int(c) for c in patch.rgb)
        if rgb != self._held_rgb:
            self._held_rgb, self._held_since, self._static_scale = rgb, now, 1.0
        held = now - self._held_since
        if self.static_after_s is not None and held > self.static_after_s and max(rgb) > 0:
            self._static_scale += (self.static_floor - self._static_scale) * self.static_rate
            self.ledger["static_dimmed_reads"] += 1
        scale *= self._static_scale
        x, y, z = x * scale, y * scale, z * scale
        # 4. wear
        led = self.ledger
        led["reads"] += 1
        led["max_power"] = max(led["max_power"], round(power, 6))
        led["max_cv"] = max(led["max_cv"], max(rgb))
        led["light_seconds"] += y * self.window_fraction() * self.read_seconds
        led["longest_hold_s"] = max(led["longest_hold_s"], held)
        total = x + y + z
        yxy = (y, x / total, y / total) if total > 0 else (0.0, 0.0, 0.0)
        return Reading(xyz=(x, y, z), yxy=yxy, ok=True)

"""What lights a panel, and what follows from it for a measurement run.

A measurement run treats a panel as a thing that warms, dims and wears. How it does so depends on
where its light comes from:

* ``local``    a backlight dimmed in zones (mini-LED / FALD). Heat follows the brightest subpixel
               demand of what is on screen; a hot zone is a bright zone. The class the loop was
               built on (PA32UCXR).
* ``global``   one backlight for the whole panel (edge-lit, or a zone-less direct backlight). The
               backlight burns the same whatever the picture shows: content is not a thermal load.
* ``emissive`` every subpixel is its own light (WOLED, QD-OLED). Light FALLS as it heats, a power
               limiter (ABL) dims the whole picture by how much of it is lit, a static picture is
               dimmed after a while, and light is wear: there is no such thing as a harmless soak.
* ``unknown``  nothing says. Treated as ``local`` (the behaviour before this module), so a profile
               that names no technology runs exactly as it did.

The class is read from the profile's display entry, an object or a mapping, every field optional:
``panel.emission`` (``backlight_local`` / ``backlight_global`` / ``oled`` ...), ``panel.subpixel``
(``rgb`` / ``rgbw``) and ``panel.abl`` when the profile carries them. Where ``panel.emission`` is
not stated the class is the ONE inference of the harness, :func:`dlc.calibration_profile.panel_class`
(``panel.tech`` by whole words, the zone count): what the profile stamps on a digest is what a run
acts on. A tech naming an LCD family without local dimming ("White-LED IPS") is therefore a
``global`` backlight here too, and the viewing-state model is refused for it.

Everything a run derives from the class is in :class:`ThermalPolicy` and :func:`load_fraction`, so
the rule for a class is written once and each consumer (the soak, the characterize thermal phase,
the drift watch, the viewing model, the idle park) asks for it.
"""

from __future__ import annotations

from dataclasses import asdict, dataclass
from types import SimpleNamespace
from typing import Any, Mapping, Optional, Sequence

from .calibration_profile import panel_class as _profile_panel_class

__all__ = ["PanelClass", "ThermalPolicy", "panel_class", "thermal_policy", "load_fraction",
           "soak_content", "viewing_law_refusal", "EMISSIVE_DRIFT_LUMINANCE", "EMISSIVE_WINDOW_AREA_PCT"]

LOCAL, GLOBAL, EMISSIVE, UNKNOWN = "local", "global", "emissive", "unknown"
# The profile's emission classes (dlc.calibration_profile.PANEL_EMISSION_CLASSES) as the classes here.
_EMISSION_BY_PROFILE_CLASS: dict[Optional[str], str] = {
    "backlight_local": LOCAL, "backlight_global": GLOBAL, "oled": EMISSIVE, None: UNKNOWN}

# An emissive panel's light drifts in LUMINANCE (heat, the limiter, static dimming), which a
# channel-balance watch cannot see. The watch trips when the neutral reference has moved by this
# fraction: about 1.5 just-visible steps at 100 nits (one step = 1.39 %, docs/practical-thresholds.md),
# and well clear of what a settled panel's reference does (PA32UCXR: 0.5 % in half an hour).
EMISSIVE_DRIFT_LUMINANCE = 0.02
# The window an emissive panel is measured in when nothing else names one (the TV-calibration
# default: small enough that the limiter stays out of the way).
EMISSIVE_WINDOW_AREA_PCT = 10.0


@dataclass(frozen=True)
class PanelClass:
    """The light source of a panel as far as the profile tells it. ``source`` names the field the
    class came from, so a digest can say why a run was treated the way it was."""

    emission: str = UNKNOWN                  # local | global | emissive | unknown
    subpixel: Optional[str] = None           # "rgb" | "rgbw" | None (not stated)
    abl: Optional[bool] = None               # a power limiter is stated present / absent / not stated
    source: str = "default"

    @property
    def is_emissive(self) -> bool:
        return self.emission == EMISSIVE

    @property
    def has_power_limiter(self) -> bool:
        """An emissive panel has one unless the profile says otherwise; a backlit panel only when
        the profile says so."""
        return bool(self.abl) if self.abl is not None else self.is_emissive

    def as_dict(self) -> dict[str, Any]:
        return asdict(self)


def _field(obj: Any, name: str) -> Any:
    if obj is None:
        return None
    if isinstance(obj, Mapping):
        return obj.get(name)
    return getattr(obj, name, None)


def _emission_from_text(text: Any) -> Optional[str]:
    t = str(text or "").strip().lower().replace("-", "_").replace(" ", "_")
    if not t:
        return None
    if "oled" in t or "emissive" in t or t in ("self", "microled", "micro_led"):
        return EMISSIVE
    if "local" in t or "fald" in t or "mini" in t or "zone" in t:
        return LOCAL
    if "global" in t or "edge" in t or t in ("backlight", "backlight_none", "none", "lcd", "led"):
        return GLOBAL
    return None


def _subpixel_from_text(text: Any) -> Optional[str]:
    t = str(text or "").strip().lower().replace("-", "").replace("_", "")
    if not t:
        return None
    if t in ("rgbw", "wrgb", "woled", "white"):
        return "rgbw"
    if t in ("rgb", "qdoled", "qd", "stripe", "triangle", "pentile"):
        return "rgb"
    return t


def panel_class(display: Any) -> PanelClass:
    """The :class:`PanelClass` of a profile's display entry (an object or a mapping; ``None`` and
    anything unreadable give the ``unknown`` class).

    A stated ``panel.emission`` wins. Without one the class is the profile's own reading of
    ``panel.tech`` and the zone count (:func:`dlc.calibration_profile.panel_class`, whole words of
    the tech string), for an object and a mapping alike, so "White-LED IPS" is a global backlight
    here exactly as it is in the profile's digest stamp; then the older ``is_emissive`` hint; then
    a zone count of one or none (one backlight)."""
    panel = _field(display, "panel")
    abl = _field(panel, "abl")
    abl = bool(abl) if isinstance(abl, (bool, int)) and abl is not None else None
    tech = _field(panel, "tech")
    zones = _field(panel, "backlight_zones")
    if zones is None:
        zones = _field(display, "backlight_zones")
    try:
        zones_n = int(zones) if zones is not None else None
    except (TypeError, ValueError):
        zones_n = None
    # The profile's inference, asked for the tech and the zone count only (the stated values are
    # read here, more tolerantly than the loaded schema needs).
    inferred = _profile_panel_class(SimpleNamespace(panel=SimpleNamespace(
        tech=tech, backlight_zones=zones_n, emission=None, subpixel=None, abl=None)))
    subpixel = _subpixel_from_text(_field(panel, "subpixel")) or inferred["subpixel"]
    by_profile = _EMISSION_BY_PROFILE_CLASS[inferred["emission"]]

    stated = _emission_from_text(_field(panel, "emission"))
    if stated is not None:
        return PanelClass(emission=stated, subpixel=subpixel, abl=abl, source="panel.emission")
    if by_profile == EMISSIVE:
        return PanelClass(emission=EMISSIVE, subpixel=subpixel, abl=abl, source="panel.tech")
    if _field(display, "is_emissive") is True:
        return PanelClass(emission=EMISSIVE, subpixel=subpixel, abl=abl, source="is_emissive")
    if by_profile != UNKNOWN:
        zoned = by_profile == LOCAL and zones_n is not None and zones_n > 1
        return PanelClass(emission=by_profile, subpixel=subpixel, abl=abl,
                          source="backlight_zones" if zoned else "panel.tech")
    if zones_n is not None:                                  # a count of one (or none): one backlight
        return PanelClass(emission=GLOBAL, subpixel=subpixel, abl=abl, source="backlight_zones")
    return PanelClass(subpixel=subpixel, abl=abl)


@dataclass(frozen=True)
class ThermalPolicy:
    """How a run treats the panel's heat and light, by class.

    ``allow_soak`` / ``k_start``   whether heat may be injected ahead of a stage, and the scale.
    ``soak_own_content``           soak with the run's own patches (True) or with a neutral
                                   stand-in of each patch's brightest channel (False).
    ``drift_luminance``            the luminance move of the neutral reference that trips the drift
                                   watch (a fraction), or None: balance only.
    ``park``                       what an idle panel shows: "black" or "mid".
    ``window_area_pct``            the window to measure in when the profile names none, or None.
    """

    emission: str
    allow_soak: bool
    k_start: float
    soak_own_content: bool
    drift_luminance: Optional[float]
    park: str
    window_area_pct: Optional[float]

    def as_dict(self) -> dict[str, Any]:
        return asdict(self)


def thermal_policy(cls: PanelClass, *, k_start: float = 1.6) -> ThermalPolicy:
    """The class's defaults. ``k_start`` is the caller's soak scale for a panel that may be soaked;
    an emissive panel gets 1.0 whatever is passed."""
    if cls.is_emissive:
        # Observe the warm-in at the run's own load; never drive the panel above its content, never
        # hold a bright picture on it while nothing is being read.
        return ThermalPolicy(emission=EMISSIVE, allow_soak=False, k_start=1.0, soak_own_content=True,
                             drift_luminance=EMISSIVE_DRIFT_LUMINANCE, park="black",
                             window_area_pct=EMISSIVE_WINDOW_AREA_PCT)
    return ThermalPolicy(emission=cls.emission, allow_soak=True, k_start=float(k_start),
                         soak_own_content=False,
                         drift_luminance=(EMISSIVE_DRIFT_LUMINANCE if cls.has_power_limiter else None),
                         park="mid", window_area_pct=None)


def load_fraction(rgb: Sequence[float], *, max_cv: float, emission: str,
                  window_area_pct: Optional[float] = 100.0) -> float:
    """The thermal / power load one patch puts on the panel, 0..1, by class:

    * ``local`` (and ``unknown``): the brightest channel's code fraction. A zone's backlight follows
      the brightest subpixel demand, so a full blue loads the zone like a full white.
    * ``global``: 1.0. The backlight does not follow the picture.
    * ``emissive``: the brightest channel's code fraction times the window's share of the screen
      (LG's definition of picture level; it also fits a QD-OLED, whose white is R + G + B). The
      limiter acts on this number: a full white in a 10 % window is a 10 % load.
    """
    if emission == GLOBAL:
        return 1.0
    top = max((float(c) for c in rgb), default=0.0)
    frac = max(0.0, min(1.0, top / float(max_cv))) if max_cv else 0.0
    if emission == EMISSIVE:
        area = 100.0 if window_area_pct is None else float(window_area_pct)
        return frac * max(0.0, min(1.0, area / 100.0))
    return frac


def soak_content(patches: Sequence[Sequence[int]], *, own_content: bool) -> list[tuple[int, int, int]]:
    """What a soak shows for a patch set. A backlit panel gets the neutral stand-in ``(m, m, m)`` of
    each patch's brightest channel: the same backlight energy, and a neutral picture that cannot
    read as a channel drift on the neutral reference. An emissive panel gets the patches themselves:
    the stand-in would light subpixels the run never lights (a blue patch as a white one), which is
    more power, a harder limiter and wear the run does not need."""
    if own_content:
        return [(int(p[0]), int(p[1]), int(p[2])) for p in patches]
    return [(m, m, m) for m in (int(max(p)) for p in patches)]


def viewing_law_refusal(cls: PanelClass, *, fitted_for_display: bool, basis: str) -> Optional[str]:
    """Why the viewing-state thermal model may not be used for this panel, or None when it may.

    The model is a fit of ONE panel (``basis``). On a panel of another class it is wrong in kind:
    an emissive panel's load is not its brightest channel and its light falls with heat; a global
    backlight has no content-driven load at all. Without a law fitted for the display those two
    classes are refused. A local-dimming or unstated panel keeps the model as before (it is opt-in
    and its basis is on the seam)."""
    if fitted_for_display:
        return None
    if cls.is_emissive:
        return (f"the viewing-state thermal model is {basis}; an emissive panel's load and its "
                "response to heat are of another kind, and no law has been fitted for this display")
    if cls.emission == GLOBAL:
        return (f"the viewing-state thermal model is {basis}; a global backlight has no "
                "content-driven thermal load, and no law has been fitted for this display")
    return None

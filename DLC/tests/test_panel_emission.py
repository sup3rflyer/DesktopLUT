"""The panel class (what lights the panel) and what a run derives from it (dlc.panel_emission).

Read without the profile's schema: an object or a mapping, every field optional, so a profile with
or without ``panel.emission`` / ``panel.subpixel`` / ``panel.abl`` gives a class."""

from __future__ import annotations

from types import SimpleNamespace

import pytest

from dlc.engine.patches import Transfer, patch_energy, sort_patches
from dlc.panel_emission import (EMISSIVE_DRIFT_LUMINANCE, EMISSIVE_WINDOW_AREA_PCT, PanelClass, load_fraction,
                                panel_class, soak_content, thermal_policy, viewing_law_refusal)


def _display(**panel):
    return SimpleNamespace(panel=SimpleNamespace(**panel))


def test_a_profile_without_the_new_fields_runs_as_before():
    # Nothing names a technology: unknown. A backlit technology is read from the tech string (below);
    # either way the run's thermal handling is what it was before the class existed.
    for display, emission in ((None, "unknown"), (object(), "unknown"), ({}, "unknown"), (_display(), "unknown"),
                              (_display(tech="Nova panel"), "unknown"), (_display(tech="mini-LED IPS"), "local"),
                              ({"panel": {"tech": "IPS"}}, "global")):
        cls = panel_class(display)
        assert cls.emission == emission and not cls.is_emissive and not cls.has_power_limiter
        policy = thermal_policy(cls, k_start=1.6)
        assert policy.allow_soak and policy.k_start == 1.6 and not policy.soak_own_content
        assert policy.drift_luminance is None and policy.park == "mid" and policy.window_area_pct is None


@pytest.mark.parametrize("panel, emission, subpixel, source", [
    ({"tech": "White-LED IPS"}, "global", "rgb", "panel.tech"),
    ({"tech": "VA"}, "global", "rgb", "panel.tech"),
    ({"tech": "mini-LED IPS"}, "local", "rgb", "panel.tech"),
    ({"tech": "IPS", "backlight_zones": 1152}, "local", "rgb", "backlight_zones"),
    ({"tech": "IPS FALD"}, "local", "rgb", "panel.tech"),
    ({"tech": "WOLED"}, "emissive", "rgbw", "panel.tech"),
    ({"tech": "QD-OLED"}, "emissive", "rgb", "panel.tech"),
    ({"tech": "Nova panel"}, "unknown", None, "default"),        # "va" inside a word is not VA
])
def test_the_class_is_the_profiles_own_reading_of_the_tech_for_an_object_and_a_mapping(panel, emission, subpixel,
                                                                                       source):
    """Red-team 2026-12-15: the profile read "White-LED IPS" as a global backlight while this module
    called it unknown, so the two disagreed about one display. One inference now, for the profile's
    own display object, a duck-typed one and a plain mapping."""
    from dlc import calibration_profile as cp

    profile_display = cp.DisplayConfig(name="Panel", desktoplut_monitor=0, argyll_display=1,
                                       panel=cp.PanelInfo(**panel))
    stamped = cp.panel_class(profile_display)["emission"]
    assert {"backlight_local": "local", "backlight_global": "global", "oled": "emissive", None: "unknown"}[
        stamped] == emission
    for display in (profile_display, _display(**panel), {"panel": dict(panel)}):
        cls = panel_class(display)
        assert (cls.emission, cls.subpixel, cls.source) == (emission, subpixel, source)
    assert panel_class(profile_display).is_emissive == profile_display.is_emissive


def test_a_global_backlight_read_from_the_tech_is_refused_the_viewing_model():
    cls = panel_class({"panel": {"tech": "White-LED IPS"}})
    why = viewing_law_refusal(cls, fitted_for_display=False, basis="a fit of one mini-LED panel")
    assert why and "global backlight" in why
    assert viewing_law_refusal(cls, fitted_for_display=True, basis="a fit of this display") is None
    # the owner's stated class outranks the tech string, both ways
    stated_local = panel_class({"panel": {"tech": "White-LED IPS", "emission": "backlight_local"}})
    assert viewing_law_refusal(stated_local, fitted_for_display=False, basis="x") is None
    stated_global = panel_class({"panel": {"tech": "mini-LED IPS", "backlight_zones": 2304,
                                           "emission": "backlight_global"}})
    assert stated_global.emission == "global" and stated_global.source == "panel.emission"


@pytest.mark.parametrize("stated, expected", [
    ("oled", "emissive"), ("OLED", "emissive"), ("emissive", "emissive"), ("qd-oled", "emissive"),
    ("backlight_local", "local"), ("mini-led", "local"), ("FALD", "local"),
    ("backlight_global", "global"), ("edge", "global"), ("backlight", "global"),
])
def test_the_stated_emission_wins(stated, expected):
    # ... even over a tech string that says otherwise
    cls = panel_class(_display(emission=stated, tech="QD-OLED" if expected != "emissive" else "IPS"))
    assert cls.emission == expected and cls.source == "panel.emission"
    assert panel_class({"panel": {"emission": stated}}).emission == expected


def test_the_older_hints_still_name_an_oled():
    cls = panel_class(_display(tech="WOLED"))
    assert cls.is_emissive and cls.source == "panel.tech" and cls.subpixel == "rgbw"
    assert panel_class(_display(tech="QD-OLED")).subpixel == "rgb"           # the profile's reading of the tech
    assert panel_class(_display(tech="OLED")).subpixel is None               # an OLED of no named kind: not guessed
    assert panel_class(SimpleNamespace(panel=None, is_emissive=True)).source == "is_emissive"
    # the hint outranks a zone count, as it did
    assert panel_class(SimpleNamespace(panel=SimpleNamespace(backlight_zones=2304), is_emissive=True)).is_emissive
    assert panel_class(_display(backlight_zones=2304)).emission == "local"
    assert panel_class(_display(backlight_zones=2304)).source == "backlight_zones"
    assert panel_class(_display(backlight_zones=1)).emission == "global"
    assert panel_class(_display(backlight_zones="many")).emission == "unknown"


def test_subpixel_and_power_limiter():
    assert panel_class(_display(emission="oled", subpixel="WRGB")).subpixel == "rgbw"
    assert panel_class(_display(emission="oled", subpixel="rgb")).subpixel == "rgb"
    assert panel_class(_display(emission="oled")).has_power_limiter                 # an OLED has one ...
    assert not panel_class(_display(emission="oled", abl=False)).has_power_limiter  # ... unless told not
    assert not panel_class(_display(emission="backlight_local")).has_power_limiter
    limited_lcd = panel_class(_display(emission="backlight_local", abl=True))
    assert limited_lcd.has_power_limiter
    # A backlit panel with a stated limiter is still soaked as before; its light is watched as well.
    policy = thermal_policy(limited_lcd)
    assert policy.allow_soak and policy.k_start == 1.6 and policy.drift_luminance == EMISSIVE_DRIFT_LUMINANCE


def test_an_emissive_panel_is_never_soaked_whatever_scale_is_asked_for():
    policy = thermal_policy(panel_class(_display(emission="oled")), k_start=1.6)
    assert not policy.allow_soak and policy.k_start == 1.0
    assert policy.soak_own_content and policy.park == "black"
    assert policy.drift_luminance == EMISSIVE_DRIFT_LUMINANCE
    assert policy.window_area_pct == EMISSIVE_WINDOW_AREA_PCT
    assert policy.as_dict()["emission"] == "emissive"


def test_load_by_class():
    blue, white, grey = (0, 0, 1023), (1023, 1023, 1023), (512, 512, 512)
    # local dimming: the brightest channel drives the zone, wherever it is and however big the window
    assert load_fraction(blue, max_cv=1023, emission="local") == 1.0
    assert load_fraction(grey, max_cv=1023, emission="unknown", window_area_pct=10) == pytest.approx(512 / 1023)
    # a global backlight burns the same whatever is shown
    assert load_fraction((0, 0, 0), max_cv=1023, emission="global") == 1.0
    # emissive: picture level = brightest channel x the window's share of the screen
    assert load_fraction(white, max_cv=1023, emission="emissive", window_area_pct=10) == pytest.approx(0.10)
    assert load_fraction(white, max_cv=1023, emission="emissive", window_area_pct=100) == 1.0
    assert load_fraction(blue, max_cv=1023, emission="emissive", window_area_pct=25) == pytest.approx(0.25)
    assert load_fraction(grey, max_cv=1023, emission="emissive", window_area_pct=None) == pytest.approx(512 / 1023)
    assert load_fraction((0, 0, 0), max_cv=1023, emission="emissive") == 0.0
    assert load_fraction((2000, 0, 0), max_cv=1023, emission="local") == 1.0       # clamped
    assert load_fraction((5, 5, 5), max_cv=0, emission="local") == 0.0


def test_the_load_ranks_patches_as_the_thermal_order_does():
    """The thermal patch order balances the brightest channel's light (engine.patches.patch_energy).
    The emissive load is the brightest channel's code times a window share that is one number for a
    run, so it ranks every patch set the same way: the order needs no class of its own."""
    transfer = Transfer.pq(10)
    patches = [(0, 0, 0), (200, 100, 50), (50, 700, 60), (1023, 1023, 1023), (10, 20, 400), (512, 512, 512)]
    by_energy = sorted(patches, key=lambda p: patch_energy(p, transfer))
    for emission, window in (("local", 100.0), ("emissive", 10.0), ("emissive", 100.0)):
        by_load = sorted(patches, key=lambda p: load_fraction(p, max_cv=1023, emission=emission,
                                                              window_area_pct=window))
        assert by_load == by_energy
    assert sorted(sort_patches(patches, "thermal", transfer)) == sorted(patches)


def test_soak_content():
    patches = [(10, 20, 400), (512, 512, 512), (0, 0, 0)]
    assert soak_content(patches, own_content=False) == [(400, 400, 400), (512, 512, 512), (0, 0, 0)]
    assert soak_content(patches, own_content=True) == patches
    assert soak_content([], own_content=True) == []


def test_the_viewing_model_is_refused_where_it_is_wrong_in_kind():
    basis = "a fit of one mini-LED panel"
    oled = PanelClass(emission="emissive")
    why = viewing_law_refusal(oled, fitted_for_display=False, basis=basis)
    assert why and basis in why and "emissive" in why
    assert "global backlight" in viewing_law_refusal(PanelClass(emission="global"), fitted_for_display=False,
                                                     basis=basis)
    # a law fitted for the display lifts it; a local-dimming or unstated panel keeps the model as before
    assert viewing_law_refusal(oled, fitted_for_display=True, basis=basis) is None
    for emission in ("local", "unknown"):
        assert viewing_law_refusal(PanelClass(emission=emission), fitted_for_display=False, basis=basis) is None

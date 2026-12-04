"""Kachel-Typ "shelly": Shelly-Steckdose bzw. -Relais (an/aus) oder Shelly-Energiemesser (nur Anzeige), lokal.

Steckdose: tippen = an/aus, Drehknopf ("Kachel einstellen") rechts = an, links = aus. Zeigt Zustand und Leistung.
Energiemesser (z. B. Pro 3EM): zeigt die Gesamtleistung, Tippen fragt sofort neu ab.
Geräte suchen und anhaken: Bereich „SmartHome“ -> „Shelly suchen“.
"""

import logging

import plugin_api
import shelly
from plugin_api import Field, LiveTileType
from plugins.live import DIM, GREEN, TRACK, WHITE, YELLOW, canvas, fit_text

log = logging.getLogger("pcdeck")


def _watts(p):
    if p is None:
        return ""
    p = float(p)
    return f"{p / 1000:.1f} kW".replace(".", ",") if abs(p) >= 10000 else f"{round(p)} W"


def _plug_img(on, power, offline):
    img, d = canvas()
    col = DIM if offline else (GREEN if on else TRACK)
    d.rounded_rectangle((12, 4, 52, 44), 10, outline=col, width=3, fill=None)
    d.ellipse((18, 10, 46, 38), outline=col, width=3)
    hole = WHITE if on and not offline else DIM
    d.ellipse((24, 21, 29, 26), fill=hole)
    d.ellipse((35, 21, 40, 26), fill=hole)
    if offline:
        text = "?"
    elif on:
        text = _watts(power) or "AN"
    else:
        text = "AUS"
    d.text((32, 55), text, font=fit_text(d, text, 58, 14), fill=GREEN if on and not offline else
           (DIM if offline else WHITE), anchor="mm")
    return img


def _meter_img(power, offline):
    img, d = canvas()
    col = DIM if offline else YELLOW
    d.polygon([(36, 3), (17, 27), (30, 27), (25, 45), (46, 19), (33, 19)], fill=col)
    text = "?" if offline else (_watts(power) or "–")
    d.text((32, 55), text, font=fit_text(d, text, 60, 14), fill=DIM if offline else WHITE, anchor="mm")
    return img


class Shelly(LiveTileType):
    id = "shelly"
    name = "Shelly (Steckdose, Energiemesser)"
    fields = [Field("host", "IP-Adresse:", width=20)]
    rotatable = True

    def is_valid(self, tile):
        return bool(tile.get("host"))

    def prepare(self, tile):
        d = shelly.probe(tile.get("host", "").strip())
        if d:
            tile["gen"], tile["kind"] = d["gen"], d["kind"] or "switch"
            tile["device_name"] = tile.get("device_name") or d["name"] or d["model"]
        return tile

    def _dev(self, tile):
        return tile.get("host", ""), int(tile.get("gen") or 2)

    def poll(self, tile, ctx):
        st = shelly.status(*self._dev(tile))
        if st is None:
            return ("offline",)
        power = None if st["power"] is None else round(float(st["power"]))
        return ("ok", st["on"], power)

    def render(self, tile, state, ctx):
        name = tile.get("device_name") or "Shelly"
        offline = bool(state) and state[0] == "offline"
        ok = bool(state) and not offline
        if tile.get("kind") == "em":
            return _meter_img(state[2] if ok else None, offline), name
        return _plug_img(bool(state[1]) if ok else False, state[2] if ok else None, offline), name

    def _do(self, tile, ctx, fn, *args):
        try:
            fn(*self._dev(tile), *args)
        except shelly.ShellyError as e:
            log.error("Shelly: %s", e)
            if ctx and ctx.link:
                ctx.link.request_osd(None, "Shelly: nicht erreichbar")
            return
        if ctx and ctx.link:
            ctx.link.request_live_update(0.3)

    def on_press(self, tile, ctx):
        if tile.get("kind") == "em":
            if ctx and ctx.link:
                ctx.link.request_live_update(0)
            return
        self._do(tile, ctx, shelly.toggle)

    def on_rotate(self, tile, ctx, steps):
        if tile.get("kind") != "em":
            self._do(tile, ctx, shelly.set_on, steps > 0)

    def on_knob_press(self, tile, ctx):
        self.on_press(tile, ctx)

    def knob_osd(self, tile):
        st = shelly.status(*self._dev(tile), max_age=0)
        name = tile.get("device_name") or "Shelly"
        if st is None:
            return None, f"{name}: nicht erreichbar"
        if st["on"] is None:
            return None, f"{name}: {_watts(st['power'])}"
        return None, f"{name}: {'an' if st['on'] else 'aus'}"


plugin_api.register(Shelly())

"""Drehknopf am Deck (ab Firmware 10): Drehen und Drücken je nach Programm im Vordergrund.

Das Deck meldet "ROT +n" / "ROT -n" (Rasten, + = im Uhrzeigersinn), ab FW 11 "ROTP +n" (gedrückt
gedreht), "KNOB" (kurz gedrückt) und "KNOBLONG" (ab 0,6 s). Zweimal schnell "KNOB" (0,4 s) erkennt die App
als Doppeldruck (ab App 1.11.7). Pro Deck steht unter "knob" eine
Standard-Belegung und je Programm ein eigenes Preset:

    "knob": {"default": {...}, "apps": {"discord.exe": {...}, "msedge.exe": {...}}}

Seiten blättern und Kacheln auslösen erledigt der DeckLink selbst (braucht die Verbindung);
alles andere läuft hier nacheinander in einem eigenen Thread, damit die Verbindung nie wartet.
"""

import ctypes
import logging
import queue
import subprocess
import threading
import time

import winaudio
import winctl
import winkeys

log = logging.getLogger("pcdeck")

# Aktionen fürs Drehen (auch gedrückt drehen) und fürs Drücken: (id, Anzeige im Dialog)
ROT_ACTIONS = [("volume", "Lautstärke (System)"), ("app_volume", "Lautstärke des Programms"),
               ("output", "Ausgabegerät wechseln"), ("scroll", "Scrollen"), ("hscroll", "Seitlich scrollen"),
               ("zoom", "Zoomen (Strg + Mausrad)"), ("pages", "Seiten am Deck blättern"),
               ("keys", "Tastenkürzel"), ("tile", "Kachel einstellen (z. B. Rollladen)"), ("off", "Aus")]
PRESS_ACTIONS = [("mute", "Ton stumm / an"), ("mic_mute", "Mikrofon stumm / an"), ("play_pause", "Play / Pause"),
                 ("next", "Nächster Titel"), ("prev", "Voriger Titel"),
                 ("screenshot", "Screenshot (Ausschnitt, Win+Umschalt+S)"), ("output", "Nächstes Ausgabegerät"),
                 ("tile", "Kachel auslösen"), ("page1", "Seite 1 zeigen"), ("keys", "Tastenkürzel"),
                 ("sleep", "Energie sparen (10 s, Drücken = abbrechen)"), ("shutdown", "Herunterfahren (10 s, Drücken = abbrechen)"),
                 ("off", "Aus")]
DOUBLE_S = 0.4      # zweiter Druck innerhalb dieser Zeit = Doppeldruck
SHUTDOWN_S = 10     # Countdown vor dem Herunterfahren bzw. Energie sparen
LINK_ACTIONS = {"pages", "page1", "tile"}  # führt der DeckLink aus
# Countdown-Arten: (Wort im Countdown, Name für "... abgebrochen") und shutdown.exe-Argumente
COUNTDOWN = {"shutdown": ("Aus", "Herunterfahren"), "off": ("Aus", "Herunterfahren"),
             "restart": ("Neustart", "Neustart"), "sleep": ("Standby", "Energie sparen")}
SHUTDOWN_ARGS = {"shutdown": ["/s", "/t", "0"], "off": ["/s", "/f", "/t", "0"], "restart": ["/r", "/f", "/t", "0"]}

DEFAULT_PRESET = {"rot": "volume", "rotp": "output", "press": "mute", "long": "shutdown", "double": "sleep",
                  "step": 2, "app": "", "devices": [], "devices_names": {},
                  "keys_left": "", "keys_right": "", "keysp_left": "", "keysp_right": "",
                  "keys_press": "", "keys_long": "", "keys_double": "", "tile_press": "", "tile_long": "",
                  "tile_double": "", "tile_rot": ""}
PRESS_KINDS = ("press", "long", "double")  # kurz, lang, doppelt
VK_PLAY_PAUSE, VK_NEXT, VK_PREV = 0xB3, 0xB0, 0xB1
SCREENSHOT = [0x5B, 0x10, 0x53]  # Win+Umschalt+S
MAX_REPEAT = 20  # Tastenkürzel/Mausrad je Meldung höchstens so oft (sehr schnelles Drehen)

# alte Belegung (FW 10, ein fester Modus) -> Preset
_OLD_MODES = {"volume": {"rot": "volume", "press": "mute", "long": "off"},
              "pages": {"rot": "pages", "press": "page1", "long": "off"},
              "media": {"rot": "volume", "press": "play_pause", "long": "next"},
              "keys": {"rot": "keys", "press": "keys", "long": "keys"},
              "off": {"rot": "off", "rotp": "off", "press": "off", "long": "off"}}


def preset(p):
    """Preset mit Standardwerten ergänzt."""
    out = dict(DEFAULT_PRESET)
    out.update(p or {})
    return out


def settings(cfg):
    """{"default": preset, "apps": {programm klein: preset}} eines Decks (alte Einstellung wird übernommen)."""
    k = dict((cfg or {}).get("knob") or {})
    if "mode" in k:  # Stand FW 10: ein Modus für alles
        old = dict(k)
        k = {"default": dict(old, **_OLD_MODES.get(old.pop("mode"), {}))}
    return {"default": preset(None),  # Standard ist fest (ab App 1.10.7); eigene Belegung je Programm
            "apps": {a.lower(): preset(p) for a, p in (k.get("apps") or {}).items()}}


_last_choice = [None]


def active_preset(cfg):
    """(Programm im Vordergrund oder None, gültiges Preset): Preset des Programms, sonst die Standard-Belegung.
    Gehört das Fenster einem Hilfsprozess (z. B. steamwebhelper.exe), zählt das Programm, das ihn
    gestartet hat (steam.exe)."""
    s = settings(cfg)
    exe, pid = winctl.foreground_app()
    name = None
    if exe and exe in s["apps"]:
        name = exe
    elif pid:
        name = next((a for a in winctl.ancestors(pid) if a in s["apps"]), None)
    choice = (exe, name)
    if choice != _last_choice[0]:
        _last_choice[0] = choice
        log.info("Drehknopf: %s -> %s", exe or "?", f"Preset {name}" if name else "Standard")
    return (name or exe), (s["apps"][name] if name else s["default"])


def parse_tile(ref):
    """'2:5' -> (seite 2, platz 5) (0-basiert) oder None."""
    try:
        p, i = (int(x) for x in str(ref).split(":"))
        return p, i
    except ValueError:
        return None


def _short(name):
    return name.split(" (")[0] if name else "?"


class Worker:
    """Führt Drehknopf-Aktionen der Reihe nach aus (eigener Thread pro Deck).

    osd(prozent oder None, text): Wert-Anzeige auf dem Deck (vom DeckLink, ab FW 11)."""

    def __init__(self, osd=None):
        self.osd = osd or (lambda pct, text: None)
        self.jobs = queue.Queue()
        self._shown = ("", 0.0)  # zuletzt angezeigte Aktion (Text, Zeit)
        self._shutdown = None    # laufender Countdown: threading.Event zum Abbrechen
        threading.Thread(target=self._run, daemon=True).start()

    # -- Herunterfahren / Energie sparen (beide mit Countdown am Deck)
    def cancel_shutdown(self):
        """Countdown läuft? Dann abbrechen (True) – jeder Druck am Knopf bricht ab."""
        cd = self._shutdown
        if cd is None:
            return False
        cd[0].set()
        self._shutdown = None
        self.osd(None, COUNTDOWN[cd[1]][1] + " abgebrochen")
        log.info("Countdown %s abgebrochen", cd[1])
        return True

    def start_countdown(self, kind):
        """Big-Deck-Tasten (SYS): "sleep", "restart" oder "off" (erzwungen, ohne Speichern)."""
        if self._shutdown is None:
            self._start_countdown(kind)

    def _start_countdown(self, kind):
        """kind "shutdown" (PC aus), "off" (aus ohne Speichern), "restart" (erzwungen) oder "sleep" (Standby)
        nach SHUTDOWN_S Sekunden."""
        ev = threading.Event()
        self._shutdown = (ev, kind)
        word = COUNTDOWN[kind][0]

        def run():
            for left in range(SHUTDOWN_S, 0, -1):
                self.osd(int(left * 100 / SHUTDOWN_S), f"{word} in {left} s - Druck: Stopp")
                if ev.wait(1.0):
                    return
            if not self._shutdown or self._shutdown[0] is not ev:
                return
            self._shutdown = None
            if kind in SHUTDOWN_ARGS:
                log.info("PC: %s", COUNTDOWN[kind][1])
                subprocess.Popen(["shutdown"] + SHUTDOWN_ARGS[kind], creationflags=0x08000000)  # CREATE_NO_WINDOW
            else:
                log.info("Drehknopf: Energie sparen")
                self.osd(None, "Energie sparen")
                time.sleep(1.0)  # Anzeige kurz stehen lassen
                ctypes.windll.powrprof.SetSuspendState(False, False, False)
        threading.Thread(target=run, daemon=True).start()

    def _run(self):
        while True:
            fn, args = self.jobs.get()
            try:
                fn(*args)
            except Exception:
                log.exception("Fehler beim Drehknopf")

    def _do(self, fn, *args):
        self.jobs.put((fn, args))

    # -- Drehen (pushed = gedrückt gedreht)
    def rotate(self, p, n, exe, pushed=False):
        action = p["rotp" if pushed else "rot"]
        step = max(1, int(p.get("step", 2)))
        reps = min(abs(n), MAX_REPEAT) * (1 if n > 0 else -1)
        if action == "volume":
            self._do(self._volume, n * step)
        elif action == "app_volume":
            self._do(self._app_volume, (p.get("app") or exe or "").lower(), n * step)
        elif action == "output":
            self._do(self._output, p, 1 if n > 0 else -1)
        elif action == "scroll":
            self._do(winkeys.wheel, -reps)  # rechts drehen = nach unten
            self._show("Scrollen ab" if n > 0 else "Scrollen auf")
        elif action == "hscroll":
            self._do(winkeys.wheel, reps, True)
            self._show("Scrollen rechts" if n > 0 else "Scrollen links")
        elif action == "zoom":
            self._do(winkeys.wheel, reps, False, True)
            self._show("Zoom +" if n > 0 else "Zoom -")
        elif action == "keys":
            prefix = "keysp_" if pushed else "keys_"
            seq = p[prefix + ("right" if n > 0 else "left")]
            if seq.strip():
                for _ in range(abs(reps)):
                    self._do(winkeys.send_sequence, seq)
                self._show(f"Tasten: {seq.strip()}")

    # -- Drücken (kind: "press" kurz, "long" lang, "double" zweimal schnell)
    def press(self, p, kind):
        action = p[kind]
        if action in ("shutdown", "sleep"):
            self._start_countdown(action)
            return
        if action == "mute":
            self._do(self._mute)
        elif action == "mic_mute":
            self._do(self._mic)
        elif action in ("play_pause", "next", "prev"):
            vk = {"play_pause": VK_PLAY_PAUSE, "next": VK_NEXT, "prev": VK_PREV}[action]
            self._do(winkeys.send_combo, [vk])
            self._show({"play_pause": "Play / Pause", "next": "Nächster Titel", "prev": "Voriger Titel"}[action])
        elif action == "screenshot":
            self._do(winkeys.send_combo, SCREENSHOT)
            self._show("Screenshot")
        elif action == "output":
            self._do(self._output, p, 1)
        elif action == "keys":
            seq = p["keys_" + kind]
            if seq.strip():
                self._do(winkeys.send_sequence, seq)
                self._show(f"Tasten: {seq.strip()}")

    # -- Aktionen mit Wert-Anzeige
    def _volume(self, delta):
        winaudio.change_volume(delta)
        v = winaudio.volume()
        if v:
            self.osd(None if v[1] else v[0], "Stumm" if v[1] else "Lautstaerke")

    def _app_volume(self, exe, delta):
        name = exe[:-4] if exe.endswith(".exe") else exe
        if not exe:
            self.osd(None, "Kein Programm vorne")
            return
        v = winaudio.change_app_volume(exe, delta)
        if v is None:
            self.osd(None, f"{name}: kein Ton")
        else:
            self.osd(v, name.capitalize())

    def _output(self, p, step):
        dev = winaudio.next_output(p.get("devices") or None, step)
        if dev:
            log.info("Drehknopf: Ausgabegerät -> %s", dev["name"])
            self.osd(None, _short(dev.get("desc") or dev["name"]))

    def _mute(self):
        winaudio.toggle_mute()
        v = winaudio.volume()
        if v:
            self.osd(None if v[1] else v[0], "Stumm" if v[1] else "Lautstaerke")

    def _mic(self):
        winaudio.toggle_mic()
        self.osd(None, "Mikrofon stumm" if winaudio.mic_muted() else "Mikrofon an")

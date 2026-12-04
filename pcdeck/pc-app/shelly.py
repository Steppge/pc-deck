"""Shelly-Geräte im Heimnetz, lokal per HTTP (ohne Cloud, ohne Passwort).

- Suchen: GET http://<ip>/shelly auf allen Adressen des eigenen /24-Netzes (antwortet ohne Anmeldung).
- Gen1 (gen fehlt):   /status (relays[0].ison, meters[0].power, emeters[]), schalten /relay/0?turn=toggle
- Gen2/Gen3 (gen>=2): /rpc/Shelly.GetStatus (switch:0 bzw. em:0), schalten /rpc/Switch.Toggle?id=0
Arten: "switch" (Steckdose/Relais, schaltbar) und "em" (Energiemesser, nur Anzeige).
Geräte mit Passwort (auth) gehen nicht – das meldet die Suche.
"""

import concurrent.futures
import json
import logging
import socket
import threading
import time
import urllib.request

log = logging.getLogger("pcdeck")

TIMEOUT = 1.5
FRESH = 2.0      # so lange gilt ein abgefragter Zustand
OFFLINE_HOLD = 8.0  # nicht erreichbar: so lange nicht neu fragen (die Live-Abfrage soll nicht hängen)
_cache = {}      # host -> (Zeit, Zustand oder None)
_lock = threading.Lock()


class ShellyError(Exception):
    pass


def _get(host, path, timeout=TIMEOUT):
    try:
        with urllib.request.urlopen(f"http://{host}{path}", timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8", "replace"))
    except (OSError, ValueError) as e:
        raise ShellyError(f"{host}: {e}") from None


def own_networks():
    """Eigene IPv4-Netze als "a.b.c" (das Netz mit der Standardroute zuerst)."""
    nets = []
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.255.255.255", 1))  # sendet nichts, ermittelt nur die eigene Adresse
        nets.append(s.getsockname()[0].rsplit(".", 1)[0])
        s.close()
    except OSError:
        pass
    try:
        for ip in socket.gethostbyname_ex(socket.gethostname())[2]:
            net = ip.rsplit(".", 1)[0]
            if not ip.startswith(("127.", "169.254.")) and net not in nets:
                nets.append(net)
    except OSError:
        pass
    return nets


def probe(host, timeout=TIMEOUT):
    """Gerät unter host als dict oder None (kein Shelly)."""
    try:
        info = _get(host, "/shelly", timeout)
    except ShellyError:
        return None
    if not isinstance(info, dict) or not (info.get("mac") or info.get("id")):
        return None
    gen = int(info.get("gen") or 1)
    model = info.get("model") or info.get("type") or ""
    dev = {"host": host, "gen": gen, "model": model, "mac": (info.get("mac") or "").upper(),
           "id": info.get("id") or (info.get("mac") or "").lower(), "name": info.get("name") or "",
           "auth": bool(info.get("auth_en") or info.get("auth")), "kind": None}
    if not dev["auth"]:
        try:
            dev["kind"] = read(host, gen)["kind"]
        except ShellyError:
            pass
        if gen >= 2 and not dev["name"]:
            try:
                dev["name"] = (_get(host, "/rpc/Sys.GetConfig").get("device") or {}).get("name") or ""
            except (ShellyError, AttributeError):
                pass
    return dev


def discover():
    """Alle Shellys in den eigenen Netzen (dauert ein paar Sekunden)."""
    hosts = [f"{net}.{i}" for net in own_networks() for i in range(1, 255)]
    with concurrent.futures.ThreadPoolExecutor(64) as ex:
        found = [d for d in ex.map(probe, hosts) if d]
    log.info("Shelly-Suche: %d Gerät(e)", len(found))
    return found


def read(host, gen):
    """Zustand {"kind", "on", "power"} – on = None beim Energiemesser; wirft ShellyError."""
    if gen >= 2:
        st = _get(host, "/rpc/Shelly.GetStatus")
        sw = st.get("switch:0")
        if sw is not None:
            return {"kind": "switch", "on": bool(sw.get("output")), "power": sw.get("apower")}
        em = st.get("em:0")
        if em is not None:
            return {"kind": "em", "on": None, "power": em.get("total_act_power")}
        em1 = [v for k, v in st.items() if k.startswith("em1:")]
        if em1:
            return {"kind": "em", "on": None, "power": sum(v.get("act_power") or 0 for v in em1)}
        raise ShellyError(f"{host}: weder Schalter noch Energiemesser")
    st = _get(host, "/status")
    if st.get("relays"):
        meters = st.get("meters") or [{}]
        return {"kind": "switch", "on": bool(st["relays"][0].get("ison")), "power": meters[0].get("power")}
    if st.get("emeters"):
        return {"kind": "em", "on": None, "power": sum(m.get("power") or 0 for m in st["emeters"])}
    raise ShellyError(f"{host}: weder Relais noch Energiemesser")


def status(host, gen, max_age=FRESH):
    """Zustand mit Zwischenspeicher; None = nicht erreichbar."""
    now = time.monotonic()
    with _lock:
        t, st = _cache.get(host, (0.0, None))
    if now - t < (max_age if st is not None else OFFLINE_HOLD):
        return st
    try:
        st = read(host, gen)
    except ShellyError as e:
        log.debug("Shelly: %s", e)
        st = None
    with _lock:
        _cache[host] = (time.monotonic(), st)
    return st


def toggle(host, gen):
    """Umschalten; gibt den neuen Zustand zurück (on) – wirft ShellyError."""
    if gen >= 2:
        r = _get(host, "/rpc/Switch.Toggle?id=0")
        on = not bool(r.get("was_on")) if isinstance(r, dict) and "was_on" in r else None
    else:
        r = _get(host, "/relay/0?turn=toggle")
        on = bool(r.get("ison")) if isinstance(r, dict) else None
    with _lock:
        _cache.pop(host, None)  # nächste Abfrage frisch
    return on


def set_on(host, gen, on):
    if gen >= 2:
        _get(host, f"/rpc/Switch.Set?id=0&on={'true' if on else 'false'}")
    else:
        _get(host, f"/relay/0?turn={'on' if on else 'off'}")
    with _lock:
        _cache.pop(host, None)

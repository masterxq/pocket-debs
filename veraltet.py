#!/usr/bin/env python3
# Veraltete Abhaengigkeiten der veroeffentlichten Pakete (bau.sh veraltet): prueft die Binaerpakete der Registry, die
# aus unseren Rezepten stammen, gegen den aktuellen Paketstand der Debian-Suite und der Registry selbst.
#   - nicht erfuellbar: eine Gruppe aus Depends/Pre-Depends kann kein Paket erfuellen (Name, Fassung oder Provides),
#     z. B. weil Debian eine alte Bibliothek entfernt hat oder eine Fassung genau festgelegt ist.
#   - Uebergang: Debian hat dieselbe Grundfassung neu gebaut (binNMU, <fassung>+b<n>) und sein Paket haengt an einer
#     umbenannten Bibliothek (libx265-216 -> libx265-217), unseres noch an der alten. Die alte bleibt meist noch eine
#     Weile in der Suite, faellt dann aber weg; ein Neubau gegen die Suite bringt die neue.
# Beides behebt ein Neubau des Rezepts (neue REVISION, ./bau.sh neubau). Pakete anderer Herkunft in der Registry
# werden nur gemeldet (FREMD), ebenso ein Uebergang einer Bibliothek, die eines unserer Rezepte baut (WARTET): ein
# Neubau braechte Debians Bibliothek ohne unsere Patches, erst muss jenes Rezept nachgezogen werden.
#   veraltet.py <ordner> <quelle...>   <ordner>: debian-<arch>, debian-all, registry-<arch>, registry-all (Packages)
#                                     und optional ergebnis/ (.deb eines Baus, ersetzen die gleichnamigen der
#                                     Registry; dann werden nur sie geprueft); <quelle...> die gewaehlten Rezepte.
#                                     Umgebung: ARCH (Standard arm64), EIGEN (alle Rezepte dieses Repos, Leerzeichen
#                                     getrennt; Standard die gewaehlten).
# Ausgabe je Befund eine Zeile "<quelle> <paket>: <grund>" (fremde: "FREMD <quelle> <paket>: <grund>", wartende:
# "WARTET <quelle> <paket>: <grund>").
# Rueckgabe 0 nichts gefunden, 3 Befund bei unseren Quellen.
import glob
import os
import re
import subprocess
import sys


def absaetze(datei):
    if os.path.exists(datei):
        with open(datei, encoding="utf-8", errors="replace") as f:
            yield from absaetze_text(f.read())


def absaetze_text(text):
    for absatz in text.split("\n\n"):
        felder, k = {}, None
        for z in absatz.splitlines():
            if z[:1] in (" ", "\t"):
                if k:
                    felder[k] += "\n" + z
                continue
            if ":" in z:
                k, v = z.split(":", 1)
                felder[k] = v.strip()
        if "Package" in felder:
            yield felder


# Debian-Fassungen vergleichen (Policy 5.6.12)
def _ordnung(c):
    if c == "~":
        return -1
    if c.isdigit():
        return 0
    if c.isalpha():
        return ord(c)
    return ord(c) + 256


def _teil(a, b):
    while a or b:
        na = re.match(r"^[^0-9]*", a).group(0)
        nb = re.match(r"^[^0-9]*", b).group(0)
        for i in range(max(len(na), len(nb))):
            x = _ordnung(na[i]) if i < len(na) else 0
            y = _ordnung(nb[i]) if i < len(nb) else 0
            if x != y:
                return -1 if x < y else 1
        a, b = a[len(na):], b[len(nb):]
        da = re.match(r"^[0-9]*", a).group(0)
        db = re.match(r"^[0-9]*", b).group(0)
        if int(da or 0) != int(db or 0):
            return -1 if int(da or 0) < int(db or 0) else 1
        a, b = a[len(da):], b[len(db):]
    return 0


def vergleiche(a, b):
    def zerlege(v):
        e, _, r = v.rpartition(":") if ":" in v else ("0", "", v)
        u, _, d = r.rpartition("-") if "-" in r else (r, "", "0")
        return int(e or 0), u, d
    ea, ua, da = zerlege(a)
    eb, ub, db = zerlege(b)
    if ea != eb:
        return -1 if ea < eb else 1
    return _teil(ua, ub) or _teil(da, db)


def passt(v, op, soll):
    c = vergleiche(v, soll)
    return {"=": c == 0, ">=": c >= 0, "<=": c <= 0, ">>": c > 0, "<<": c < 0, ">": c >= 0, "<": c <= 0}[op]


ALT = re.compile(r"^\s*([a-z0-9][a-z0-9+.-]*)(?::[a-z0-9-]+)?\s*(?:\(\s*(<<|<=|=|>=|>>|<|>)\s*([^)\s]+)\s*\))?\s*$")


def gruppen(feld):
    for g in feld.replace("\n", " ").split(","):
        if g.strip():
            yield g.strip(), [ALT.match(a) for a in g.split("|")]


def namen(f):
    return {m.group(1) for k in ("Depends", "Pre-Depends") for _, alts in gruppen(f.get(k, "")) for m in alts if m}


def stamm(n):
    # Bibliotheksname ohne SONAME-Teil: libx265-216 -> libx265-, libdvdread8t64 -> libdvdread
    return re.sub(r"[0-9.]+(t64)?$", "", n)


def quelle(f):
    s = f.get("Source", f["Package"]).split()
    q = s[0]
    v = s[1].strip("()") if len(s) > 1 else f["Version"]
    return q, v


def main():
    ordner, quellen = sys.argv[1], set(sys.argv[2:])
    eigene = set(os.environ.get("EIGEN", "").split()) | quellen
    arch = os.environ.get("ARCH", "arm64")
    welt = {}   # Name -> Liste der Pakete (Debian und Registry)
    bereitgestellt = {}   # Name -> Liste (Fassung oder None) aus Provides
    debian = {}
    reg = {}
    for teil in (arch, "all"):
        for f in absaetze(f"{ordner}/debian-{teil}"):
            debian[f["Package"]] = f
        for f in absaetze(f"{ordner}/registry-{teil}"):
            reg[f["Package"]] = f
    ergebnis = sorted(glob.glob(f"{ordner}/ergebnis/*.deb"))
    pruefen = None
    if ergebnis:
        pruefen = set()
        for d in ergebnis:
            ctl = subprocess.run(["dpkg-deb", "-f", d], capture_output=True, text=True, check=True).stdout
            f = next(absaetze_text(ctl))
            reg[f["Package"]] = f
            pruefen.add(f["Package"])
    for quelle_pakete in (debian, reg):
        for f in quelle_pakete.values():
            welt.setdefault(f["Package"], []).append(f)
    for f in list(debian.values()) + list(reg.values()):
        for _, alts in gruppen(f.get("Provides", "")):
            for m in alts:
                if m:
                    bereitgestellt.setdefault(m.group(1), []).append(m.group(3) if m.group(2) == "=" else None)

    def erfuellt(m):
        n, op, soll = m.group(1), m.group(2), m.group(3)
        for f in welt.get(n, []):
            if not op or passt(f["Version"], op, soll):
                return True
        for v in bereitgestellt.get(n, []):
            if not op or (v is not None and passt(v, op, soll)):
                return True
        return False

    eigen = 0
    for p, f in sorted(reg.items()):
        if pruefen is not None and p not in pruefen:
            continue
        if f.get("Architecture") not in (arch, "all"):
            continue
        q, _ = quelle(f)
        befunde = []
        for k in ("Pre-Depends", "Depends"):
            for g, alts in gruppen(f.get(k, "")):
                if not any(m and erfuellt(m) for m in alts):
                    befunde.append(f"nicht erfuellbar: {g}")
        # Uebergang: Debians Neubau derselben Grundfassung haengt an einer umbenannten Bibliothek
        d = debian.get(p)
        if d and "+" in f["Version"]:
            unsere_basis = re.sub(r"\+[a-z]+[0-9]+$", "", f["Version"])
            dq, dv = quelle(d)
            if dq == q and dv == unsere_basis and d["Version"] != dv:
                nu, nd = namen(f), namen(d)
                for alt in sorted(nu - nd):
                    for neu in sorted(nd - nu):
                        if stamm(alt) == stamm(neu) and stamm(alt) != alt:
                            # kommt die alte Bibliothek aus einem unserer Rezepte, braechte ein Neubau Debians
                            # Bibliothek ohne unsere Patches herein: erst jenes Rezept nachziehen
                            lq = quelle(reg[alt])[0] if alt in reg else None
                            if lq in eigene and lq != q:
                                print(f"WARTET {q} {p}: Uebergang in Debian {d['Version']}: {alt} -> {neu},"
                                      f" erst ./bau.sh nachziehen {lq}")
                            else:
                                befunde.append(f"Uebergang in Debian {d['Version']}: {alt} -> {neu}")
        for b in befunde:
            if q in quellen:
                eigen += 1
                print(f"{q} {p}: {b}")
            elif q not in eigene:
                print(f"FREMD {q} {p}: {b}")
    return 3 if eigen else 0


if __name__ == "__main__":
    sys.exit(main())

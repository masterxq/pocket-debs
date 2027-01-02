#!/bin/sh
# Veroeffentlicht die gebauten Pakete in der APT-Registry (Forgejo, codeberg.org/tuxling) und haelt sie sauber.
#
#   ./registry.sh hochladen <ordner>            alle *.deb unter <ordner> hochladen (ohne die Pakete aus REG_OHNE)
#   ./registry.sh pruefen <ordner>              Index der Registry gegen die Dateien unter <ordner> pruefen (sha256)
#   ./registry.sh aufraeumen <ordner> [--probe] aeltere Fassungen unserer Quellpakete aus der Registry loeschen
#   ./registry.sh auffrischen <ordner> <arch>   Index einer Architektur neu erzeugen lassen (siehe unten)
#   ./registry.sh entfernen <ordner> <quelle>   alle Pakete eines Quellpakets loeschen, das es hier nicht mehr gibt
#
# <ordner> ist der Ergebnisordner eines Laufs (CI: alle Artefakte <quelle>_<fassung>), er muss ALLE Pakete des
# Laufs enthalten. Umgebung: CODEBERG_TOKEN (hochladen, aufraeumen), REGISTRY, REG_SUITE, REG_KOMPONENTE, REG_OHNE.
#
# Suite: jede Anfrage (Index, Hochladen, Loeschen) nennt REG_SUITE. Forgejo fuehrt eine Datei unter Suite und
# Komponente (dieselbe Fassung eines Pakets kann in mehreren Suiten liegen), loescht und indiziert nur in der
# genannten; ein Lauf sieht und loescht also nie Pakete einer anderen Suite.
#
# REG_OHNE: Muster von Paketnamen, die nicht in die Registry kommen (Debug-Symbole, Test- und Beispielprogramme:
# gross und am Telefon nicht gebraucht). Liegt so ein Paket einer unserer Quellen noch dort, loescht aufraeumen es.
#
# Signatur: Den Index (InRelease) signiert die Registry mit ihrem eigenen Schluessel, apt prueft ihn und ueber die
# sha256 im Index jede Datei. Die Pakete selbst werden nicht signiert (wie bei Debian). "pruefen" stellt sicher,
# dass der signierte Index genau die Dateien dieses Laufs beschreibt.
#
# aufraeumen: wie im Debian-Archiv bleibt je Paket nur die aktuelle Fassung. Geloescht wird ein Eintrag der
# Registry, wenn er zu einem Quellpaket dieses Laufs gehoert (Feld Source) und aelter ist als die Fassung dieses
# Laufs: eine aeltere Fassung desselben Pakets, oder ein Paket, das die Quelle nicht mehr baut (z. B. nach einem
# Wechsel des Bibliotheksnamens). Neuere Fassungen und Pakete anderer Quellen (andere Repos, die in dieselbe
# Registry liefern) bleiben unberuehrt. Ein Quellpaket, das es hier gar nicht mehr gibt, raeumt niemand auf.
#
# auffrischen: Forgejo erzeugt den Index nur beim Hochladen neu. Nach dem Loeschen der letzten Datei einer Fassung
# fuehrt der Index sie weiter auf, obwohl die Datei fehlt (beobachtet am 23.11.2026 auf codeberg.org). Deshalb
# loescht aufraeumen danach je betroffener Architektur das kleinste Paket dieses Laufs und laedt es sofort wieder
# hoch; das Hochladen erzeugt den Index dieser Architektur neu. Schlaegt das Hochladen fehl, fehlt dieses eine
# Paket bis zum naechsten Lauf, der es wieder hochlaedt.
# Hat der Lauf kein Paket der Architektur (z. B. das letzte arch:all-Paket wurde entfernt), hilft ein Hilfspaket
# tuxling-index in zwei Architekturen: Forgejo erzeugt den Index auch dann neu, wenn eine Datei geloescht wird und
# die Fassung noch eine zweite Datei hat. Das Hilfspaket wird danach ganz geloescht.
#
# Stimmigkeit: bricht die Verbindung beim Hochladen ab, kann Forgejo Packages schon erneuert haben, Release und InRelease
# aber nicht. apt lehnt den Index dann auf allen Geraeten ab (beobachtet am 01.01.2027), und ein neuer Lauf aendert
# nichts daran, weil das Paket schon da ist (409). Deshalb vergleichen hochladen, aufraeumen, entfernen und auffrischen am
# Ende die Pruefsummen und lassen den Index sonst einmal neu erzeugen (auffrischen); hilft das nicht, endet der Lauf mit
# Fehler. REG_WARTEN: Sekunden zwischen den Versuchen (ein anderer Lauf kann gerade hochladen).
set -eu

REGISTRY=${REGISTRY:-https://codeberg.org/api/packages/tuxling/debian}
REG_SUITE=${REG_SUITE:-testing}
REG_KOMPONENTE=${REG_KOMPONENTE:-main}
REG_OHNE=${REG_OHNE:-*-dbgsym *-tests *-examples}
REG_WARTEN=${REG_WARTEN:-10}

ende() { echo "registry.sh: $*" >&2; exit 1; }
zeile() { [ -z "${GITHUB_STEP_SUMMARY:-}" ] || echo "$*" >> "$GITHUB_STEP_SUMMARY"; }
meldung() { if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::$1::$2"; else echo "$1: $2" >&2; fi; }

# $1 = Paketname: wahr, wenn er auf ein Muster aus REG_OHNE passt
ausgenommen() {
	set -f; for m in $REG_OHNE; do set +f; case $1 in $m) return 0 ;; esac; done; set +f
	return 1
}
debs() {
	find "$1" -name '*.deb' | sort | while read -r d; do
		n=${d##*/}; ausgenommen "${n%%_*}" || echo "$d"
	done
}

# Dateien des Laufs: <paket> <fassung> <architektur> <quelle> <sha256> <datei>
stand() {
	debs "$1" | while read -r d; do
		dpkg-deb -W --showformat='${Package}\t${Version}\t${Architecture}\t${Source}\n' "$d" \
			| awk -F'\t' -v s="$(sha256sum "$d" | cut -d' ' -f1)" -v d="$d" \
				'{q = $4; sub(/ .*/, "", q); if (q == "") q = $1; print $1, $2, $3, q, s, d}'
	done
}

# Index der Registry: <paket> <fassung> <architektur> <quelle> <sha256>; leer, solange es die Suite nicht gibt
index() {
	code=$(curl -sS -m 60 -o "$T/release" -w '%{http_code}' "$REGISTRY/dists/$REG_SUITE/Release") || code=000
	case $code in
	200) ;;
	404) echo "Suite $REG_SUITE gibt es in der Registry noch nicht" >&2; return 0 ;;
	*) ende "Release der Registry nicht lesbar (HTTP $code)" ;;
	esac
	for a in $(sed -n 's/^Architectures: //p' "$T/release"); do
		curl -fsS -m 120 "$REGISTRY/dists/$REG_SUITE/$REG_KOMPONENTE/binary-$a/Packages" || ende "Packages ($a) nicht lesbar"
		echo
	done | awk '
		function aus() { if (p != "") print p, v, a, (q == "" ? p : q), h; p = v = a = q = h = "" }
		/^$/ { aus(); next }
		/^Package: / { p = $2 } /^Version: / { v = $2 } /^Architecture: / { a = $2 }
		/^Source: / { q = $2 } /^SHA256: / { h = $2 }
		END { aus() }'
}

# Index der Architektur $2 neu erzeugen lassen: kleinstes Paket des Laufs ($1 = Standdatei) loeschen und hochladen
auffrischen() {
	set -- "$1" "$2" $(awk -v a="$2" '$3 == a {print $1, $2, $6}' "$1" | while read -r p v d; do
		echo "$(stat -c %s "$d") $p $v $d"; done | sort -n | head -1)
	[ $# = 6 ] || { echo "auffrischen $2: kein Paket dieser Architektur im Lauf, Index bleibt"; return 0; }
	code=$(curl -sS -m 120 -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: token $CODEBERG_TOKEN" \
		"$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/$4/$5/$2") || code=000
	case $code in 204|404) ;; *) meldung error "auffrischen $2: loeschen von $4 HTTP $code"; return 1 ;; esac
	code=$(curl -sS -m 600 --retry 3 --retry-all-errors -o /dev/null -w '%{http_code}' -H "Authorization: token $CODEBERG_TOKEN" \
		--upload-file "$6" "$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/upload") || code=000
	# 409: ein abgebrochener Versuch kam doch an
	case $code in 201|409) ;; *) meldung error "auffrischen $2: hochladen von $4 HTTP $code"; return 1 ;; esac
	echo "Index $2 aufgefrischt (ueber $4 $5)"
}

# Index der Architektur $1 neu erzeugen lassen, wenn der Lauf kein Paket dieser Architektur hat; $2 = zweite
# Architektur, deren Index danach mit auffrischen erneuert werden muss
auffrischen_leer() {
	v=0.$(date +%s)
	for x in "$2" "$1"; do
		rm -rf "$T/h"; mkdir -p "$T/h/DEBIAN"
		printf 'Package: tuxling-index\nVersion: %s\nArchitecture: %s\nMaintainer: tuxling <noreply@codeberg.org>\nDescription: temporary package, rebuilds the index of the registry\n' "$v" "$x" > "$T/h/DEBIAN/control"
		dpkg-deb --root-owner-group -b "$T/h" "$T/tuxling-index_${v}_$x.deb" > /dev/null
		code=$(curl -sS -m 120 -o /dev/null -w '%{http_code}' -H "Authorization: token $CODEBERG_TOKEN" \
			--upload-file "$T/tuxling-index_${v}_$x.deb" "$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/upload") || code=000
		[ "$code" = 201 ] || { meldung error "auffrischen $1: Hilfspaket ($x) hochladen HTTP $code"; return 1; }
	done
	for x in "$1" "$2"; do
		code=$(curl -sS -m 120 -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: token $CODEBERG_TOKEN" \
			"$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/tuxling-index/$v/$x") || code=000
		[ "$code" = 204 ] || { meldung error "auffrischen $1: Hilfspaket ($x) loeschen HTTP $code"; return 1; }
	done
	echo "Index $1 aufgefrischt (ueber Hilfspaket, Index $2 folgt)"
}

# Indizes aller Architekturen aus Datei $2 erneuern; $1 = Standdatei des Laufs
index_erneuern() {
	: > "$2.dazu"
	for a in $(sort -u "$2"); do
		awk -v a="$a" '$3 == a {f = 1} END {exit !f}' "$1" && continue
		z=arm64; [ "$a" != arm64 ] || z=all
		auffrischen_leer "$a" "$z" || return 1
		echo "$z" >> "$2.dazu"
	done
	for a in $(cat "$2" "$2.dazu" | sort -u); do
		if awk -v a="$a" '$3 == a {f = 1} END {exit !f}' "$1"; then auffrischen "$1" "$a" || return 1
		elif grep -qx "$a" "$2.dazu"; then meldung warning "Index $a fuehrt noch das Hilfspaket tuxling-index (kein Paket dieser Architektur im Lauf)"; fi
	done
}

# Passt jede Paketliste zu den Pruefsummen in Release und InRelease? 0 = ja, 1 = nein, 2 = nicht lesbar
stimmig() {
	for f in InRelease Release; do
		curl -fsS -m 60 -o "$T/$f" "$REGISTRY/dists/$REG_SUITE/$f" || return 2
	done
	for a in $(sed -n 's/^Architectures: //p' "$T/Release"); do
		for x in '' .gz .xz; do
			l=$REG_KOMPONENTE/binary-$a/Packages$x
			grep -q " $l\$" "$T/Release" || continue
			curl -fsS -m 120 -o "$T/liste" "$REGISTRY/dists/$REG_SUITE/$l" || return 2
			h=$(sha256sum < "$T/liste" | cut -d' ' -f1)
			for f in InRelease Release; do
				grep -q "^ $h [0-9]* $l\$" "$T/$f" || { echo "$l passt nicht zu $f"; return 1; }
			done
		done
	done
}

# Stimmigkeit sicherstellen, notfalls den Index neu erzeugen lassen; $1 = Standdatei des Laufs
index_sichern() {
	for runde in pruefen nachpruefen; do
		for versuch in 1 2 3; do
			[ $versuch = 1 ] || sleep "$REG_WARTEN"
			rc=0; stimmig || rc=$?
			[ $rc != 0 ] || { echo "Index der Registry ist stimmig"; return 0; }
		done
		[ $rc = 1 ] || { meldung error "Index der Registry nicht lesbar, Stimmigkeit ungeprueft"; return 1; }
		[ $runde = pruefen ] || break
		meldung warning "Index der Registry ist nicht stimmig, apt lehnt ihn ab: er wird neu erzeugt"
		# Jedes Hochladen erneuert Release fuer alle Architekturen
		auffrischen "$1" "$(awk 'NR == 1 {print $3}' "$1")" || return 1
	done
	meldung error "Index der Registry ist auch nach dem Auffrischen nicht stimmig, apt lehnt ihn ab"
	return 1
}

[ $# -ge 2 ] || ende "Aufruf: registry.sh hochladen|pruefen|aufraeumen|auffrischen|entfernen <ordner> [--probe|<arch>|<quelle>]"
B=$1 O=$2 PROBE=${3:-}
[ -d "$O" ] || ende "$O ist kein Ordner"
[ -n "$(debs "$O")" ] || ende "keine Pakete unter $O"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT

case $B in
hochladen)
	[ -n "${CODEBERG_TOKEN:-}" ] || ende "CODEBERG_TOKEN ist nicht gesetzt"
	zeile '| package | upload |'; zeile '|---|---|'
	fehler=0
	for d in $(debs "$O"); do
		code=$(curl -sS -m 600 --retry 3 --retry-all-errors -o /dev/null -w '%{http_code}' -H "Authorization: token $CODEBERG_TOKEN" \
			--upload-file "$d" "$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/upload") || code=000
		case $code in
		201) erg=published ;;
		409) erg='already there' ;;
		*) erg="failed (HTTP $code)"; fehler=1; meldung error "$(basename "$d"): upload HTTP $code" ;;
		esac
		echo "$(basename "$d"): $erg"; zeile "| $(basename "$d") | $erg |"
	done
	stand "$O" > "$T/lauf"
	index_sichern "$T/lauf" || fehler=1
	exit $fehler
	;;
pruefen)
	stand "$O" > "$T/lauf"; index > "$T/index"
	fehler=0
	while read -r p v a q s d; do
		h=$(awk -v p="$p" -v v="$v" -v a="$a" '$1 == p && $2 == v && $3 == a {print $5}' "$T/index")
		if [ -z "$h" ]; then
			fehler=1; meldung error "$p $v $a fehlt im Index der Registry"
		elif [ "$h" != "$s" ]; then
			# gleiche Fassung, anderer Inhalt: die Registry behaelt den ersten Upload (z. B. Neubau nach Cache-Verlust)
			meldung warning "$p $v $a: die Registry hat einen anderen Bau dieser Fassung (sha256 $h, dieser Lauf $s)"
		fi
	done < "$T/lauf"
	[ $fehler = 0 ] && echo "Index der Registry passt zu $(wc -l < "$T/lauf") Paketen"
	exit $fehler
	;;
aufraeumen)
	[ "$PROBE" = --probe ] || [ -n "${CODEBERG_TOKEN:-}" ] || ende "CODEBERG_TOKEN ist nicht gesetzt"
	stand "$O" > "$T/lauf"; index > "$T/index"
	# hoechste Fassung je Quelle in diesem Lauf (fuer Pakete, die die Quelle nicht mehr baut)
	cut -d' ' -f4 "$T/lauf" | sort -u | while read -r q; do
		m=
		for v in $(awk -v q="$q" '$4 == q {print $2}' "$T/lauf"); do
			if [ -z "$m" ] || dpkg --compare-versions "$v" gt "$m"; then m=$v; fi
		done
		echo "$q $m"
	done > "$T/quellen"
	zeile ''; zeile '| removed from the registry | version |'; zeile '|---|---|'
	fehler=0 n=0; : > "$T/archs"
	while read -r p v a q h; do
		grenze=$(awk -v p="$p" -v a="$a" '$1 == p && $3 == a {print $2}' "$T/lauf")
		[ -n "$grenze" ] || grenze=$(awk -v q="$q" '$1 == q {print $2}' "$T/quellen")
		[ -n "$grenze" ] || continue   # Quelle gehoert nicht zu diesem Lauf
		ausgenommen "$p" || dpkg --compare-versions "$v" lt "$grenze" || continue
		n=$((n + 1))
		if [ "$PROBE" = --probe ]; then echo "wuerde loeschen: $p $v $a (aktuell $grenze)"; continue; fi
		code=$(curl -sS -m 120 -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: token $CODEBERG_TOKEN" \
			"$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/$p/$v/$a") || code=000
		# 404: Datei ist schon weg, nur der Index fuehrt sie noch (siehe auffrischen)
		case $code in
		204) echo "geloescht: $p $v $a"; zeile "| $p ($a) | $v |"; echo "$a" >> "$T/archs" ;;
		404) echo "nur noch im Index: $p $v $a"; echo "$a" >> "$T/archs" ;;
		*) fehler=1; meldung error "$p $v $a: loeschen HTTP $code" ;;
		esac
	done < "$T/index"
	[ $n != 0 ] || { echo "nichts aufzuraeumen"; zeile '| (nothing) | |'; }
	index_erneuern "$T/lauf" "$T/archs" || fehler=1
	if [ -s "$T/archs" ] && [ $fehler = 0 ]; then
		index > "$T/index2"
		while read -r p v a q s d; do
			awk -v p="$p" -v v="$v" -v a="$a" '$1 == p && $2 == v && $3 == a {f = 1} END {exit !f}' "$T/index2" \
				|| { fehler=1; meldung error "$p $v $a fehlt nach dem Aufraeumen im Index"; }
		done < "$T/lauf"
	fi
	[ "$PROBE" = --probe ] || index_sichern "$T/lauf" || fehler=1
	exit $fehler
	;;
entfernen)
	[ -n "${CODEBERG_TOKEN:-}" ] || ende "CODEBERG_TOKEN ist nicht gesetzt"
	[ -n "$PROBE" ] || ende "Aufruf: registry.sh entfernen <ordner> <quelle>"
	stand "$O" > "$T/lauf"; index > "$T/index"
	! awk -v q="$PROBE" '$4 == q {f = 1} END {exit !f}' "$T/lauf" || ende "$PROBE gehoert zu den Paketen unter $O: erst das Rezept entfernen"
	fehler=0 n=0; : > "$T/archs"
	while read -r p v a q h; do
		[ "$q" = "$PROBE" ] || continue
		n=$((n + 1))
		code=$(curl -sS -m 120 -o /dev/null -w '%{http_code}' -X DELETE -H "Authorization: token $CODEBERG_TOKEN" \
			"$REGISTRY/pool/$REG_SUITE/$REG_KOMPONENTE/$p/$v/$a") || code=000
		case $code in
		204|404) echo "geloescht: $p $v $a"; echo "$a" >> "$T/archs" ;;
		*) fehler=1; meldung error "$p $v $a: loeschen HTTP $code" ;;
		esac
	done < "$T/index"
	[ $n != 0 ] || ende "kein Paket der Quelle $PROBE im Index"
	index_erneuern "$T/lauf" "$T/archs" || fehler=1
	[ $fehler != 0 ] || { index > "$T/index2"; ! awk -v q="$PROBE" '$4 == q {f = 1} END {exit !f}' "$T/index2" || { fehler=1; meldung error "$PROBE steht noch im Index"; }; }
	index_sichern "$T/lauf" || fehler=1
	exit $fehler
	;;
auffrischen)
	[ -n "${CODEBERG_TOKEN:-}" ] || ende "CODEBERG_TOKEN ist nicht gesetzt"
	[ -n "$PROBE" ] || ende "Aufruf: registry.sh auffrischen <ordner> <arch>"
	stand "$O" > "$T/lauf"
	auffrischen "$T/lauf" "$PROBE"
	index_sichern "$T/lauf"
	;;
*) ende "unbekannter Befehl $B" ;;
esac

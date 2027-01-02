#!/bin/bash
# pocket-debs: eigene Fassungen von Debian-Paketen fuer Telefone mit Mainline-Linux. Debian-Quellpaket holen und
# pruefen, unsere Patches und Dateien anwenden, arm64-Pakete bauen, ins APT-Repository legen. Ein Einstieg, nicht
# interaktiv. Laeuft auf amd64 (Bau unter qemu-user-binfmt) und nativ auf arm64.
# Zwei Arten von Rezepten: Debian (DEBIAN= in paket.conf: Quellpaket der Suite plus Patches, Fassung
# <debian>+pd<n>) und Git (GIT= und COMMIT= dazu: Quelltext eines Upstream-Commits mit der Paketierung des
# Debian-Quellpakets, Fassung [<epoche>:]<git_fassung>.git<datum>.<commit>-0pd<n>; siehe bau-innen-git.sh). Ein
# Git-Rezept ohne DEBIAN bringt seine Paketierung selbst mit (<quelle>/debian/), fuer Software, die Debian nicht hat.
# A git recipe with NATIVE_TO_QUILT=1 builds a native Debian package from the repository that holds its packaging:
# debian/ comes from the commit itself, in source format 3.0 (quilt) so that our patches apply; DEBIAN, if set,
# only names the Debian package to compare with.
# Ein Release-Rezept (RELEASE_FASSUNG= und RELEASE_DATEIEN=: Dateien eines Upstream-Releases mit URL und sha256, eine
# je Zeile) packt fertige Dateien eines Releases mit eigener Paketierung, Fassung <release_fassung>-0pd<n>.
# Ein Debian-Rezept kann zusaetzlich Pfade eines Upstream-Commits uebernehmen (UPSTREAM_GIT, UPSTREAM_ZWEIG,
# UPSTREAM_COMMIT, UPSTREAM_DATUM, UPSTREAM_PFADE: Git-Pathspecs, eine je Zeile): ihre Dateien gehen wie die aus
# <quelle>/dateien/ in den Patch 0000-pocket-debs-files.patch (ersetzen die gleichnamigen, kommen dazu).
# ENTFAELLT_AB=<fassung>: ab dieser Debian-Fassung meldet pruefen das Rezept als entbehrlich.
# Rezepte koennen in einem anderen Repository liegen (PAKETE_REZEPTE=<ordner> mit pakete.conf und <quelle>/paket.conf);
# Dockerfile und bau-innen*.sh kommen immer von hier.
#
#   ./bau.sh bau <quelle...>|alle|image [--neu]   bauen und ins Repo legen; uebersprungen, wenn eine Fassung mit
#                                                  gleichem Eingabeschluessel schon im Repo liegt (--neu erzwingt)
#   ./bau.sh holen <quelle...>|alle|image [--trotzdem]
#                                                  fertige Pakete aus der CI (GitHub Actions, Artefakt je Paket, gh)
#                                                  pruefen und ins Repo legen, statt sie zu bauen
#   ./bau.sh build-deps <quelle>                  the recipes <quelle> builds on (BAUT_AUF, also indirect ones) in
#                                                  their current state into the repo: from the CI (holen), built only
#                                                  when there is no artifact of that state
#   ./bau.sh ccache <quelle>                      Compiler-Cache aus dem neuesten Artefakt ccache-<quelle> eines
#                                                  CI-Laufs dieses Repositorys nach $PAKETE_OUT/ccache/<quelle>/ (gh)
#   ./bau.sh einlegen <ordner...>                 Ergebnisordner (PAKETE_ERGEBNIS oder ein CI-Artefakt) ins Repo
#   ./bau.sh pruefen                              Debian-Fassung der Suite mit unserer Basis vergleichen (rc 3: neuer,
#                                                  oder ENTFAELLT_AB erreicht); Git-Rezepte und Rezepte mit
#                                                  UPSTREAM_GIT: dazu der Stand des Upstream-Zweigs (nur Meldung)
#   ./bau.sh anheben <quelle...>|alle [<commit>]  Git-Rezepte: COMMIT auf den Kopf von GIT_ZWEIG (oder <commit>)
#                                                  heben, GIT_DATUM, GIT_FASSUNG und REVISION=1 setzen; Rezepte mit
#                                                  UPSTREAM_GIT: UPSTREAM_COMMIT und UPSTREAM_DATUM, REVISION + 1;
#                                                  Rezepte, die darauf bauen (BAUT_AUF), bekommen eine neue REVISION
#   ./bau.sh refresh <quelle>                     after anheben, for recipes with UPSTREAM_GIT: rewrite the patches that
#                                                  apply only with fuzz (no build); rc 3: a patch conflicts or is
#                                                  already contained, nothing is changed
#   ./bau.sh nachziehen <quelle> [<fassung>] [--suite <suite>] [--uebernehmen]
#                                                  neue Debian-Fassung holen, Patches darauf anwenden (ohne Bau);
#                                                  --uebernehmen schreibt paket.conf und aufgefrischte Patches
#   ./bau.sh veraltet [--ergebnis <ordner>] [<quelle...>]
#                                                  veroeffentlichte Pakete (oder die .deb unter <ordner>) gegen den
#                                                  aktuellen Stand der Suite pruefen: nicht erfuellbare Abhaengigkeit,
#                                                  Uebergang einer Bibliothek in Debians Neubau (rc 3: Neubau noetig)
#   ./bau.sh neubau <quelle...>                   REVISION + 1 (Neubau gegen die Suite), ebenso fuer Rezepte, die
#                                                  darauf bauen (BAUT_AUF)
#   ./bau.sh anlegen <quelle> [<fassung>]          neues Rezept, Fassung und .dsc-Pruefsumme aus Debian
#   ./bau.sh liste                                Pakete, Fassungen, Stand im Repo
#   ./bau.sh namen alle|image                     Namen der Pakete (ohne Docker)
#   ./bau.sh schluessel <quelle>                  Eingabeschluessel und seine Bestandteile (ohne Docker)
#   ./bau.sh source <quelle>                      fetch and check the upstream source and print the path of its .orig tarball
#                                                  (without Docker; for the tests, see tests/telephony/)
#
# alle = Pakete mit STATUS=aktiv, image = Pakete mit IMAGE_AN=1 (die ein Rootfs-Bau installiert). Mehrere Pakete
# werden so gebaut, dass jedes nach den Paketen kommt, auf denen es baut (BAUT_AUF in paket.conf: Quellpakete dieses
# Repos, deren Pakete der Bau aus dem eigenen Repo als Bauabhaengigkeit nimmt; ihre Schluessel gehen in den
# Schluessel ein).
# Architektur: ARCH in pakete.conf (Standard arm64), lokal ueberschreibbar mit PAKETE_ARCH (z. B. amd64 fuer eine
# native Bauprobe auf amd64); eine andere Architektur als arm64 geht in den Schluessel ein.
# Ausgaben unter $PAKETE_OUT (Standard: out/ in diesem Repo): dl/ (Debian-Quellen), release/ (Release-Dateien),
# bau/<quelle>/<fassung>/,
# repo/ (reprepro, Suite wie in pakete.conf, arm64 + source; repo/stand/<quelle> = Fassung und Schluessel), nachziehen/.
# PAKETE_REGISTRY_LOKAL=<ordner mit .deb>: ersetzt bei einem Probebau die Registry fuer BAUT_AUF_REGISTRY (amd64).
# Umgebung: PAKETE_OUT, PAKETE_ERGEBNIS (Ordner: Ergebnis jedes Baus zusaetzlich nach <ordner>/<quelle>/, fuer einlegen),
#   PAKETE_STRENG=1 (gleiche Fassung mit anderem Inhalt ist ein Fehler statt einer Warnung),
#   PAKETE_GPG_KEY (Schluessel zum Signieren des Repos) mit PAKETE_GNUPGHOME (Standard $GNUPGHOME bzw. ~/.gnupg),
#   PAKETE_TIMEOUT (Sekunden je Containerlauf, Standard 21600), NICE (Standard 10),
#   PAKETE_DOCKER_OPT (zusaetzliche Optionen fuer docker run des Baus, z. B. --cpuset-cpus=0-4 --memory=8g),
#   PAKETE_CCACHE=0 (ohne Compiler-Cache bauen), PAKETE_CCACHE_MAX (Obergrenze je Paket, Standard 2G),
#   PAKETE_TEST=<commit> (lokaler Testbau: Fassung <debian>+pd<n>~test.<7 Zeichen des Commits>; sie sortiert vor
#   der Fassung aus main, apt ersetzt einen Testbau also durch den spaeteren Bau aus main. Geht nicht in den
#   Schluessel ein. Die CI setzt es nicht: Pull Requests bauen die endgueltige Fassung.)
# Compiler-Cache: $PAKETE_OUT/ccache/<quelle>/ (ccache), bleibt ueber Bauten erhalten; geht nicht in den Schluessel ein,
#   weil ein Treffer dieselbe Objektdatei liefert wie der Compiler. Die CI legt ihn nach jedem Bau als Artefakt
#   ccache-<quelle> ab; ccache holt das neueste. Ein Treffer uebernimmt die Objektdatei ungeprueft, deshalb kommen
#   Artefakte (Pakete wie Caches) nur aus Laeufen, deren Quell-Repository dieses ist, nie aus Forks.
# Rueckgabe: 0 gut, 1 Fehler, 2 Aufruf, 3 neuere Debian-Fassung (pruefen), Patch-Konflikt (nachziehen) bzw. Neubau
# noetig (veraltet).
set -euo pipefail
{ # ganzes Skript als ein Block: bash liest es vor dem Start vollstaendig (Aenderungen waehrend eines Laufs schaden nicht)
M=$(cd "$(dirname "$0")" && pwd)   # Baumaschinerie: Dockerfile, bau-innen*.sh
R=$(cd "${PAKETE_REZEPTE:-$M}" && pwd)   # Rezepte: pakete.conf, <quelle>/paket.conf
O=${PAKETE_OUT:-$R/out}
ARCH=
FEHLT_ERLAUBT_ALLE=
. "$R/pakete.conf"
ARCH=${PAKETE_ARCH:-${ARCH:-arm64}}
TIMEOUT=${PAKETE_TIMEOUT:-21600}
NI="nice -n ${NICE:-10}"
BAUIMG=pocket-debs-bau-$SUITE-$ARCH
REPOIMG=pocket-debs-repo-$SUITE
fehler() { echo "FEHLER: $*" >&2; exit 1; }
log() { echo "=== $(date +%H:%M:%S) $*"; }
mkdir -p "$O"
O=$(cd "$O" && pwd)

if [ -n "$SNAPSHOT" ]; then
	APT_BASIS="http://snapshot.debian.org/archive/debian/$SNAPSHOT"; APT_OPT="[check-valid-until=no] "
else
	APT_BASIS=$MIRROR; APT_OPT=
fi

# Bau-Images: fehlen sie, werden sie einmal gebaut (Sperre gegen parallele Aufrufe). Das Bau-Image hat die
# Architektur ARCH (arm64 auf amd64 ueber qemu-user-binfmt, sonst nativ), das Repo-Image die des Rechners. Das
# Basis-Image kommt immer aus der Registry (--pull) in der verlangten Architektur, nicht vom lokalen Tag
# debian:<suite>, der eine andere Architektur haben kann.
bild() {   # bild <name> [<docker-build-optionen...>]
	local n=$1; shift
	docker image inspect "$n" > /dev/null 2>&1 && return 0
	( flock -w 3600 9 || true
	  docker image inspect "$n" > /dev/null 2>&1 \
		|| docker build -q --pull "$@" --build-arg SUITE="$SUITE" -t "$n" "$M" > /dev/null ) 9>> "$O/.image.lock"
}
images() { bild "$BAUIMG" --platform "linux/$ARCH"; bild "$REPOIMG"; }

lade_conf() {   # lade_conf <quelle>: Variablen aus <quelle>/paket.conf; ART=debian oder git
	local q=$1 e
	[ -f "$R/$q/paket.conf" ] || fehler "unbekanntes Paket $q ($R/$q/paket.conf fehlt)"
	QUELLE= DEBIAN= DSC_SHA256= REVISION= OPTIONEN=nocheck PROFILE= BAUART=source,any IMAGE= IMAGE_AN=0 STATUS=aktiv DATEIEN_KOPF= CHANGELOG= PRUEFEN= FEHLT_ERLAUBT= APT_KOMPONENTEN=
	GIT= COMMIT= GIT_ZWEIG=master GIT_FASSUNG= GIT_DATUM= NATIV_FASSUNG= DEBIAN_PATCHES_AUS= BAUT_AUF= NATIVE_TO_QUILT= BAUT_AUF_REGISTRY=
	RELEASE_FASSUNG= RELEASE_DATEIEN=
	UPSTREAM_GIT= UPSTREAM_ZWEIG= UPSTREAM_COMMIT= UPSTREAM_DATUM= UPSTREAM_PFADE= ENTFAELLT_AB=
	. "$R/$q/paket.conf"
	PAKETIERUNG=debian
	[ "$QUELLE" = "$q" ] || fehler "$q/paket.conf: QUELLE=$QUELLE passt nicht zum Ordner"
	[ -n "$REVISION" ] || fehler "$q/paket.conf: REVISION fehlt"
	OHNE_EPOCHE=${DEBIAN#*:}
	e=; case $DEBIAN in *:*) e=${DEBIAN%%:*}: ;; esac
	case $NATIVE_TO_QUILT in '') ;; 1) [ -n "$GIT" ] || fehler "$q/paket.conf: NATIVE_TO_QUILT only in git recipes" ;;
		*) fehler "$q/paket.conf: NATIVE_TO_QUILT is 1 or empty" ;; esac
	if [ -n "$GIT" ]; then
		# Git-Rezept: Upstream-Quelltext eines festen Commits, Paketierung aus dem Debian-Quellpaket DEBIAN.
		# <git_fassung>.git<datum>.<commit> sortiert nach <git_fassung> und nach aelteren Commits; die ersten drei
		# Teile bleiben Zahlen (dh_plasmaversionbase liest die dritte Stelle als Zahl).
		ART=git
		[[ $COMMIT =~ ^[0-9a-f]{40}$ ]] || fehler "$q/paket.conf: COMMIT ist keine volle Commit-ID"
		[[ $GIT_DATUM =~ ^[0-9]{8}$ ]] || fehler "$q/paket.conf: GIT_DATUM (JJJJMMTT) fehlt"
		[[ $GIT_FASSUNG =~ ^[0-9][A-Za-z0-9.~]*$ ]] || fehler "$q/paket.conf: GIT_FASSUNG fehlt oder ist ungueltig"
		[ -z "$NATIV_FASSUNG" ] || fehler "$q/paket.conf: GIT und NATIV_FASSUNG schliessen sich aus"
		if [ -n "$NATIVE_TO_QUILT" ]; then
			# packaging of the commit (debian/ of a native package); DEBIAN is optional, only for the comparison
			PAKETIERUNG=commit
			[ ! -e "$R/$q/debian" ] || fehler "$q: with NATIVE_TO_QUILT the packaging is debian/ of the commit, not $q/debian/"
			[ -z "$DEBIAN" ] || [ -n "$DSC_SHA256" ] || fehler "$q/paket.conf: DEBIAN needs DSC_SHA256"
			[ -n "$DEBIAN" ] || [ -z "$DSC_SHA256" ] || fehler "$q/paket.conf: DSC_SHA256 only with DEBIAN"
		elif [ -z "$DEBIAN" ]; then
			# eigene Paketierung unter <quelle>/debian/ statt der eines Debian-Quellpakets
			PAKETIERUNG=eigen
			[ -f "$R/$q/debian/control" ] || fehler "$q/paket.conf: ohne DEBIAN gehoert die Paketierung nach $q/debian/"
			[ -z "$DSC_SHA256$DEBIAN_PATCHES_AUS" ] || fehler "$q/paket.conf: DSC_SHA256 und DEBIAN_PATCHES_AUS nur mit DEBIAN"
			[ ! -d "$R/$q/debian-patches" ] || fehler "$q: debian-patches/ nur mit DEBIAN (eigene Paketierung direkt in $q/debian/ aendern)"
		fi
		[ -z "$UPSTREAM_GIT" ] || fehler "$q/paket.conf: UPSTREAM_GIT nur in Debian-Rezepten (ein Git-Rezept nimmt den ganzen Commit)"
		UPSTREAM_FASSUNG=$GIT_FASSUNG.git$GIT_DATUM.${COMMIT:0:7}
		FASSUNG=$e$UPSTREAM_FASSUNG-0$VERSION_TAG$REVISION
		[ -z "$RELEASE_FASSUNG" ] || fehler "$q/paket.conf: GIT und RELEASE_FASSUNG schliessen sich aus"
	elif [ -n "$RELEASE_FASSUNG" ]; then
		# Release-Rezept: fertige Dateien eines Upstream-Releases (RELEASE_DATEIEN: "<url> <sha256>" je Zeile) als
		# .orig.tar.xz, Paketierung aus <quelle>/debian/; wie ein Git-Rezept mit eigener Paketierung gebaut
		ART=git
		PAKETIERUNG=eigen
		[[ $RELEASE_FASSUNG =~ ^[0-9][A-Za-z0-9.+~]*$ ]] || fehler "$q/paket.conf: RELEASE_FASSUNG ist ungueltig"
		[ -z "$DEBIAN$DSC_SHA256$NATIV_FASSUNG$UPSTREAM_GIT$DEBIAN_PATCHES_AUS" ] \
			|| fehler "$q/paket.conf: ein Release-Rezept hat kein DEBIAN, DSC_SHA256, NATIV_FASSUNG, UPSTREAM_GIT, DEBIAN_PATCHES_AUS"
		[ -f "$R/$q/debian/control" ] || fehler "$q/paket.conf: die Paketierung eines Release-Rezepts gehoert nach $q/debian/"
		[ ! -d "$R/$q/debian-patches" ] || fehler "$q: debian-patches/ nur mit DEBIAN"
		release_dateien | while read -r u h; do
			[[ $u =~ ^https://[^[:space:]]+/[^/[:space:]]+$ && $h =~ ^[0-9a-f]{64}$ ]] \
				|| fehler "$q/paket.conf: RELEASE_DATEIEN: \"<url> <sha256>\" je Zeile erwartet"
		done || exit 1
		[ -n "$(release_dateien)" ] || fehler "$q/paket.conf: RELEASE_DATEIEN fehlt"
		UPSTREAM_FASSUNG=$RELEASE_FASSUNG
		FASSUNG=$e$UPSTREAM_FASSUNG-0$VERSION_TAG$REVISION
	elif [ -n "$NATIV_FASSUNG" ]; then
		# natives Debian-Quellpaket unter eigener Fassung (deren Nummer Bedeutung hat, z. B. plasma-version), sonst
		# wie ein Git-Rezept ohne Upstream-Quelltext; ~<tag><n> sortiert vor einer Debian-Fassung NATIV_FASSUNG
		ART=git
		[[ $NATIV_FASSUNG =~ ^[0-9][A-Za-z0-9.+]*$ ]] || fehler "$q/paket.conf: NATIV_FASSUNG ist ungueltig"
		UPSTREAM_FASSUNG=
		FASSUNG=$e$NATIV_FASSUNG~$VERSION_TAG$REVISION
	else
		ART=debian
		[ -n "$DEBIAN" ] || fehler "$q/paket.conf: DEBIAN fehlt"
		if [ -n "$UPSTREAM_GIT" ]; then
			# Pfade aus einem Upstream-Commit auf der Debian-Quelle
			[[ $UPSTREAM_COMMIT =~ ^[0-9a-f]{40}$ ]] || fehler "$q/paket.conf: UPSTREAM_COMMIT ist keine volle Commit-ID"
			[[ $UPSTREAM_DATUM =~ ^[0-9]{8}$ ]] || fehler "$q/paket.conf: UPSTREAM_DATUM (JJJJMMTT) fehlt"
			[ -n "$UPSTREAM_ZWEIG" ] || fehler "$q/paket.conf: UPSTREAM_ZWEIG fehlt"
			[ -n "${UPSTREAM_PFADE//[[:space:]]/}" ] || fehler "$q/paket.conf: UPSTREAM_PFADE fehlt"
			# DEP-3-Kopf des Datei-Patches, der die Upstream-Dateien traegt
			[ -n "$DATEIEN_KOPF" ] || DATEIEN_KOPF="Description: files of upstream branch $UPSTREAM_ZWEIG at commit ${UPSTREAM_COMMIT:0:12}
 The files of these paths replace those of the same name or are added:
$(printf '%s\n' "$UPSTREAM_PFADE" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//; /^$/d; s/^/ /')
Origin: upstream, $UPSTREAM_GIT commit $UPSTREAM_COMMIT
Forwarded: not-needed"
		fi
		FASSUNG=$DEBIAN+$VERSION_TAG$REVISION
	fi
	FASSUNG=$FASSUNG${PAKETE_TEST:+~test.${PAKETE_TEST:0:7}}
	FASSUNG_DATEI=${FASSUNG#*:}
	export QUELLE DEBIAN FASSUNG OPTIONEN PROFILE BAUART MAINTAINER SUITE CHANGELOG DATEIEN_KOPF FEHLT_ERLAUBT
	export GIT COMMIT GIT_FASSUNG DEBIAN_PATCHES_AUS FEHLT_ERLAUBT_ALLE PAKETIERUNG RELEASE_FASSUNG
	POOL=$(pool "$QUELLE")
}
release_dateien() { printf '%s\n' "$RELEASE_DATEIEN" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//; /^$/d'; }
pool() { case $1 in lib?*) echo "main/${1:0:4}/$1" ;; *) echo "main/${1:0:1}/$1" ;; esac; }

# Zusaetzliche Dateien eines Pakets: <quelle>/dateien/ bildet den Quellbaum ab (<quelle>/dateien/a/b.c -> a/b.c),
# bau-innen.sh macht daraus den Patch debian/patches/pocket-debs/0000-pocket-debs-files.patch
dateien() { [ -d "$R/$QUELLE/dateien" ] && (cd "$R/$QUELLE/dateien" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) || true; }
dateien_kopieren() {   # dateien_kopieren <ziel>
	local f
	dateien | while read -r f; do install -D -m 644 "$R/$QUELLE/dateien/$f" "$1/$f"; done
}

alle_pakete() {   # alle_pakete <alle|image>
	local f
	for f in "$R"/*/paket.conf; do
		( lade_conf "$(basename "$(dirname "$f")")"
		  case $1 in alle) [ "$STATUS" = aktiv ] ;; image) [ "$IMAGE_AN" = 1 ] ;; esac && echo "$QUELLE" ) || true
	done
}

# ---------------- Debian-Quellpaket holen und pruefen ----------------
# Die .dsc wird gegen DSC_SHA256 aus paket.conf geprueft, die uebrigen Dateien gegen Checksums-Sha256 der .dsc.
# Quelle: Spiegel (pool), sonst snapshot.debian.org (aeltere Fassungen).
hole() {   # hole <url> <ziel>
	timeout 900 curl -fsSL --retry 3 -o "$2.part" "$1" && mv "$2.part" "$2"
}
snapshot_url() {   # snapshot_url <datei>: URL auf snapshot.debian.org ueber die Pruefsumme
	timeout 120 curl -fsSL "https://snapshot.debian.org/mr/package/$QUELLE/$OHNE_EPOCHE/srcfiles?fileinfo=1" \
		| python3 -I -c 'import json,sys
d=json.load(sys.stdin); n=sys.argv[1]
for h,infos in d["fileinfo"].items():
    if any(i["name"]==n for i in infos): print("https://snapshot.debian.org/file/"+h); break' "$1"
}
quelle_holen() {
	D=$O/dl/$QUELLE/$OHNE_EPOCHE
	mkdir -p "$D"
	local dsc=${QUELLE}_$OHNE_EPOCHE.dsc
	if ! echo "$DSC_SHA256  $D/$dsc" | sha256sum -c --status 2>/dev/null; then
		rm -f "$D/$dsc"
		hole "$APT_BASIS/pool/$POOL/$dsc" "$D/$dsc" 2>/dev/null || hole "$(snapshot_url "$dsc")" "$D/$dsc" \
			|| fehler "$dsc nicht ladbar"
		echo "$DSC_SHA256  $D/$dsc" | sha256sum -c --status || fehler "Pruefsumme von $dsc passt nicht zu DSC_SHA256"
	fi
	awk '/^Checksums-Sha256:/ {s=1; next} /^[^ ]/ {s=0} s && NF == 3 {print $1, $3}' "$D/$dsc" | while read -r sum f; do
		echo "$sum  $D/$f" | sha256sum -c --status 2>/dev/null && continue
		rm -f "$D/$f"
		echo "lade $f"
		hole "$APT_BASIS/pool/$POOL/$f" "$D/$f" 2>/dev/null || hole "$(snapshot_url "$f")" "$D/$f" || fehler "$f nicht ladbar"
		echo "$sum  $D/$f" | sha256sum -c --status || fehler "Pruefsumme von $f passt nicht zur .dsc"
	done
}

# ---------------- Upstream-Quelltext eines Git-Rezepts ----------------
# Ein Bare-Repository je Quelle unter $O/git/ haelt die gebrauchten Commits (flach geholt); git prueft die Objekte
# gegen ihre IDs, COMMIT in paket.conf legt den Inhalt also fest. git archive macht daraus das .orig.tar.xz.
git_holen() {   # git_holen <ziel>: <ziel>/<quelle>_<upstream>.orig.tar.xz aus COMMIT
	local g=$O/git/$QUELLE.git f=${QUELLE}_$UPSTREAM_FASSUNG.orig.tar.xz
	[ -d "$g" ] || git init -q --bare "$g"
	if ! git -C "$g" cat-file -e "$COMMIT^{commit}" 2> /dev/null; then
		echo "hole $GIT $COMMIT"
		timeout 1800 git -C "$g" fetch -q --depth 1 "$GIT" "$COMMIT" || fehler "$QUELLE: $COMMIT aus $GIT nicht ladbar"
	fi
	if [ "$PAKETIERUNG" = commit ]; then
		# native package: the orig tarball without debian/, the packaging of the commit as a tar of its own
		git -C "$g" archive --format=tar --prefix="$QUELLE-$UPSTREAM_FASSUNG/" "$COMMIT" -- . ':(exclude)debian' \
			| xz -6 -T1 > "$1/$f.part"
		git -C "$g" archive --format=tar -o "$1/${QUELLE}_$UPSTREAM_FASSUNG.packaging.tar" "$COMMIT" -- debian \
			|| fehler "$QUELLE: commit ${COMMIT:0:7} has no debian/ (NATIVE_TO_QUILT)"
	elif [ "$PAKETIERUNG" = eigen ] && [ -n "$(git -C "$g" ls-tree "$COMMIT" debian)" ]; then
		# packaging of our own: a debian/ of the upstream source stays out of the orig tarball
		git -C "$g" archive --format=tar --prefix="$QUELLE-$UPSTREAM_FASSUNG/" "$COMMIT" -- . ':(exclude)debian' \
			| xz -6 -T1 > "$1/$f.part"
	else
		git -C "$g" archive --format=tar --prefix="$QUELLE-$UPSTREAM_FASSUNG/" "$COMMIT" | xz -6 -T1 > "$1/$f.part"
	fi
	mv "$1/$f.part" "$1/$f"
}

# Dateien eines Releases (RELEASE_DATEIEN): einmal nach $O/release/<quelle>/<fassung>/ geladen und gegen ihre sha256
# geprueft (liegt dort schon eine Datei mit der Pruefsumme, wird nichts geladen), dann als
# <ziel>/<quelle>_<fassung>.orig.tar.xz mit dem Ordner <quelle>-<fassung>/ (Dateien 644, ohne Zeitstempel und Besitzer,
# damit jede Revision dasselbe .orig.tar.xz hat)
release_holen() {   # release_holen <ziel>
	local c=$O/release/$QUELLE/$RELEASE_FASSUNG t=$1/release f=${QUELLE}_$UPSTREAM_FASSUNG.orig.tar.xz u h n
	mkdir -p "$c" "$t/$QUELLE-$UPSTREAM_FASSUNG"
	while read -r u h; do
		n=${u##*/}
		if ! echo "$h  $c/$n" | sha256sum -c --status 2> /dev/null; then
			echo "hole $u"
			timeout 900 curl -fsSL -o "$c/$n.part" "$u" || fehler "$QUELLE: $u nicht ladbar"
			echo "$h  $c/$n.part" | sha256sum -c --status || { rm -f "$c/$n.part"; fehler "$QUELLE: Pruefsumme von $u falsch"; }
			mv "$c/$n.part" "$c/$n"
		fi
		install -m 644 "$c/$n" "$t/$QUELLE-$UPSTREAM_FASSUNG/$n"
	done < <(release_dateien)
	tar -C "$t" --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf - \
		"$QUELLE-$UPSTREAM_FASSUNG" | xz -6 -T1 > "$1/$f.part"
	mv "$1/$f.part" "$1/$f"
	rm -rf "$t"
}

# Pfade eines Upstream-Commits fuer ein Debian-Rezept (UPSTREAM_*): dasselbe flache Bare-Repository je Quelle,
# git archive mit den Pathspecs aus UPSTREAM_PFADE (einer je Zeile), ausgepackt in den Ordner der zusaetzlichen
# Dateien (vor <quelle>/dateien/, die gewinnen). Ein Pathspec, der nichts mehr trifft, ist ein Fehler (Upstream hat
# Dateien verschoben: Pfade anpassen).
upstream_holen() {   # upstream_holen <ziel>: Dateien unter <ziel>/
	local g=$O/git/$QUELLE.git p
	local -a ps=()
	[ -d "$g" ] || git init -q --bare "$g"
	if ! git -C "$g" cat-file -e "$UPSTREAM_COMMIT^{commit}" 2> /dev/null; then
		echo "hole $UPSTREAM_GIT $UPSTREAM_COMMIT"
		timeout 1800 git -C "$g" fetch -q --depth 1 "$UPSTREAM_GIT" "$UPSTREAM_COMMIT" \
			|| fehler "$QUELLE: $UPSTREAM_COMMIT aus $UPSTREAM_GIT nicht ladbar"
	fi
	while read -r p; do [ -z "$p" ] || ps+=("$p"); done <<< "$UPSTREAM_PFADE"
	git -C "$g" archive --format=tar "$UPSTREAM_COMMIT" -- "${ps[@]}" > "$1.upstream.tar" \
		|| fehler "$QUELLE: UPSTREAM_PFADE passen nicht auf $UPSTREAM_COMMIT"
	mkdir -p "$1"
	tar -xf "$1.upstream.tar" -C "$1" --no-same-owner --mode=u+rw,go+r
	echo "Upstream ${UPSTREAM_COMMIT:0:7}: $(tar -tf "$1.upstream.tar" | grep -vc '/$') Dateien"
	rm -f "$1.upstream.tar"
}

# ---------------- Rezepte, die auf anderen bauen (BAUT_AUF) ----------------
baut_auf_alle() {   # baut_auf_alle <quelle>: alle Rezepte, auf denen <quelle> mittelbar oder unmittelbar baut
	local q b
	declare -A gesehen=()
	local offen
	offen=$( (lade_conf "$1"; echo "$BAUT_AUF") )
	while [ -n "${offen// /}" ]; do
		set -- $offen
		q=$1; shift; offen="$*"
		[ -z "${gesehen[$q]:-}" ] || continue
		[ "$q" != "$QUELLE" ] || fehler "BAUT_AUF: Kreis ueber $q"
		gesehen[$q]=1
		b=$( (lade_conf "$q"; echo "$BAUT_AUF") )
		offen="$offen $b"
	done
	printf '%s\n' "${!gesehen[@]}" | LC_ALL=C sort | tr '\n' ' '
}
reihenfolge() {   # reihenfolge <quelle...>: dieselben Quellen, jede nach denen, auf denen sie baut (sofern gewaehlt)
	local q b n fertig=" " rest="$*" weiter
	while [ -n "${rest// /}" ]; do
		weiter= n=0
		for q in $rest; do
			local bereit=1
			for b in $( (lade_conf "$q"; echo "$BAUT_AUF") ); do
				case " $* " in *" $b "*) case $fertig in *" $b "*) ;; *) bereit=0 ;; esac ;; esac
			done
			if [ $bereit = 1 ]; then echo "$q"; fertig="$fertig$q "; n=1; else weiter="$weiter $q"; fi
		done
		[ $n = 1 ] || fehler "BAUT_AUF: Kreis zwischen$weiter"
		rest=$weiter
	done
}

# ---------------- Eingabeschluessel ----------------
# Alles, was das Ergebnis bestimmt: Suite/Spiegel/Snapshot, Rezept (pakete.conf, Dockerfile, bau-innen.sh), paket.conf
# (Debian-Fassung, .dsc-Pruefsumme, Revision, Profile), Patches, zusaetzliche Dateien. Haengt nur von Dateien im Repo
# ab (kein Docker noetig), deshalb auf jedem Rechner und in der CI derselbe Schluessel.
# Nicht enthalten: bau.sh (Aufrufschicht), der Stand des Bau-Images und der Bauabhaengigkeiten im Spiegel zum
# Bauzeitpunkt (fest nur mit SNAPSHOT); nach einem neuen Bau-Image mit --neu bauen.
# Git-Rezepte: statt bau-innen.sh bau-innen-git.sh (COMMIT steht in paket.conf). BAUT_AUF: die Schluessel der
# Pakete, auf denen das Rezept baut (ein neuer Stand dort baut es neu). Eigene Paketierung: alle Dateien unter
# <quelle>/debian/.
schluessel_teile() {
	local f q a= innen=bau-innen.sh
	[ "$ART" = debian ] || innen=bau-innen-git.sh
	[ "$ARCH" = arm64 ] || a=" arch=$ARCH"
	echo "suite=$SUITE snapshot=${SNAPSHOT:--} spiegel=$MIRROR$a"
	(cd "$R" && sha256sum pakete.conf) && (cd "$M" && sha256sum Dockerfile "$innen") \
		&& (cd "$R" && sha256sum "$QUELLE/paket.conf" && { find "$QUELLE/patches" "$QUELLE/debian-patches" -maxdepth 1 -type f -name '*.patch' 2>/dev/null || true; } | LC_ALL=C sort | xargs -r sha256sum)
	dateien | while read -r f; do echo "$(sha256sum < "$R/$QUELLE/dateien/$f" | cut -d' ' -f1)  $f"; done
	[ "$PAKETIERUNG" != eigen ] || (cd "$R" && find "$QUELLE/debian" -type f | LC_ALL=C sort | xargs -r sha256sum)
	for q in $BAUT_AUF; do echo "baut_auf $q $( (lade_conf "$q"; schluessel) )"; done
}
schluessel() { schluessel_teile | sha256sum | cut -c1-16; }

# Datum des Changelog-Eintrags: Commit-Zeit des Rezepts (reproduzierbar, braucht die Historie: in der CI volle
# Tiefe auschecken), bei lokalen Aenderungen die aktuelle Zeit
datum() {
	if [ -n "$(git -C "$R" status --porcelain -- "$QUELLE" 2>/dev/null)" ] || ! git -C "$R" log -1 --format=%cD -- "$QUELLE" 2>/dev/null | grep -q .; then
		date -R; return
	fi
	git -C "$R" log -1 --format=%cD -- "$QUELLE"
}

# ---------------- Repo (reprepro) ----------------
repo() {   # repo <ordner> <reprepro-argumente...>: <ordner> ist im Container /ein
	local ein=$1 sign= g=${PAKETE_GNUPGHOME:-${GNUPGHOME:-$HOME/.gnupg}}
	shift
	mkdir -p "$O/repo/conf"
	[ -z "${PAKETE_GPG_KEY:-}" ] || sign="SignWith: $PAKETE_GPG_KEY"
	cat > "$O/repo/conf/distributions" <<EOF
Origin: $REPO_ORIGIN
Label: $REPO_LABEL
Codename: $SUITE
Architectures: $ARCH source
Components: $REPO_COMPONENT
Description: $REPO_DESCRIPTION
$sign
EOF
	printf 'verbose\nbasedir /repo\n' > "$O/repo/conf/options"
	flock -w 600 "$O/.repo.lock" docker run --rm -u "$(id -u):$(id -g)" -v "$O/repo:/repo" -v "$ein:/ein:ro" \
		${sign:+-v "$(cd "$g" && pwd):/gnupg" -e GNUPGHOME=/gnupg} "$REPOIMG" reprepro -b /repo "$@"
}
stand_wert() { sed -n "s/^$1=//p" "$2" 2>/dev/null || true; }   # stand_wert <feld> <datei>
im_repo() {   # im_repo <schluessel>: Quelle in unserer Fassung im Repo und mit diesem Schluessel gebaut?
	[ -f "$O/repo/pool/$POOL/${QUELLE}_$FASSUNG_DATEI.dsc" ] \
		&& [ "$(stand_wert fassung "$O/repo/stand/$QUELLE")" = "$FASSUNG" ] \
		&& [ "$(stand_wert schluessel "$O/repo/stand/$QUELLE")" = "$1" ]
}

# Ergebnisordner eines Baus: .deb, .dsc mit den Dateien daraus, STAND (quelle/fassung/schluessel), BUILDINFO,
# SHA256SUMS ueber alle Paketdateien, patches.txt, vergleich.txt. ins_repo legt ihn ins Repo (auch Ergebnisse aus
# der CI: ./bau.sh einlegen bzw. holen).
dsc_dateien() { awk '/^Checksums-Sha256:/ {s=1; next} /^[^ ]/ {s=0} s && NF == 3 {print $3}' "$1"; }
ins_repo() {   # ins_repo <ordner>
	local d q f k dsc p alt debs= e
	d=$(cd "$1" && pwd)
	q=$(stand_wert quelle "$d/STAND") f=$(stand_wert fassung "$d/STAND") k=$(stand_wert schluessel "$d/STAND")
	[ -n "$q" ] && [ -n "$f" ] && [ -n "$k" ] || fehler "$d/STAND fehlt oder ist unvollstaendig"
	(cd "$d" && sha256sum -c --quiet SHA256SUMS) || fehler "$d: Pruefsummen passen nicht (SHA256SUMS)"
	dsc=${q}_${f#*:}.dsc p=$(pool "$q")
	[ -f "$d/$dsc" ] || fehler "$d/$dsc fehlt"
	# gleiche Fassung mit anderem Inhalt wird ersetzt (lokal) bzw. abgelehnt (PAKETE_STRENG=1)
	alt=$(stand_wert schluessel "$O/repo/stand/$q")
	if [ -f "$O/repo/pool/$p/$dsc" ] && [ "$alt" != "$k" ]; then
		[ "${PAKETE_STRENG:-0}" != 1 ] || fehler "$q $f liegt mit anderem Inhalt im Repo: REVISION in $q/paket.conf erhoehen"
		echo "WARNUNG: $q $f lag mit anderen Eingaben im Repo und wird ersetzt (vor einer Veroeffentlichung REVISION erhoehen)" >&2
	fi
	repo "$d" removesrc "$SUITE" "$q" > /dev/null 2>&1 || true
	repo "$d" -C "$REPO_COMPONENT" -P optional includedsc "$SUITE" "/ein/$dsc"
	for e in "$d"/*.deb; do debs="$debs /ein/$(basename "$e")"; done
	repo "$d" -C "$REPO_COMPONENT" includedeb "$SUITE" $debs
	mkdir -p "$O/repo/stand"
	cp "$d/STAND" "$O/repo/stand/$q"
	log "$q $f: im Repo (Schluessel $k)"
}

# ---------------- Bau ----------------
bau() {   # bau <quelle> <neu 0|1>
	lade_conf "$1"
	local K W E rc f
	K=$(schluessel)
	# Sperre je Paket: parallele Aufrufe (z. B. zwei Image-Bauten) bauen dasselbe Paket nicht doppelt
	exec 7>> "$O/.bau-$QUELLE.lock"
	flock -w "$TIMEOUT" 7 || fehler "Sperre $O/.bau-$QUELLE.lock"
	if [ "$2" = 0 ] && im_repo "$K"; then
		log "$QUELLE $FASSUNG: uebersprungen (gleicher Eingabeschluessel $K im Repo; --neu erzwingt)"
		return 0
	fi
	log "$QUELLE $FASSUNG: bauen (Schluessel $K)"
	W=$O/bau/$QUELLE/$FASSUNG_DATEI
	rm -rf "$W"; mkdir -p "$W/out" "$W/dateien" "$W/orig"
	# without DEBIAN (own packaging, or that of the commit) there is no Debian source package: /dl stays empty
	if [ -z "$DEBIAN" ]; then D=$W/dl; mkdir -p "$D"; else quelle_holen; fi
	[ -z "$UPSTREAM_GIT" ] || upstream_holen "$W/dateien"
	dateien_kopieren "$W/dateien"
	schluessel_teile > "$W/EINGABEN"
	local innen=bau-innen.sh apt="deb $APT_OPT$APT_BASIS $SUITE main${APT_KOMPONENTEN:+ $APT_KOMPONENTEN}" eigen= alle=
	if [ "$ART" = git ]; then
		innen=bau-innen-git.sh
		[ -z "$GIT" ] || git_holen "$W/orig"
		[ -z "$RELEASE_FASSUNG" ] || release_holen "$W/orig"
	fi
	# Pakete aus dem eigenen Repo als Bauabhaengigkeit: jedes Rezept aus BAUT_AUF (auch mittelbar) muss mit seinem
	# aktuellen Schluessel im Repo liegen; der Bau darf nur aus diesen Quellen etwas aus dem Repo nehmen.
	if [ -n "$BAUT_AUF" ]; then
		alle=$(baut_auf_alle "$QUELLE")
		for q in $alle; do
			( lade_conf "$q"; im_repo "$(schluessel)" ) \
				|| fehler "$QUELLE baut auf $q: $q in seinem aktuellen Stand zuerst bauen (./bau.sh bau $q)"
		done
		eigen=$O/repo
		apt="$apt
deb [trusted=yes] file:/eigen $SUITE $REPO_COMPONENT"
	fi
	# Pakete eigener Projekte mit eigener Pipeline als Bauabhaengigkeit (BAUT_AUF_REGISTRY: Quellpakete, z. B. linauto
	# fuer liblinauto-car-dev): aus der signierten Registry, alles andere von dort ist gesperrt. Die Einrichtung
	# geschieht hier und nicht im Innenskript, damit sie nicht in den Schluessel aller Rezepte eingeht.
	local regpin= reglokal=
	if [ -n "$BAUT_AUF_REGISTRY" ] && [ -n "${PAKETE_REGISTRY_LOKAL:-}" ]; then
		# Probebau auf einer Architektur, fuer die die Registry nichts hat (amd64): Ordner mit den .deb statt der
		# Registry, Index hier erzeugt.
		reglokal=$(cd "$PAKETE_REGISTRY_LOKAL" && pwd)
		(cd "$reglokal" && dpkg-scanpackages -m . > Packages 2> /dev/null) || fehler "PAKETE_REGISTRY_LOKAL: kein Index aus $reglokal"
		apt="$apt
deb [trusted=yes] file:/registry-lokal ./"
	elif [ -n "$BAUT_AUF_REGISTRY" ]; then
		local reg=${REGISTRY:-https://codeberg.org/api/packages/tuxling/debian} rh
		rh=${reg#*://}; rh=${rh%%/*}
		apt="$apt
deb [signed-by=/pakete/tuxling-registry.asc] $reg ${REG_SUITE:-testing} main"
		regpin=$W/registry.pref
		{ printf 'Package: *\nPin: origin %s\nPin-Priority: -1\n' "$rh"
		  for q in $BAUT_AUF_REGISTRY; do printf '\nPackage: src:%s\nPin: origin %s\nPin-Priority: 500\n' "$q" "$rh"; done
		} > "$regpin"
	fi
	local t0=$SECONDS cc=
	if [ "${PAKETE_CCACHE:-1}" != 0 ]; then mkdir -p "$O/ccache/$QUELLE"; cc="$O/ccache/$QUELLE"; fi
	rc=0
	timeout "$TIMEOUT" docker run --rm --platform "linux/$ARCH" ${PAKETE_DOCKER_OPT:-} \
		-e QUELLE -e DEBIAN -e FASSUNG -e MODUS=bau -e OPTIONEN -e PROFILE -e BAUART -e MAINTAINER -e SUITE -e CHANGELOG -e DATEIEN_KOPF -e FEHLT_ERLAUBT \
		-e GIT -e COMMIT -e GIT_FASSUNG -e DEBIAN_PATCHES_AUS -e FEHLT_ERLAUBT_ALLE -e PAKETIERUNG -e RELEASE_FASSUNG -e BAUT_AUF_ALLE="$alle" \
		-e PATCH_ORDNER="$REPO_LABEL" -e REPO_COMPONENT="$REPO_COMPONENT" -e REPO_ORIGIN="$REPO_ORIGIN" \
		-e DATUM="$(datum)" -e APT_QUELLE="$apt" -e HUID="$(id -u)" -e HGID="$(id -g)" \
		-v "$M:/pakete:ro" -v "$R/$QUELLE:/rezept:ro" -v "$D:/dl:ro" -v "$W/dateien:/dateien:ro" -v "$W/out:/out" \
		-v "$W/orig:/orig:ro" ${eigen:+-v "$eigen:/eigen:ro"} ${regpin:+-v "$regpin:/etc/apt/preferences.d/registry:ro"} \
		${reglokal:+-v "$reglokal:/registry-lokal:ro"} \
		${cc:+-v "$cc:/ccache" -e CCACHE_MAXSIZE="${PAKETE_CCACHE_MAX:-2G}"} \
		"$BAUIMG" $NI sh "/pakete/$innen" || rc=$?
	[ $rc = 0 ] || fehler "$QUELLE: Bau fehlgeschlagen (rc $rc, Logs in $W/out/log)"
	local min=$(( (SECONDS - t0) / 60 )) cct=-
	[ ! -f "$W/out/log/ccache.txt" ] || cct=$(sed -n 's/^ *Hits: *//p' "$W/out/log/ccache.txt" | head -1 | tr -d ' ')
	echo "Bauzeit $min min, ccache-Treffer ${cct:--}${cc:+, ccache $(du -sh "$cc" | cut -f1)}"
	# Pruefung aus paket.conf (Shell, laeuft im Ergebnisordner mit den .deb)
	if [ -n "$PRUEFEN" ]; then
		(cd "$W/out" && eval "$PRUEFEN") > "$W/pruefung.log" 2>&1 || { cat "$W/pruefung.log"; fehler "$QUELLE: PRUEFEN fehlgeschlagen"; }
		cat "$W/pruefung.log"
	fi
	# Ergebnisordner: Binaerpakete, Quellpaket (.dsc und die Dateien, die sie nennt), Stand, Bauinfo, Pruefsummen
	E=$W/ergebnis
	mkdir -p "$E"
	mv "$W"/out/*.deb "$W/out/${QUELLE}_$FASSUNG_DATEI.dsc" "$E/"
	for f in $(dsc_dateien "$E/${QUELLE}_$FASSUNG_DATEI.dsc"); do mv "$W/out/$f" "$E/"; done
	printf 'quelle=%s\nfassung=%s\nschluessel=%s\n' "$QUELLE" "$FASSUNG" "$K" > "$E/STAND"
	(cd "$E" && sha256sum -- *.deb *.dsc $(dsc_dateien ./*.dsc)) > "$E/SHA256SUMS"
	{
		echo "# $QUELLE $FASSUNG, gebaut $(date -u '+%F %T') UTC mit bau.sh auf $(uname -m)"
		echo "schluessel=$K"
		echo "pakete_commit=$(git -C "$R" describe --always --dirty 2>/dev/null || echo -)"
		[ "$M" = "$R" ] || echo "maschinerie_commit=$(git -C "$M" describe --always --dirty 2>/dev/null || echo -)"
		[ "$ARCH" = arm64 ] || echo "arch=$ARCH"
		echo "bauimage=$BAUIMG $(docker image inspect -f '{{.Id}}' "$BAUIMG")"
		echo "bauzeit_min=$min"
		echo "ccache_treffer=${cct:--}"
	} > "$E/BUILDINFO"
	cp "$W/out/patches.txt" "$E/"
	cp "$W/out/log/vergleich.txt" "$E/" 2>/dev/null || true
	[ ! -f "$W/pruefung.log" ] || cp "$W/pruefung.log" "$E/"
	ins_repo "$E"
	cat "$E/patches.txt"
	grep '\.deb$' "$E/SHA256SUMS"
	# Platz: Pakete und Quellen liegen jetzt im Repo-Pool (mit PAKETE_ERGEBNIS auch dort); im Bauordner bleiben
	# Logs, .buildinfo, .changes, EINGABEN, STAND, BUILDINFO, SHA256SUMS. Aeltere Bauordner dieser Quelle entfallen.
	if [ -n "${PAKETE_ERGEBNIS:-}" ]; then
		mkdir -p "$PAKETE_ERGEBNIS/$QUELLE"
		find "$PAKETE_ERGEBNIS/$QUELLE" -mindepth 1 -delete
		cp -a "$E"/. "$PAKETE_ERGEBNIS/$QUELLE/"
	fi
	cp "$E/STAND" "$E/BUILDINFO" "$E/SHA256SUMS" "$W/"
	find "$E" "$W/dateien" "$W/orig" -delete
	[ -n "$DEBIAN" ] || rmdir "$W/dl"
	find "$W/out" -maxdepth 1 -type f \( -name '*.orig.tar.*' -o -name '*.orig-*.tar.*' -o -name '*.debian.tar.*' \) -delete
	find "$O/bau/$QUELLE" -mindepth 1 -maxdepth 1 -type d ! -name "$FASSUNG_DATEI" -exec rm -rf {} +
}

# ---------------- Fertige Ergebnisse aus der CI holen (GitHub Actions, ein Artefakt je Paket) ----------------
# Artefakt <quelle>_<fassung ohne epoche>, Inhalt wie der Ergebnisordner. Genommen wird das neueste nicht
# abgelaufene Artefakt dieses Namens aus einem Lauf auf main; sein Schluessel muss zum Rezept hier passen.
# Ist keins mehr da (Artefakte verfallen nach 90 Tagen): CI-Lauf anstossen oder lokal bauen.
holen() {   # holen <quelle> <trotzdem 0|1>
	lade_conf "$1"
	local K name z run art ck
	K=$(schluessel)
	name=${QUELLE}_$FASSUNG_DATEI
	z=$(cd "$R" && gh api -X GET "repos/{owner}/{repo}/actions/artifacts" -f name="$name" -f per_page=100 --jq \
		'[.artifacts[] | select(.expired | not) | select(.workflow_run.head_branch == "main")
		  | select(.workflow_run.repository_id != null and .workflow_run.head_repository_id == .workflow_run.repository_id)]
		  | sort_by(.created_at) | last | "\(.workflow_run.id) \(.id)"') \
		|| fehler "gh api: Artefakte nicht abfragbar (gh angemeldet, Remote auf GitHub?)"
	run=${z%% *} art=${z#* }
	[ -n "$run" ] && [ "$run" != null ] || fehler "$name: kein gueltiges Artefakt auf main (abgelaufen oder nie gebaut): CI-Lauf anstossen oder lokal bauen"
	mkdir -p "$O/ci/$name"
	find "$O/ci/$name" -mindepth 1 -delete
	(cd "$R" && gh run download "$run" -n "$name" -D "$O/ci/$name") || fehler "$name: Download aus Lauf $run fehlgeschlagen"
	ck=$(stand_wert schluessel "$O/ci/$name/STAND")
	if [ "$ck" != "$K" ]; then
		echo "$name: Schluessel in der CI $ck, Rezept hier $K (lokale Aenderungen, oder die CI hat diesen Stand noch nicht gebaut)" >&2
		[ "$2" = 1 ] || fehler "$name: Stand passt nicht zum Rezept (--trotzdem uebernimmt ihn dennoch)"
	fi
	log "$name: aus Lauf $run (Artefakt $art)"
	ins_repo "$O/ci/$name"
	find "$O/ci/$name" -delete
}

# Without this the build of a recipe with BAUT_AUF stops in a fresh $PAKETE_OUT.
build_deps() {   # build_deps <quelle>
	local q rc
	for q in $(reihenfolge $(baut_auf_alle "$1")); do
		if ( lade_conf "$q"; im_repo "$(schluessel)" ); then echo "$q: in the repo"; continue; fi
		# not "( holen ) || ( bau )": that would switch off set -e inside holen
		set +e; ( set -e; holen "$q" 0 ); rc=$?; set -e
		[ $rc = 0 ] || ( bau "$q" 0 )
	done
}

ccache_holen() {   # ccache_holen <quelle>: neuester Compiler-Cache aus der CI; ohne Artefakt bleibt der lokale
	local q=$1 z run t
	# Sicherheitsgrenze: nur Laeufe, deren Quell-Repository dieses ist (Push mit Schreibrecht). Ein Cache aus einem
	# Fork koennte jeder Objektdatei fremden Code unterschieben, ohne dass Quelle oder Patches es zeigen.
	z=$(cd "$R" && gh api -X GET "repos/{owner}/{repo}/actions/artifacts" -f name="ccache-$q" -f per_page=100 --jq \
		'[.artifacts[] | select(.expired | not)
		  | select(.workflow_run.repository_id != null and .workflow_run.head_repository_id == .workflow_run.repository_id)]
		  | sort_by(.created_at) | last | "\(.workflow_run.id)"') \
		|| fehler "gh api: Artefakte nicht abfragbar (gh angemeldet, Remote auf GitHub?)"
	run=$z
	if [ -z "$run" ] || [ "$run" = null ]; then echo "ccache-$q: kein Artefakt, Bau ohne Cache aus der CI"; return 0; fi
	t=$O/ccache/.neu-$q
	rm -rf "$t"; mkdir -p "$t"
	if ! (cd "$R" && gh run download "$run" -n "ccache-$q" -D "$t"); then
		rm -rf "$t"; echo "ccache-$q: Download aus Lauf $run fehlgeschlagen, Bau ohne Cache aus der CI"; return 0
	fi
	rm -rf "$O/ccache/$q"; mv "$t" "$O/ccache/$q"
	log "ccache-$q: aus Lauf $run ($(du -sh "$O/ccache/$q" | cut -f1))"
}

# ---------------- Debian-Fassungen abfragen (signierte Quellen-Indizes ueber apt) ----------------
apt_lauf() {   # apt_lauf <suite> <skript>: Container mit deb-src der Suite, Listen zwischengespeichert
	local s=$1; shift
	mkdir -p "$O/apt/$s" "$O/nachziehen"
	docker run --rm -i -e HUID="$(id -u)" -e HGID="$(id -g)" -v "$O/apt/$s:/var/lib/apt/lists" -v "$O/dl:/dl" \
		-v "$O/nachziehen:/nz" "$REPOIMG" sh -c "set -eu
rm -f /etc/apt/sources.list.d/*.sources
echo 'deb-src $APT_OPT$APT_BASIS $s main' > /etc/apt/sources.list
apt-get update -qq -o Acquire::Languages=none 2>&1 | grep -v '^W: ' >&2 || true
$*
chown -R \$HUID:\$HGID /var/lib/apt/lists /dl /nz 2>/dev/null || true"
}
debian_fassung() {   # debian_fassung <suite> <quelle...>: "<quelle> <hoechste fassung>"
	local s=$1; shift
	apt_lauf "$s" "for q in $*; do
max=-
for x in \$(apt-cache showsrc --only-source \$q 2>/dev/null | sed -n 's/^Version: //p'); do
	[ \$max = - ] || dpkg --compare-versions \$x gt \$max || continue; max=\$x
done
echo \"\$q \$max\"; done"
}

pruefen() {
	local qs="" q v rc=0
	for f in "$R"/*/paket.conf; do qs="$qs $(basename "$(dirname "$f")")"; done
	images
	printf '%-14s %-22s %-22s %s\n' QUELLE "UNSERE BASIS" "DEBIAN $SUITE" STAND
	while read -r q v; do
		lade_conf "$q"
		if [ "$PAKETIERUNG" = eigen ]; then
			if [ "$v" = - ]; then s="eigene Paketierung"; else s="eigene Paketierung; Debian hat jetzt $v (als Basis nehmen?)"; fi
		elif [ "$v" = - ]; then s="nicht in $SUITE"
		elif [ "$v" = "$DEBIAN" ]; then s=aktuell
		elif [ "$ART" = git ]; then s="Paketierung neuer: DEBIAN und DSC_SHA256 in $q/paket.conf von Hand heben"
		elif [ -n "$ENTFAELLT_AB" ] && dpkg --compare-versions "$v" ge "$ENTFAELLT_AB"; then
			s="ENTFAELLT: Debian hat $v (>= $ENTFAELLT_AB), Rezept $q entfernen"; rc=3
		elif dpkg --compare-versions "$v" gt "$DEBIAN"; then s="NEUER: ./bau.sh nachziehen $q"; rc=3
		else s="aelter in Debian"; fi
		# Git-Rezepte und Rezepte mit Upstream-Pfaden: Stand des Upstream-Zweigs (nur Meldung, kein rc 3)
		local ug=$GIT uz=$GIT_ZWEIG uc=$COMMIT kopf
		[ -z "$UPSTREAM_GIT" ] || { ug=$UPSTREAM_GIT uz=$UPSTREAM_ZWEIG uc=$UPSTREAM_COMMIT; }
		if [ -n "$ug" ]; then
			kopf=$(timeout 60 git ls-remote "$ug" "refs/heads/$uz" 2> /dev/null | cut -c1-40)
			if [ -z "$kopf" ]; then s="$s; $uz nicht abfragbar"
			elif [ "$kopf" = "$uc" ]; then s="$s; $uz unveraendert"
			else s="$s; $uz jetzt ${kopf:0:7} (Pin ${uc:0:7}): ./bau.sh anheben $q"; fi
		fi
		printf '%-14s %-22s %-22s %s\n' "$q" "${DEBIAN:--}" "$v" "$s"
	done < <(debian_fassung "$SUITE" $qs)
	return $rc
}

# ---------------- Git-Rezepte auf einen neuen Upstream-Stand heben ----------------
# Fassung aus der obersten CMakeLists.txt: PROJECT_VERSION, KF_VERSION, RELEASE_SERVICE_VERSION_MAJOR/MINOR/MICRO, VERSION
# oder project(... VERSION x)
cmake_fassung() {
	python3 -I -c 'import re,sys
t=sys.stdin.read()
def s(n):
    m=re.search(r"set\s*\(\s*"+n+r"\s+\"?([0-9][0-9.]*)\"?\s*\)",t)
    return m and m.group(1)
r=[s("RELEASE_SERVICE_VERSION_"+x) for x in ("MAJOR","MINOR","MICRO")]
m=re.search(r"project\s*\([^)]*\bVERSION\s+\"?([0-9][0-9.]*)",t,re.I)
v=s("PROJECT_VERSION") or s("KF_VERSION") or (all(r) and ".".join(r)) or s("VERSION") or (m and m.group(1))
if not v: sys.exit(1)
print(v)'
}
anheben_eins() {   # anheben_eins <quelle> [<commit>]: neuen Commit eintragen; rc 0 geaendert, 4 unveraendert
	lade_conf "$1"
	[ -n "$GIT$UPSTREAM_GIT" ] || fehler "$1 ist kein Git-Rezept und hat keine Upstream-Pfade"
	local c=${2:-} g=$O/git/$QUELLE.git d v
	if [ -n "$UPSTREAM_GIT" ]; then
		# Upstream-Pfade eines Debian-Rezepts: die Fassung bleibt <debian>+pd<n>, also neue REVISION
		[ -d "$g" ] || git init -q --bare "$g"
		if [ -z "$c" ]; then
			timeout 900 git -C "$g" fetch -q --depth 1 "$UPSTREAM_GIT" "refs/heads/$UPSTREAM_ZWEIG" \
				|| fehler "$QUELLE: $UPSTREAM_ZWEIG aus $UPSTREAM_GIT nicht ladbar"
			c=$(git -C "$g" rev-parse FETCH_HEAD)
		else
			git -C "$g" cat-file -e "$c^{commit}" 2> /dev/null || timeout 900 git -C "$g" fetch -q --depth 1 "$UPSTREAM_GIT" "$c" \
				|| fehler "$QUELLE: $c aus $UPSTREAM_GIT nicht ladbar (volle Commit-ID angeben)"
			c=$(git -C "$g" rev-parse "$c^{commit}")
		fi
		if [ "$c" = "$UPSTREAM_COMMIT" ]; then echo "$QUELLE: unveraendert ${c:0:7}"; return 4; fi
		d=$(TZ=UTC git -C "$g" log -1 --date=format-local:%Y%m%d --format=%cd "$c")
		sed -i -e "s|^UPSTREAM_COMMIT=.*|UPSTREAM_COMMIT=$c|" -e "s|^UPSTREAM_DATUM=.*|UPSTREAM_DATUM=$d|" \
			-e "s|^REVISION=.*|REVISION=$((REVISION + 1))|" "$R/$QUELLE/paket.conf"
		echo "$QUELLE: ${UPSTREAM_COMMIT:0:7} -> ${c:0:7} ($UPSTREAM_ZWEIG, $d), REVISION $((REVISION + 1))"
		return 0
	fi
	[ -d "$g" ] || git init -q --bare "$g"
	if [ -z "$c" ]; then
		timeout 900 git -C "$g" fetch -q --depth 1 "$GIT" "refs/heads/$GIT_ZWEIG" || fehler "$QUELLE: $GIT_ZWEIG aus $GIT nicht ladbar"
		c=$(git -C "$g" rev-parse FETCH_HEAD)
	else
		git -C "$g" cat-file -e "$c^{commit}" 2> /dev/null || timeout 900 git -C "$g" fetch -q --depth 1 "$GIT" "$c" \
			|| fehler "$QUELLE: $c aus $GIT nicht ladbar (volle Commit-ID angeben)"
		c=$(git -C "$g" rev-parse "$c^{commit}")
	fi
	if [ "$c" = "$COMMIT" ]; then echo "$QUELLE: unveraendert ${c:0:7}"; return 4; fi
	d=$(TZ=UTC git -C "$g" log -1 --date=format-local:%Y%m%d --format=%cd "$c")
	if [ "$PAKETIERUNG" = commit ]; then
		# native package: the version of the newest entry of debian/changelog in the commit
		v=$(git -C "$g" show "$c:debian/changelog" 2> /dev/null | sed -n '1s/^[^ ]* (\([^)]*\)).*/\1/p')
		v=${v#*:}
		[[ $v =~ ^[0-9][A-Za-z0-9.~]*$ ]] \
			|| fehler "$QUELLE: no version in debian/changelog of ${c:0:7}, set COMMIT, GIT_DATUM and GIT_FASSUNG by hand"
	else
		v=$(git -C "$g" show "$c:CMakeLists.txt" 2> /dev/null | cmake_fassung) \
			|| fehler "$QUELLE: Fassung nicht aus CMakeLists.txt lesbar, COMMIT, GIT_DATUM und GIT_FASSUNG von Hand setzen"
	fi
	sed -i -e "s|^COMMIT=.*|COMMIT=$c|" -e "s|^GIT_DATUM=.*|GIT_DATUM=$d|" -e "s|^GIT_FASSUNG=.*|GIT_FASSUNG=$v|" \
		-e "s|^REVISION=.*|REVISION=1|" "$R/$QUELLE/paket.conf"
	echo "$QUELLE: ${COMMIT:0:7} -> ${c:0:7} ($v, $d)"
}
anheben() {   # anheben <quelle...>|alle [<commit>]
	local qs= c= a q f geaendert=" " rc
	for a in "$@"; do
		case $a in alle) for f in "$R"/*/paket.conf; do
				q=$(basename "$(dirname "$f")"); ( lade_conf "$q"; [ -n "$GIT$UPSTREAM_GIT" ] && [ "$STATUS" = aktiv ] ) && qs="$qs $q"
			done ;;
			*) if [[ $a =~ ^[0-9a-f]{7,40}$ ]] && [ ! -d "$R/$a" ]; then c=$a; else qs="$qs $a"; fi ;;
		esac
	done
	[ -n "${qs// /}" ] || hilfe
	[ -z "$c" ] || [ "$(echo $qs | wc -w)" = 1 ] || fehler "ein <commit> nur zusammen mit genau einer Quelle"
	for q in $qs; do
		rc=0; ( anheben_eins "$q" $c ) || rc=$?
		case $rc in 0) geaendert="$geaendert$q " ;; 4) ;; *) exit $rc ;; esac
	done
	folgen "$geaendert"
}
# folgen " <quelle> ... ": Rezepte, die auf einer der geaenderten Quellen bauen und selbst nicht geaendert wurden,
# bekommen eine neue REVISION (neuer Schluessel bei gleicher Fassung; eine veroeffentlichte Fassung wird nicht ersetzt)
folgen() {
	local geaendert=$1 f q a
	for f in "$R"/*/paket.conf; do
		q=$(basename "$(dirname "$f")")
		case $geaendert in *" $q "*) continue ;; esac
		for a in $( (lade_conf "$q"; [ -z "$BAUT_AUF" ] || baut_auf_alle "$q") ); do
			case $geaendert in *" $a "*)
				( lade_conf "$q"; sed -i "s|^REVISION=.*|REVISION=$((REVISION + 1))|" "$R/$q/paket.conf"
				  echo "$q: REVISION $((REVISION + 1)) (baut auf $a)" )
				break ;;
			esac
		done
	done
}

# ---------------- Veraltete Abhaengigkeiten der veroeffentlichten Pakete ----------------
# veraltet [--ergebnis <ordner>] [<quelle...>]: Binaerpakete unserer Rezepte in der Registry gegen den aktuellen Stand
# der Suite (Spiegel bzw. SNAPSHOT, alle Komponenten) und der Registry pruefen (veraltet.py: nicht erfuellbare
# Abhaengigkeit, Uebergang einer Bibliothek in Debians Neubau derselben Grundfassung). Mit --ergebnis die .deb eines Baus (Ordner mit .deb,
# auch in Unterordnern) statt der Registry-Pakete gleichen Namens. Rueckgabe 3: ein Rezept braucht einen Neubau.
veraltet() {
	local e= qs= a t d
	while [ $# -gt 0 ]; do
		case $1 in --ergebnis) e=$2; shift ;; -*) fehler "unbekannte Option $1" ;; *) qs="$qs $1" ;; esac
		shift
	done
	[ -n "${qs// /}" ] || qs=$(alle_pakete alle | tr '\n' ' ')
	local reg=${REGISTRY:-https://codeberg.org/api/packages/tuxling/debian} suite=${REG_SUITE:-testing}
	local V=$O/veraltet
	rm -rf "$V"; mkdir -p "$V"
	for t in "$ARCH" all; do
		# alle Komponenten, die ein Telefon eingetragen hat: Pakete duerfen von non-free abhaengen (libfdk-aac2t64)
		for k in main contrib non-free non-free-firmware; do
			hole "$APT_BASIS/dists/$SUITE/$k/binary-$t/Packages.xz" "$V/debian-$k-$t.xz" \
				|| fehler "Paketindex $SUITE/$k/$t nicht ladbar"
			{ xz -dc "$V/debian-$k-$t.xz"; echo; } >> "$V/debian-$t"
			rm -f "$V/debian-$k-$t.xz"
		done
		timeout 300 curl -fsSL -o "$V/registry-$t" "$reg/dists/$suite/main/binary-$t/Packages" \
			|| fehler "Paketindex der Registry ($suite/$t) nicht ladbar"
	done
	if [ -n "$e" ]; then
		mkdir -p "$V/ergebnis"
		find "$e" -name '*.deb' ! -name '*-dbgsym_*' -exec cp {} "$V/ergebnis/" \;
		[ -n "$(ls "$V/ergebnis")" ] || fehler "keine .deb unter $e"
	fi
	ARCH=$ARCH EIGEN="$(alle_pakete alle | tr '\n' ' ')" python3 -I "$M/veraltet.py" "$V" $qs
}
# neubau <quelle...>: neue REVISION, damit das Rezept gegen den aktuellen Stand der Suite neu gebaut und
# veroeffentlicht wird (Abhaengigkeiten aus veraltet); Rezepte, die darauf bauen, ebenso
neubau() {
	local q geaendert=" "
	for q in "$@"; do
		( lade_conf "$q"; sed -i "s|^REVISION=.*|REVISION=$((REVISION + 1))|" "$R/$q/paket.conf"
		  echo "$q: REVISION $((REVISION + 1)) (Neubau)" )
		geaendert="$geaendert$q "
	done
	folgen "$geaendert"
}

nachziehen() {   # nachziehen <quelle> [<fassung>] [--suite <s>] [--uebernehmen]
	local q=$1 ziel= s=$SUITE ueb=0
	shift
	while [ $# -gt 0 ]; do
		case $1 in --suite) s=$2; shift ;; --uebernehmen) ueb=1 ;; -*) fehler "unbekannte Option $1" ;; *) ziel=$1 ;; esac
		shift
	done
	lade_conf "$q"
	[ "$ART" = debian ] || fehler "$q ist ein Git-Rezept: DEBIAN und DSC_SHA256 (Paketierungsbasis) von Hand heben"
	images
	[ -n "$ziel" ] || ziel=$(debian_fassung "$s" "$q" | awk '{print $2}')
	[ -n "$ziel" ] && [ "$ziel" != - ] || fehler "$q nicht in Debian $s"
	log "$q: Basis $DEBIAN -> Debian $ziel ($s)"
	[ "$ziel" != "$DEBIAN" ] || { echo "schon auf $ziel"; return 0; }
	local oe=${ziel#*:}
	mkdir -p "$O/dl/$q/$oe"
	# apt-get source prueft die Kette Release-Signatur (debian-archive-keyring) -> Sources -> Dateien der .dsc
	apt_lauf "$s" "cd /dl/$q/$oe && apt-get source --download-only -qq -o APT::Sandbox::User=root '$q=$ziel'" \
		|| fehler "$q $ziel ueber apt nicht ladbar (aeltere Fassung? dann <fassung> und DSC_SHA256 von Hand)"
	local neu_sum
	neu_sum=$(sha256sum < "$O/dl/$q/$oe/${q}_$oe.dsc" | cut -d' ' -f1)
	local N=$O/nachziehen/$q/$oe W
	rm -rf "$N"; mkdir -p "$N/out" "$N/dateien"
	[ -z "$UPSTREAM_GIT" ] || upstream_holen "$N/dateien"
	dateien_kopieren "$N/dateien"
	local rc=0
	docker run --rm -e QUELLE -e DEBIAN="$ziel" -e FASSUNG="$ziel+${VERSION_TAG}1" -e MODUS=nachziehen \
		-e DATEIEN_KOPF -e HUID="$(id -u)" -e HGID="$(id -g)" \
		-v "$R:/pakete:ro" -v "$R/$q:/rezept:ro" -v "$O/dl/$q/$oe:/dl:ro" -v "$N/dateien:/dateien:ro" -v "$N/out:/out" \
		"$REPOIMG" sh /pakete/bau-innen.sh > "$N/lauf.log" 2>&1 || rc=$?
	echo "--- Patches auf $q $ziel:"
	cat "$N/out/patches.txt" 2>/dev/null || { tail -20 "$N/lauf.log"; fehler "Probe fehlgeschlagen ($N/lauf.log)"; }
	if [ $rc != 0 ] || [ "$(cat "$N/out/patches.status")" != ok ]; then
		echo "KONFLIKT: Patches von Hand anpassen. Fehlschlaege und .rej-Inhalt: $N/out/konflikte/" >&2
		return 3
	fi
	# Vergleich mit dem Repo-Stand: unveraendert / aufgefrischt / entfaellt
	local p n
	for p in "$R/$q"/patches/*.patch; do
		[ -f "$p" ] || continue
		n=$(basename "$p")
		if [ ! -f "$N/out/patches-neu/$n" ]; then echo "  $n: entfaellt"
		elif cmp -s "$p" "$N/out/patches-neu/$n"; then echo "  $n: unveraendert"
		else echo "  $n: aufgefrischt ($N/out/patches-neu/$n)"; fi
	done
	[ -n "$(ls "$N"/out/patches-neu/ 2>/dev/null)" ] || [ -n "$(dateien)" ] || [ -n "$UPSTREAM_GIT" ] \
		|| echo "HINWEIS: keine Patches mehr noetig, das Paket kann entfallen (Debian-Fassung nehmen)"
	if [ $ueb = 1 ]; then
		for p in "$R/$q"/patches/*.patch; do
			[ -f "$p" ] || continue
			n=$(basename "$p")
			if [ -f "$N/out/patches-neu/$n" ]; then cp "$N/out/patches-neu/$n" "$p"; else git -C "$R" rm -q "$p" 2>/dev/null || rm -f "$p"; fi
		done
		sed -i -e "s|^DEBIAN=.*|DEBIAN=$ziel|" -e "s|^DSC_SHA256=.*|DSC_SHA256=$neu_sum|" -e "s|^REVISION=.*|REVISION=1|" "$R/$q/paket.conf"
		echo "uebernommen in $R/$q (pruefen mit git -C $R diff, dann ./bau.sh bau $q)"
	else
		rm -rf "$O/dl/$q/$oe"
		echo "trocken: nichts geaendert. Uebernehmen mit: ./bau.sh nachziehen $q $ziel --suite $s --uebernehmen"
		echo "  (DEBIAN=$ziel DSC_SHA256=$neu_sum REVISION=1)"
	fi
}

# refresh <quelle>: the patches of a recipe with upstream paths against its current pin, on the same Debian version.
# Only patches that need fuzz are rewritten; an offset is fine for the build, which itself stays without fuzz.
refresh() {
	lade_conf "$1"
	[ "$ART" = debian ] && [ -n "$UPSTREAM_GIT" ] || fehler "$1 has no upstream paths (UPSTREAM_GIT)"
	images
	quelle_holen
	local N=$O/refresh/$QUELLE rc=0 n fuzzy
	rm -rf "$N"; mkdir -p "$N/out" "$N/dateien"
	upstream_holen "$N/dateien"
	dateien_kopieren "$N/dateien"
	docker run --rm -e QUELLE -e DEBIAN -e FASSUNG -e MODUS=nachziehen -e DATEIEN_KOPF -e HUID="$(id -u)" -e HGID="$(id -g)" \
		-v "$M:/pakete:ro" -v "$R/$QUELLE:/rezept:ro" -v "$D:/dl:ro" -v "$N/dateien:/dateien:ro" -v "$N/out:/out" \
		"$REPOIMG" sh /pakete/bau-innen.sh > "$N/lauf.log" 2>&1 || rc=$?
	[ -s "$N/out/patches.txt" ] || { tail -20 "$N/lauf.log"; fehler "$QUELLE: refresh failed ($N/lauf.log)"; }
	if grep -qE '^[^ ]+ (konflikt|enthalten)' "$N/out/patches.txt"; then
		cat "$N/out/patches.txt"
		echo "$QUELLE: patches not refreshed, adapt them by hand"
		return 3
	fi
	[ $rc = 0 ] || { tail -20 "$N/lauf.log"; fehler "$QUELLE: refresh failed ($N/lauf.log)"; }
	fuzzy=$(sed -n 's|^[^ ]*/\([^ /]*\) unschaerfe.*|\1|p' "$N/out/patches.txt")
	[ -n "$fuzzy" ] || { echo "$QUELLE: no patch needs a refresh"; return 0; }
	for n in $fuzzy; do
		cp "$N/out/patches-neu/$n" "$R/$QUELLE/patches/$n"
		echo "refreshed: $n"
	done
}

anlegen() {   # anlegen <quelle> [<fassung>]: Rezept-Geruest mit Fassung und .dsc-Pruefsumme aus den signierten Quellen
	local q=$1 ziel=${2:-}
	[ ! -e "$R/$q/paket.conf" ] || fehler "$R/$q/paket.conf gibt es schon"
	images
	[ -n "$ziel" ] || ziel=$(debian_fassung "$SUITE" "$q" | awk '{print $2}')
	[ -n "$ziel" ] && [ "$ziel" != - ] || fehler "$q nicht in Debian $SUITE"
	local oe=${ziel#*:}
	mkdir -p "$O/dl/$q/$oe"
	apt_lauf "$SUITE" "cd /dl/$q/$oe && apt-get source --download-only -qq -o APT::Sandbox::User=root '$q=$ziel'" || fehler "$q $ziel nicht ladbar"
	mkdir -p "$R/$q/patches"
	printf '%s\n' "# $q: was die Patches aendern und warum (eine bis drei Zeilen)" "QUELLE=$q" "DEBIAN=$ziel" \
		"DSC_SHA256=$(sha256sum < "$O/dl/$q/$oe/${q}_$oe.dsc" | cut -d' ' -f1)" REVISION=1 STATUS=aktiv 'IMAGE=""' IMAGE_AN=0 \
		'CHANGELOG=""' > "$R/$q/paket.conf"
	echo "angelegt: $R/$q/paket.conf (Patches im DEP-3-Format nach $R/$q/patches/, Dateien nach $R/$q/dateien/)"
}

liste() {
	local f st
	printf '%-14s %-26s %-7s %-6s %s\n' QUELLE FASSUNG STATUS IMAGE "REPO (Schluessel)"
	for f in "$R"/*/paket.conf; do
		lade_conf "$(basename "$(dirname "$f")")"
		st=$(stand_wert fassung "$O/repo/stand/$QUELLE")
		[ -z "$st" ] && st="nicht gebaut" || st="$st ($(stand_wert schluessel "$O/repo/stand/$QUELLE"))"
		printf '%-14s %-26s %-7s %-6s %s\n' "$QUELLE" "$FASSUNG" "$STATUS" "$IMAGE_AN" "$st"
	done
}

hilfe() { sed -n '2,/^set -euo/p' "$0" | sed -e '$d' -e 's/^# \{0,1\}//'; exit 2; }
waehle() {   # waehle <argumente...>: Paketnamen aus Namen, alle und image; setzt qs und opt
	local a
	qs= opt=
	for a in "$@"; do
		case $a in alle|image) qs="$qs $(alle_pakete "$a" | tr '\n' ' ')" ;; -*) opt="$opt $a" ;; *) qs="$qs $a" ;; esac
	done
}
CMD=${1:-}
[ $# -gt 0 ] && shift
case "$CMD" in
	bau)
		waehle "$@"
		neu=0
		for a in $opt; do case $a in --neu) neu=1 ;; *) fehler "unbekannte Option $a" ;; esac; done
		[ -n "${qs// /}" ] || { [ "$*" = image ] || [ "$*" = alle ] || hilfe; echo "keine Pakete fuer $*"; exit 0; }
		images
		for q in $(reihenfolge $qs); do ( bau "$q" "$neu" ); done
		;;
	holen)
		waehle "$@"
		trotzdem=0
		for a in $opt; do case $a in --trotzdem) trotzdem=1 ;; *) fehler "unbekannte Option $a" ;; esac; done
		[ -n "${qs// /}" ] || hilfe
		command -v gh > /dev/null || fehler "holen braucht die GitHub-CLI gh (angemeldet)"
		images
		for q in $qs; do ( holen "$q" "$trotzdem" ); done
		;;
	build-deps)
		[ $# = 1 ] || hilfe
		command -v gh > /dev/null || fehler "build-deps braucht die GitHub-CLI gh (angemeldet)"
		lade_conf "$1"
		images
		build_deps "$QUELLE"
		;;
	ccache)
		[ $# = 1 ] || hilfe
		command -v gh > /dev/null || fehler "ccache braucht die GitHub-CLI gh (angemeldet)"
		lade_conf "$1"
		ccache_holen "$QUELLE"
		;;
	einlegen)
		[ $# -ge 1 ] || hilfe
		images
		for d in "$@"; do ( ins_repo "$d" ); done
		;;
	pruefen) pruefen ;;
	nachziehen) [ $# -ge 1 ] || hilfe; nachziehen "$@" ;;
	anheben) [ $# -ge 1 ] || hilfe; anheben "$@" ;;
	refresh) [ $# = 1 ] || hilfe; refresh "$1" ;;
	veraltet) veraltet "$@" ;;
	neubau) [ $# -ge 1 ] || hilfe; for q in "$@"; do lade_conf "$q"; done; neubau "$@" ;;
	liste) liste ;;
	anlegen) [ $# -ge 1 ] || hilfe; anlegen "$@" ;;
	namen) [ $# = 1 ] || hilfe; alle_pakete "$1" ;;
	schluessel) lade_conf "${1:?quelle}"; schluessel_teile; echo "fassung=$FASSUNG"; echo "schluessel=$(schluessel)" ;;
	source)
		lade_conf "${1:?quelle}"
		if [ "$ART" = debian ]; then
			quelle_holen >&2
			ls "$O/dl/$QUELLE/$OHNE_EPOCHE/${QUELLE}_"*.orig.tar.?z* | grep -v '\.asc$'
		else
			mkdir -p "$O/dl/$QUELLE/$FASSUNG_DATEI"
			f=$O/dl/$QUELLE/$FASSUNG_DATEI/${QUELLE}_$UPSTREAM_FASSUNG.orig.tar.xz
			[ -f "$f" ] || git_holen "${f%/*}" >&2
			echo "$f"
		fi
		;;
	*) hilfe ;;
esac
exit
}

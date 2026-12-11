#!/bin/sh
# Laeuft im Container pocket-debs-bau-<suite>-<arch> als root (Aufruf durch bau.sh, nicht direkt).
# Git-Rezept: Upstream-Quelltext eines festen Commits (/orig, von bau.sh mit git archive erzeugt) mit der Paketierung
# (debian/) des Debian-Quellpakets DEBIAN. Ohne /orig (NATIV_FASSUNG) wird das Debian-Quellpaket selbst unter der
# eigenen Fassung gebaut. PAKETIERUNG=eigen: kein Debian-Quellpaket, die Paketierung kommt aus /rezept/debian/ (fuer
# Software, die Debian nicht hat); Schritte 1 und 2 und der Vergleich mit Debian entfallen. PAKETIERUNG=commit
# (NATIVE_TO_QUILT): a native package whose packaging is debian/ of the commit (/orig/*.packaging.tar), built in
# source format 3.0 (quilt); /dl holds the Debian source package DEBIAN only if the recipe names one to compare with. Ein Release-Rezept
# (RELEASE_FASSUNG) ist eine eigene Paketierung, deren /orig die Dateien eines Releases statt eines Commits enthaelt.
# Ablauf:
#   1. Debian-Patches, die auf diesem Stand entfallen, aus debian/patches/series nehmen (DEBIAN_PATCHES_AUS)
#   2. Aenderungen an der Paketierung anwenden (<quelle>/debian-patches/*.patch, auf debian/, ohne Unschaerfe)
#   3. die uebrigen Debian-Patches anwenden (ohne Unschaerfe; was nicht passt, ist ein Fehler)
#   4. eigene Dateien und Patches wie bei bau-innen.sh (debian/patches/<PATCH_ORDNER>/)
#   5. Changelog-Eintrag, Bau, Vergleich jedes Binaerpakets mit Debians Paket der Basisfassung
#   /rezept   <quelle>/ (nur lesend): paket.conf, debian-patches/, patches/, bei eigener Paketierung debian/
#   /dl       Debian-Quellpaket der Basisfassung (.dsc und die Dateien daraus, nur lesend; leer bei eigener Paketierung)
#   /orig     <quelle>_<upstream>.orig.tar.xz des Commits (leer bei NATIV_FASSUNG)
#   /dateien  zusaetzliche Dateien (<quelle>/dateien/), als Baum unter ihrem Pfad in der Quelle
#   /eigen    eigenes APT-Repository (nur mit BAUT_AUF): Pakete frueherer Stufen als Bauabhaengigkeit
#   /out      Ergebnisse: Pakete, .dsc/.orig.tar/.debian.tar/.changes/.buildinfo, log/, patches.txt
#   /ccache   Compiler-Cache dieses Pakets (optional)
# Umgebung: QUELLE DEBIAN FASSUNG GIT COMMIT GIT_FASSUNG DEBIAN_PATCHES_AUS OPTIONEN PROFILE BAUART MAINTAINER DATUM
#           SUITE APT_QUELLE (eine oder mehrere sources.list-Zeilen) CHANGELOG DATEIEN_KOPF FEHLT_ERLAUBT
#           FEHLT_ERLAUBT_ALLE (fuer alle Rezepte des Repos, aus pakete.conf) BAUT_AUF_ALLE REPO_COMPONENT
#           REPO_ORIGIN PATCH_ORDNER HUID HGID CCACHE_MAXSIZE PAKETIERUNG (debian oder eigen) RELEASE_FASSUNG
# Vergleich: Dateilisten (ohne usr/share/doc) und Namen in Depends/Pre-Depends/Recommends jedes Binaerpakets, das die
# Basisfassung in Debian fuer diese Architektur hat (ein wegen neuer SONAME umbenanntes Bibliothekspaket mit seinem
# alten Namen). Die Upstream-Fassungen (Debian und unsere) werden in Dateinamen
# durch @V@ ersetzt (libfoo.so.6.7.4 und libfoo.so.6.8.80 gelten als gleich). Ein Paket, das Debian baut und wir
# nicht, zaehlt als fehlende Datei "Paket <name>". Fehlendes ist ein Fehler, ausser es passt auf FEHLT_ERLAUBT oder
# FEHLT_ERLAUBT_ALLE (erweiterte regulaere Ausdruecke); Neues wird nur vermerkt.
set -eu
trap 'chown -R "$HUID:$HGID" /out /ccache 2>/dev/null || true' EXIT
export DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8
L=/out/log
mkdir -p $L
fehler() { echo "FEHLER: $*" >&2; exit 1; }
Z=${PATCH_ORDNER:-pocket-debs}

if [ -n "${APT_QUELLE:-}" ]; then
	rm -f /etc/apt/sources.list.d/debian.sources
	printf '%s\n' "$APT_QUELLE" > /etc/apt/sources.list
fi

B=/build
mkdir -p $B
cd $B
EIGEN=0
[ "${PAKETIERUNG:-debian}" != eigen ] || EIGEN=1
if [ "${PAKETIERUNG:-debian}" = commit ]; then
	# packaging of the commit: native format becomes 3.0 (quilt), so that our patches go to debian/patches/
	P=$(ls /orig/*.packaging.tar 2>/dev/null || true)
	[ -n "$P" ] || fehler "packaging of the commit: /orig/*.packaging.tar missing"
	mkdir debian-quelle
	tar -xf "$P" -C debian-quelle --no-same-owner
	[ -f debian-quelle/debian/control ] || fehler "packaging of the commit: no debian/control"
	mkdir -p debian-quelle/debian/source
	echo "3.0 (quilt)" > debian-quelle/debian/source/format
	DSC=
	if [ -n "$(ls /dl)" ]; then
		cp /dl/* $B/
		DSC=$(ls $B/*.dsc)
		[ "$(echo "$DSC" | wc -l)" = 1 ] || fehler "genau eine .dsc in /dl erwartet"
	fi
elif [ $EIGEN = 1 ]; then
	# eigene Paketierung: debian/ aus dem Rezept, kein Debian-Quellpaket
	[ -z "$(ls /dl)" ] || fehler "eigene Paketierung: /dl muss leer sein"
	[ -z "$DEBIAN_PATCHES_AUS" ] && [ -z "$(ls /rezept/debian-patches 2>/dev/null)" ] \
		|| fehler "eigene Paketierung: DEBIAN_PATCHES_AUS und debian-patches/ gibt es nur mit DEBIAN"
	DSC=
	mkdir debian-quelle
	cp -a /rezept/debian debian-quelle/debian
else
	cp /dl/* $B/
	DSC=$(ls $B/*.dsc)
	[ "$(echo "$DSC" | wc -l)" = 1 ] || fehler "genau eine .dsc in /dl erwartet"
	dpkg-source --no-check -x "$DSC" debian-quelle > $L/dpkg-source-x.log 2>&1 || { cat $L/dpkg-source-x.log; fehler "dpkg-source -x"; }
fi
FORMAT=$(cat debian-quelle/debian/source/format 2>/dev/null || echo "1.0")
ORIG=$(ls /orig/*.orig.tar.* 2>/dev/null || true)
[ "${PAKETIERUNG:-debian}" = debian ] || [ -n "$ORIG" ] || fehler "eigene Paketierung braucht den Upstream-Quelltext (GIT und COMMIT, oder RELEASE_FASSUNG)"
if [ -n "$ORIG" ]; then
	[ "$FORMAT" = "3.0 (quilt)" ] || fehler "Quellformat $FORMAT der Paketierung: mit Upstream-Quelltext nur 3.0 (quilt)"
	cp "$ORIG" $B/
	mkdir src
	tar -xf "$ORIG" -C src --strip-components=1 --no-same-owner
	[ ! -e src/debian ] || fehler "der Upstream-Quelltext bringt schon debian/ mit"
	cp -a debian-quelle/debian src/debian
	rm -rf debian-quelle
else
	mv debian-quelle src
fi
cd src

export QUILT_PATCHES=debian/patches QUILT_PC=.pc
: > /out/patches.txt
serie() { [ -f debian/patches/series ] && sed -e 's/#.*//' -e 's/[[:space:]].*//' -e '/^$/d' debian/patches/series || true; }

# 1. Debian-Patches, die auf diesem Stand entfallen
for p in $DEBIAN_PATCHES_AUS; do
	serie | grep -qxF "$p" || fehler "DEBIAN_PATCHES_AUS: $p steht nicht in debian/patches/series von $DEBIAN"
	awk -v p="$p" '{ x = $0; sub(/#.*/, "", x); split(x, f, /[[:space:]]+/); if (f[1] != p && !(f[1] == "" && f[2] == p)) print }' \
		debian/patches/series > $B/series.neu
	mv $B/series.neu debian/patches/series
	rm -f "debian/patches/$p"
	echo "debian/patches/$p entfernt (DEBIAN_PATCHES_AUS)" >> /out/patches.txt
done

# 2. Aenderungen an der Paketierung
for p in /rezept/debian-patches/*.patch; do
	[ -f "$p" ] || continue
	patch -p1 --fuzz=0 -s --no-backup-if-mismatch < "$p" || fehler "debian-patches/$(basename "$p") passt nicht auf die Paketierung von $DEBIAN"
	echo "debian-patches/$(basename "$p") ok" >> /out/patches.txt
done

# 3. die uebrigen Debian-Patches (bei Upstream-Quelltext sind sie noch nicht angewendet)
STATUS=ok
if [ -n "$ORIG" ] && [ -n "$(serie)" ]; then
	for n in $(serie); do
		if quilt push --fuzz=0 > $L/quilt-debian.log 2>&1; then
			if grep -q offset $L/quilt-debian.log; then echo "debian/patches/$n versatz" >> /out/patches.txt
			else echo "debian/patches/$n ok" >> /out/patches.txt; fi
			continue
		fi
		if patch -p1 -R --dry-run -s -f < "debian/patches/$n" > /dev/null 2>&1; then
			echo "debian/patches/$n enthalten (steckt schon im Quelltext: in DEBIAN_PATCHES_AUS aufnehmen)" >> /out/patches.txt
		else
			echo "debian/patches/$n konflikt (anpassen per debian-patches/ oder in DEBIAN_PATCHES_AUS aufnehmen)" >> /out/patches.txt
			mkdir -p /out/konflikte
			patch -p1 -f --dry-run < "debian/patches/$n" > /out/konflikte/$n.txt 2>&1 || true
		fi
		STATUS=fehler
		break
	done
fi

# 4. zusaetzliche Dateien und eigene Patches (wie bau-innen.sh)
if [ $STATUS = ok ] && [ "$FORMAT" = "3.0 (quilt)" ]; then
	mkdir -p debian/patches/$Z
	touch debian/patches/series
	if [ -n "$(find /dateien -type f 2>/dev/null | head -1)" ]; then
		P=$Z/0000-$Z-files.patch
		quilt new $P > /dev/null
		(cd /dateien && find . -type f | sort) | while read -r f; do
			f=${f#./}
			quilt add "$f" > /dev/null
			mkdir -p "$(dirname "$f")"
			cp "/dateien/$f" "$f"
		done
		printf '%s\n' "$DATEIEN_KOPF" | quilt header -r > /dev/null
		quilt refresh -p ab --no-timestamps --no-index > /dev/null
		echo "$P ok (erzeugt aus dateien/)" >> /out/patches.txt
	fi
	for p in /rezept/patches/*.patch; do
		[ -f "$p" ] || continue
		n=$Z/$(basename "$p")
		cp "$p" debian/patches/$n
		echo "$n" >> debian/patches/series
		if quilt push --fuzz=0 > $L/quilt-$(basename "$p").log 2>&1; then
			if grep -q offset $L/quilt-$(basename "$p").log; then echo "$n versatz" >> /out/patches.txt; else echo "$n ok" >> /out/patches.txt; fi
		else
			echo "$n konflikt" >> /out/patches.txt
			mkdir -p /out/konflikte
			patch -p1 -f --dry-run < "debian/patches/$n" > /out/konflikte/$(basename "$p").txt 2>&1 || true
			STATUS=fehler
			break
		fi
	done
	rmdir debian/patches/$Z 2>/dev/null || true
elif [ -n "$(ls /rezept/patches/*.patch 2>/dev/null; find /dateien -type f 2>/dev/null)" ]; then
	fehler "Quellformat $FORMAT: patches/ und dateien/ gehen nur mit 3.0 (quilt)"
fi
# Uebersetzungen: Release-Tarballs bringen po/ (gettext) bzw. poqm/ (Qt) mit, ein Git-Stand nicht immer. Fehlt
# beides, nimmt der Bau die Uebersetzungen aus debian/*.install (sonst bricht dh_install ab) und der Vergleich
# erwartet sie nicht.
OHNE_PO=0
if [ -n "$ORIG" ] && [ -z "${RELEASE_FASSUNG:-}" ] && [ ! -d po ] && [ ! -d poqm ]; then
	OHNE_PO=1
	for f in debian/*.install; do
		[ -f "$f" ] || continue
		grep -qE '^[[:space:]]*usr/share/locale(/|[[:space:]]|$)' "$f" || continue
		sed -i -E '/^[[:space:]]*usr\/share\/locale(\/|[[:space:]]|$)/d' "$f"
		echo "$f: Uebersetzungen entfernt (kein po/ oder poqm/ im Git-Stand)" >> /out/patches.txt
	done
fi
cat /out/patches.txt
[ $STATUS = ok ] || fehler "Patches lassen sich nicht sauber anwenden (siehe oben und /out/konflikte)"

# 5. Changelog-Eintrag unserer Fassung (Datum kommt von bau.sh: Commit-Zeit des Rezepts); eine eigene Paketierung
# braucht keinen debian/changelog, der Eintrag ist dann der einzige
{
	printf '%s (%s) %s; urgency=medium\n\n' "$QUELLE" "$FASSUNG" "$SUITE"
	if [ $EIGEN = 1 ] && [ -n "${RELEASE_FASSUNG:-}" ]; then
		printf '  * %s build of the files of release %s, own packaging.\n' "$Z" "$RELEASE_FASSUNG"
	elif [ $EIGEN = 1 ]; then
		printf '  * %s build of %s at commit %s (%s), own packaging.\n' "$Z" "$GIT" "$COMMIT" "$GIT_FASSUNG"
	elif [ "${PAKETIERUNG:-debian}" = commit ]; then
		printf '  * %s build of %s at commit %s (%s), packaging of the commit in source format 3.0 (quilt).\n' \
			"$Z" "$GIT" "$COMMIT" "$GIT_FASSUNG"
	elif [ -n "$ORIG" ]; then
		printf '  * %s build of %s at commit %s (%s), packaging of Debian %s.\n' "$Z" "$GIT" "$COMMIT" "$GIT_FASSUNG" "$DEBIAN"
	else
		printf '  * %s build of Debian %s.\n' "$Z" "$DEBIAN"
	fi
	printf '%s\n' "$CHANGELOG" | sed -e '/^[[:space:]]*$/d' -e 's/^/  * /'
	for p in $DEBIAN_PATCHES_AUS; do printf '  * debian/patches/%s dropped.\n' "$p"; done
	[ $OHNE_PO = 0 ] || printf '  * No translations: the git tree has no po/ or poqm/.\n'
	for p in /rezept/debian-patches/*.patch; do [ -f "$p" ] && printf '  * packaging: %s\n' "$(basename "$p")"; done
	for p in $(sed -n "s|^$Z/||p" debian/patches/series 2>/dev/null); do printf '  * debian/patches/%s/%s\n' "$Z" "$p"; done
	printf '\n -- %s  %s\n' "$MAINTAINER" "$DATUM"
	[ ! -f debian/changelog ] || { echo; cat debian/changelog; }
} > $B/changelog.neu
mv $B/changelog.neu debian/changelog
dpkg-parsechangelog -S Version | grep -qxF "$FASSUNG" || fehler "Fassung im Changelog"

# eigene Pakete im Repo (Paket und Fassung), um die Bauumgebung darauf zu pruefen. apt nimmt aus dem eigenen Repo
# nur die Pakete der Quellen aus BAUT_AUF (Vorrang 990), alles andere dort nur, wenn Debian es nicht hat (100).
: > $B/eigen.txt
if [ -d /eigen/dists ]; then
	printf 'Package: *\nPin: release o=%s\nPin-Priority: 100\n' "$REPO_ORIGIN" > /etc/apt/preferences.d/eigen
	for q in $BAUT_AUF_ALLE; do
		printf '\nPackage: src:%s\nPin: release o=%s\nPin-Priority: 990\n' "$q" "$REPO_ORIGIN" >> /etc/apt/preferences.d/eigen
	done
	ARCH=$(dpkg --print-architecture)
	for f in /eigen/dists/$SUITE/$REPO_COMPONENT/binary-$ARCH/Packages /eigen/dists/$SUITE/$REPO_COMPONENT/binary-all/Packages; do
		[ -f "$f" ] && awk '/^Package:/ {p = $2} /^Version:/ {print p, $2}' "$f" >> $B/eigen.txt
	done
fi
apt-get update -qq > $L/apt.log 2>&1 || { tail -20 $L/apt.log; fehler "apt-get update"; }
PROF=$(echo $PROFILE | tr ' ' ,)
case "$BAUART" in *all*) NUR= ;; *) NUR=--arch-only ;; esac
apt-get build-dep -y $NUR --no-install-recommends ${PROF:+-P $PROF} ./ >> $L/apt.log 2>&1 \
	|| { tail -40 $L/apt.log; fehler "Bauabhaengigkeiten"; }
dpkg-query -W -f '${Package} ${Version} ${Architecture} ${source:Package}\n' > $L/bauumgebung.txt
# Aus dem eigenen Repo darf nur kommen, was zu BAUT_AUF gehoert (sonst haengt das Ergebnis an etwas, das nicht im
# Schluessel steht)
fremd=$(awk 'NR == FNR {e[$1 " " $2] = 1; next} ($1 " " $2) in e {print $4}' $B/eigen.txt $L/bauumgebung.txt | sort -u \
	| while read -r q; do case " $BAUT_AUF_ALLE " in *" $q "*) ;; *) echo "$q" ;; esac; done)
[ -z "$fremd" ] || fehler "Bauabhaengigkeiten aus dem eigenen Repo ohne BAUT_AUF: $(echo $fremd)"
awk 'NR == FNR {e[$1 " " $2] = 1; next} ($1 " " $2) in e {print "  aus dem eigenen Repo: " $1 " " $2}' $B/eigen.txt $L/bauumgebung.txt

export DEB_BUILD_OPTIONS="$OPTIONEN noautodbgsym parallel=$(nproc)"
[ -z "$PROFILE" ] || export DEB_BUILD_PROFILES="$PROFILE"
if [ -d /ccache ] && command -v ccache > /dev/null; then
	export PATH=/usr/lib/ccache:$PATH CCACHE_DIR=/ccache CCACHE_MAXSIZE=${CCACHE_MAXSIZE:-2G}
	ccache -z > /dev/null
fi
# Die symbols-Dateien von Debian beschreiben die ABI einer Release; ein Entwicklungsstand haelt sie nicht ein (interne
# Symbole entfallen). dpkg-gensymbols bricht deshalb nicht ab, der Vergleich nennt die entfallenen Symbole je Paket.
export DPKG_GENSYMBOLS_CHECK_LEVEL=0
dpkg-buildpackage --build=$BAUART -sa -us -uc > $L/build.log 2>&1 || { tail -80 $L/build.log; fehler "dpkg-buildpackage"; }
[ -z "${CCACHE_DIR:-}" ] || { ccache -s > $L/ccache.txt; cat $L/ccache.txt; }
cd $B

# 6. Vergleich mit Debians Paketen der Basisfassung (eigene Paketierung: keine Debian-Pakete, vergleich.txt nennt die
# Dateien jedes Pakets)
namen() { dpkg-deb -f "$1" Depends Pre-Depends Recommends | sed 's/^[A-Za-z-]*: //; s/([^)]*)//g; s/:any//g' \
	| tr ',|' '\n\n' | tr -d ' ' | sed '/^$/d' | sort -u; }
ersetze() { printf '%s' "$1" | sed 's/[.[\*^$/]/\\&/g'; }
DUP=$(echo "${DEBIAN#*:}" | sed 's/-[^-]*$//')
SED=
[ -z "$DUP" ] || SED="s/$(ersetze "$DUP")/@V@/g"
[ -z "${GIT_FASSUNG:-}" ] || SED="${SED:+$SED; }s/$(ersetze "$GIT_FASSUNG")/@V@/g"
dateien() { dpkg-deb --fsys-tarfile "$1" | tar -t | sed 's|^\./||; \|^usr/share/doc/|d; \|/$|d' | sed "$SED" | sort -u; }
ARCH=$(dpkg --print-architecture)
# Binaerpakete der Basisfassung fuer diese Architektur (Package-List der Debian-.dsc)
{ [ -z "$DSC" ] || awk '/^Package-List:/ {s=1; next} /^[^ ]/ {s=0} s && NF >= 5 {print $1, $5}' "$DSC"; } | while read -r p a; do
	a=${a#arch=}
	case "$BAUART" in *all*) ;; *) [ "$a" != all ] || continue ;; esac
	for x in $(echo "$a" | tr , ' '); do
		if [ "$x" = all ] || dpkg-architecture -a"$ARCH" -i "$x" 2>/dev/null; then echo "$p"; break; fi
	done
done | sort -u > $B/debian-pakete.txt
mkdir -p $B/debian-ref
T=$B/debian-ref
V=$L/vergleich.txt
: > $V
PO_RE='^usr/share/locale/[^/]+/LC_(MESSAGES|SCRIPTS)/|^usr/share/man/[a-z]{2,3}(_[A-Z]{2})?(@[a-z]+)?/'
erlaubt() { # erlaubt <paket>: liest Zeilen, gibt die nicht erlaubten aus, vermerkt die erlaubten
	while IFS= read -r z; do
		[ -n "$z" ] || continue
		if [ $OHNE_PO = 1 ] && printf '%s\n' "$z" | grep -qE -- "$PO_RE"; then
			echo "  $1 fehlt (keine Uebersetzungen im Git-Stand): $z" >> $V
		elif { [ -n "${FEHLT_ERLAUBT:-}" ] && printf '%s\n' "$z" | grep -qE -- "$FEHLT_ERLAUBT"; } \
			|| { [ -n "${FEHLT_ERLAUBT_ALLE:-}" ] && printf '%s\n' "$z" | grep -qE -- "$FEHLT_ERLAUBT_ALLE"; }; then
			echo "  $1 fehlt wie vorgesehen: $z" >> $V
		else
			echo "$z"
		fi
	done
}
abw=0
awk '/^--- debian\/.*symbols \(/ {p = $2; sub(/^debian\//, "", p); sub(/\.symbols(\.[a-z0-9]+)?$/, "", p)}
	p != "" && /^\+#MISSING: / {n[p]++} END {for (q in n) print q ": " n[q] " Symbole der Debian-symbols-Datei entfallen (Liste in log/build.log)"}' \
	$L/build.log | sort >> $V
ls *.deb | sed 's/_.*//' | sort -u > $B/eigene-pakete.txt
# Ein Bibliothekspaket mit neuer SONAME heisst anders (libfoo7 -> libfoo8): gleicher Name ohne die Nummer am Ende,
# Debians Paket nicht mehr gebaut, unseres neu. Es wird mit Debians altem Paket verglichen (.so.<n> gleichgesetzt),
# eine Abhaengigkeit, die nur so umbenannt ist, gilt als vorhanden.
stamm() { printf '%s\n' "$1" | sed -E 's/([^.0-9])[0-9]+(t64)?$/\1/'; }
: > $B/umbenannt.txt
for p in $(comm -23 $B/debian-pakete.txt $B/eigene-pakete.txt); do
	n= s=$(stamm "$p")
	if [ "$s" != "$p" ]; then
		for e in $(comm -13 $B/debian-pakete.txt $B/eigene-pakete.txt); do
			[ "$e" != "$s" ] && [ "$(stamm "$e")" = "$s" ] && { n=$e; break; }
		done
	fi
	if [ -n "$n" ]; then echo "$p $n" >> $B/umbenannt.txt; echo "$p -> $n: Paket umbenannt (neue SONAME)" >> $V; continue; fi
	rest=$(echo "Paket $p" | erlaubt "$p")
	[ -z "$rest" ] || { echo "$p FEHLT: Paket wird nicht mehr gebaut" >> $V; abw=1; }
done
for p in $(comm -13 $B/debian-pakete.txt $B/eigene-pakete.txt); do
	[ -n "$DSC" ] || continue
	awk -v n="$p" '$2 == n {f = 1} END {exit !f}' $B/umbenannt.txt || echo "$p: neues Paket (nicht in Debian $DEBIAN)" >> $V
done
if [ -z "$DSC" ]; then
	for d in $B/*.deb; do
		echo "$(dpkg-deb -f "$d" Package): no Debian package to compare with; files:"
		dpkg-deb --fsys-tarfile "$d" | tar -t | sed 's|^\./||; \|/$|d; /^$/d; s/^/  /'
	done >> $V
fi
for d in $B/*.deb; do
	p=$(dpkg-deb -f "$d" Package) ref=
	if grep -qxF "$p" $B/debian-pakete.txt; then ref=$p; else ref=$(awk -v n="$p" '$2 == n {print $1}' $B/umbenannt.txt); fi
	[ -n "$ref" ] || continue
	dv=$(apt-cache madison "$ref" 2>/dev/null | awk -v v="$DEBIAN" '$3 == v || index($3, v "+b") == 1 {print $3}' | sort -V | tail -1)
	if [ -z "$dv" ]; then echo "$p: Debian $DEBIAN nicht im Index, nicht verglichen" >> $V; continue; fi
	(cd $T && apt-get download -q "$ref=$dv" > /dev/null 2>&1) || { echo "$p: Debian $dv nicht ladbar, nicht verglichen" >> $V; continue; }
	r=$(ls $T/${ref}_*.deb)
	so=; [ "$ref" = "$p" ] || so='s/\.so\.[0-9]+$/.so.@S@/'
	dateien "$r" | sed -E "$so" | sort -u > $T/r.d; dateien "$d" | sed -E "$so" | sort -u > $T/e.d
	namen "$r" > $T/r.n; namen "$d" > $T/e.n
	rm -f "$r"
	echo "$p: verglichen mit Debian $ref $dv" >> $V
	# umbenannte Abhaengigkeiten (neue SONAME) aus beiden Listen nehmen
	for m in $(comm -23 $T/r.n $T/e.n); do
		s=$(stamm "$m"); [ "$s" != "$m" ] || continue
		for x in $(comm -13 $T/r.n $T/e.n); do
			[ "$x" != "$s" ] && [ "$(stamm "$x")" = "$s" ] || continue
			echo "  $p: Abhaengigkeit $m -> $x (neue SONAME)" >> $V
			{ grep -vxF "$m" $T/r.n || true; } > $T/r.n2; mv $T/r.n2 $T/r.n
			{ grep -vxF "$x" $T/e.n || true; } > $T/e.n2; mv $T/e.n2 $T/e.n
			break
		done
	done
	fehlt=$({ comm -23 $T/r.d $T/e.d; comm -23 $T/r.n $T/e.n | sed 's/^/Abhaengigkeit /'; } | erlaubt "$p")
	mehr=$(comm -13 $T/r.d $T/e.d; comm -13 $T/r.n $T/e.n | sed 's/^/Abhaengigkeit /')
	[ -z "$mehr" ] || printf '%s\n' "$mehr" | sed "s|^|  $p mehr: |" >> $V
	if [ -n "$fehlt" ]; then printf '%s\n' "$fehlt" | sed "s|^|  $p FEHLT: |" >> $V; abw=1; fi
done
rm -rf $T
cat $V
# bei Abweichungen die Pakete zur Ansicht nach /out/abweichend/ (bau.sh legt sie nicht ins Repo)
[ $abw = 0 ] || { mkdir -p /out/abweichend; cp $B/*.deb /out/abweichend/; }
[ $abw = 0 ] || fehler "Binaerpakete weichen von Debian ab (fehlende Pakete, Dateien oder Abhaengigkeiten, siehe oben): Paketierung anpassen oder in FEHLT_ERLAUBT begruenden"

V0=${FASSUNG#*:}
for f in *.deb ${QUELLE}_$V0.dsc ${QUELLE}_$V0.debian.tar.* ${QUELLE}_$V0.tar.* *.orig.tar.* *.buildinfo *.changes; do
	[ -f "$f" ] && cp "$f" /out/
done
cp $B/src/debian/changelog /out/log/changelog
ls /out/*.deb > /dev/null || fehler "keine Binaerpakete"
